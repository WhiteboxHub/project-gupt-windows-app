#pragma once
#include <windows.h>
#include <winhttp.h>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>
#include <cstdint>
#include <gupt/protocol/ScreenshotBridge.h>

namespace gupt::core::network {
inline bool IsHex(const std::string& value, size_t n) {
    return value.size() == n && value.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
}
inline std::string JsonString(const std::string& json, const char* key) {
    std::string value; gupt::core::ipc::ExtractJsonString(json, key, value); return value;
}
class WsRelay {
public:
    HINTERNET hSession=NULL, hConnect=NULL, hRequest=NULL, hWS=NULL;
    std::atomic<bool> connected{false};
    std::atomic<DWORD> lastHttpStatus{0};
    std::atomic<USHORT> lastCloseCode{0};
    std::atomic<bool> permanentFailure{false};
    std::mutex mtx;
    bool Open(const std::string& host, int port, const std::string& role,
              const std::string& session, const std::string& secret, bool secure) {
        Close();
        lastHttpStatus.store(0);
        lastCloseCode.store(0);
        permanentFailure.store(false);
        if (!IsHex(session, 8) || (role != "host" && role != "client") ||
            (role == "host" && !IsHex(secret, 64)) ||
            (!secure && host != "127.0.0.1" && host != "localhost")) {
            permanentFailure.store(true);
            return false;
        }
        std::string path = "/relay-v2?role=" + role + "&session=" + session;
        hSession = WinHttpOpen(L"Gupt/2.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if(!hSession) return false;
        WinHttpSetTimeouts(hSession, 5000, 5000, 5000, 15000);
        std::wstring wHost(host.begin(), host.end());
        hConnect = WinHttpConnect(hSession, wHost.c_str(), port, 0);
        if(!hConnect) { Close(); return false; }
        DWORD flags = secure ? WINHTTP_FLAG_SECURE : 0;
        std::wstring wPath(path.begin(), path.end());
        hRequest = WinHttpOpenRequest(hConnect, L"GET", wPath.c_str(), NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if(!hRequest) { Close(); return false; }
        WinHttpSetOption(hRequest, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, NULL, 0);
        if (WinHttpSendRequest(hRequest, NULL, 0, NULL, 0, 0, 0) && WinHttpReceiveResponse(hRequest, NULL)) {
            DWORD httpStatus = 0;
            DWORD statusSize = sizeof(httpStatus);
            if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &httpStatus, &statusSize, WINHTTP_NO_HEADER_INDEX)) {
                lastHttpStatus.store(httpStatus);
                if (httpStatus == 400 || httpStatus == 401 || httpStatus == 403 ||
                    httpStatus == 404 || httpStatus == 410 || httpStatus == 429) {
                    permanentFailure.store(true);
                    Close();
                    return false;
                }
            }
            hWS = WinHttpWebSocketCompleteUpgrade(hRequest, NULL);
            WinHttpCloseHandle(hRequest); hRequest = NULL;
            if(hWS) {
                std::string auth = "{\"type\":\"relay_auth\",\"role\":\"" + role + "\",\"sessionId\":\"" + session + "\"";
                if (role == "host") auth += ",\"hostSecret\":\"" + secret + "\"";
                auth += "}";
                if (WinHttpWebSocketSend(hWS, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                    auth.data(), static_cast<DWORD>(auth.size())) == ERROR_SUCCESS) {
                    bool isText = false;
                    auto bytes = ReceiveMessage(hWS, isText);
                    std::string response(bytes.begin(), bytes.end());
                    if (isText && JsonString(response, "type") == "relay_auth_ok" &&
                        JsonString(response, "role") == role && JsonString(response, "sessionId") == session) {
                        connected.store(true); return true;
                    }
                }
            }
        }
        Close();
        return false;
    }
    void Close() {
        connected.store(false);
        HINTERNET ws = NULL, req = NULL, conn = NULL, sess = NULL;
        {
            std::lock_guard<std::mutex> lk(mtx);
            ws = hWS; hWS = NULL;
            req = hRequest; hRequest = NULL;
            conn = hConnect; hConnect = NULL;
            sess = hSession; hSession = NULL;
        }
        if(req) WinHttpCloseHandle(req);
        if(ws) { WinHttpWebSocketClose(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0); WinHttpCloseHandle(ws); }
        if(conn) WinHttpCloseHandle(conn);
        if(sess) WinHttpCloseHandle(sess);
    }
    bool Send(const void* data, uint32_t len) {
        if(!connected.load()) return false;
        std::lock_guard<std::mutex> lk(mtx);
        if(!hWS || !connected.load()) return false;
        DWORD r = WinHttpWebSocketSend(hWS, WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE, (void*)data, len);
        if(r != 0) connected.store(false);
        return r == 0;
    }
    std::vector<uint8_t> Recv() {
        HINTERNET ws = NULL;
        {
            std::lock_guard<std::mutex> lk(mtx);
            if(!connected.load() || !hWS) return {};
            ws = hWS;
        }
        bool isText = false;
        auto bytes = ReceiveMessage(ws, isText);
        if (isText) {
            std::string response(bytes.begin(), bytes.end());
            if (JsonString(response, "type") == "peer_disconnected") connected.store(false);
            return {};
        }
        return bytes;
    }
private:
    std::vector<uint8_t> ReceiveMessage(HINTERNET ws, bool& isText) {
        std::vector<uint8_t> buf, frag(64*1024);
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type; DWORD read = 0;
        do {
            DWORD r = WinHttpWebSocketReceive(ws, frag.data(), static_cast<DWORD>(frag.size()), &read, &type);
            if (r != ERROR_SUCCESS) {
                connected.store(false); return {};
            }
            if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                USHORT closeCode = 0;
                char reasonBuf[128] = {};
                DWORD reasonLen = 0;
                if (WinHttpWebSocketQueryCloseStatus(ws, &closeCode, reasonBuf, sizeof(reasonBuf), &reasonLen) == ERROR_SUCCESS) {
                    lastCloseCode.store(closeCode);
                    if (closeCode == 1008) permanentFailure.store(true);
                }
                connected.store(false); return {};
            }
            isText = type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE ||
                     type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
            if (buf.size() + read > (isText ? 65536u : 16u*1024u*1024u)) {
                connected.store(false); return {};
            }
            buf.insert(buf.end(), frag.begin(), frag.begin()+read);
        } while (type == WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE ||
                 type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE);
        return buf;
    }
};
} // namespace gupt::core::network
