#pragma once
#include <windows.h>
#include <winhttp.h>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>
#include <cstdint>
#include <cstdio>
#include <cctype>

namespace gupt::core::network {
inline bool IsHex(const std::string& value, size_t n) {
    return value.size() == n && value.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
}
inline std::string JsonString(const std::string& json, const char* key) {
    // The signaling service returns fixed ASCII string fields. Reject escaped or
    // malformed values; session IDs and host secrets are validated separately.
    const std::string field = std::string("\"") + key + "\"";
    size_t i = json.find(field);
    if (i == std::string::npos) return {};
    i += field.size();
    while (i < json.size() && std::isspace(static_cast<unsigned char>(json[i]))) ++i;
    if (i >= json.size() || json[i++] != ':') return {};
    while (i < json.size() && std::isspace(static_cast<unsigned char>(json[i]))) ++i;
    if (i >= json.size() || json[i++] != '"') return {};
    const size_t end = json.find('"', i);
    if (end == std::string::npos) return {};
    std::string value = json.substr(i, end-i);
    for (unsigned char ch : value) if (ch < 32 || ch > 126 || ch == '\\') return {};
    return value;
}
class WsRelay {
public:
    HINTERNET hSession=NULL, hConnect=NULL, hRequest=NULL, hWS=NULL;
    std::atomic<bool> connected{false};
    std::mutex mtx;       // short-lived handle/state access
    std::mutex sendMtx;   // serialize WebSocket writers without blocking Recv
    bool Open(const std::string& host, int port, const std::string& role,
              const std::string& session, const std::string& secret, bool secure) {
        Close();
        if (!IsHex(session, 8) || (role != "host" && role != "client") ||
            (role == "host" && !IsHex(secret, 64)) ||
            (!secure && host != "127.0.0.1" && host != "localhost")) return false;
        std::string path = "/relay-v2?role=" + role + "&session=" + session;
        hSession = WinHttpOpen(L"Gupt/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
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
        // The reader/connection owner calls Close; wait for any in-flight
        // writer before invalidating its handle.
        std::lock_guard<std::mutex> sendLock(sendMtx);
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
        return SendChecked(data, len, []{ return true; });
    }
    template<class Gate>
    bool SendChecked(const void* data, uint32_t len, Gate permitted) {
        if(!connected.load()) return false;
        std::lock_guard<std::mutex> writer(sendMtx);
        HINTERNET ws = NULL;
        {
            std::lock_guard<std::mutex> state(mtx);
            if (!hWS || !connected.load()) return false;
            ws = hWS;
        }
        // Revalidate session/recording consent after waiting for the writer.
        // The gate must not acquire the host consent mutex.
        if (!permitted()) return false;
        DWORD r = WinHttpWebSocketSend(ws, WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE, (void*)data, len);
        if(r != ERROR_SUCCESS) MarkLost("send_error", r);
        return r == ERROR_SUCCESS;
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
            if (JsonString(response, "type") == "peer_disconnected") MarkLost("peer_disconnected", 0);
            return {};
        }
        return bytes;
    }
private:
    // Log the first failure per established connection only. Never log session
    // identifiers, credentials, captured data, or server-supplied strings.
    void MarkLost(const char* event, DWORD code) {
        if (!connected.exchange(false)) return;
        SYSTEMTIME now{}; GetSystemTime(&now);
        char line[256]{};
        int n = std::snprintf(line, sizeof(line),
            "%04u-%02u-%02uT%02u:%02u:%02uZ relay %s code=%lu\r\n",
            (unsigned)now.wYear, (unsigned)now.wMonth, (unsigned)now.wDay,
            (unsigned)now.wHour, (unsigned)now.wMinute, (unsigned)now.wSecond,
            event, static_cast<unsigned long>(code));
        OutputDebugStringA(line);
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(line)) return;
        wchar_t local[MAX_PATH]{};
        DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
        if (!len || len >= MAX_PATH) return;
        std::wstring dir = std::wstring(local) + L"\\Gupt";
        CreateDirectoryW(dir.c_str(), NULL);
        dir += L"\\Diagnostics";
        CreateDirectoryW(dir.c_str(), NULL);
        std::wstring file = dir + L"\\relay.log";
        HANDLE h = CreateFileW(file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
            NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(h, line, static_cast<DWORD>(n), &written, NULL);
            CloseHandle(h);
        }
    }
    std::vector<uint8_t> ReceiveMessage(HINTERNET ws, bool& isText) {
        std::vector<uint8_t> buf, frag(64*1024);
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type; DWORD read = 0;
        do {
            DWORD r = WinHttpWebSocketReceive(ws, frag.data(), static_cast<DWORD>(frag.size()), &read, &type);
            if (r != ERROR_SUCCESS) {
                MarkLost("receive_error", r); return {};
            }
            if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                USHORT status = 0; DWORD reasonLength = 0; char reason[123]{};
                DWORD result = WinHttpWebSocketQueryCloseStatus(ws, &status, reason, sizeof(reason), &reasonLength);
                // Only categorize known server reasons; never persist arbitrary peer text.
                const std::string detail = result == ERROR_SUCCESS ? std::string(reason, reasonLength) : std::string();
                MarkLost(detail == "Relay backpressure" ? "relay_backpressure" :
                    detail == "Session expired" ? "session_expired" :
                    detail == "Peer disconnected" ? "peer_disconnected" : "websocket_closed",
                    result == ERROR_SUCCESS ? static_cast<DWORD>(status) : result);
                return {};
            }
            isText = type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE ||
                     type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
            if (buf.size() + read > (isText ? 65536u : 16u*1024u*1024u)) {
                MarkLost("message_too_large", 0); return {};
            }
            buf.insert(buf.end(), frag.begin(), frag.begin()+read);
        } while (type == WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE ||
                 type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE);
        return buf;
    }
};
} // namespace gupt::core::network
