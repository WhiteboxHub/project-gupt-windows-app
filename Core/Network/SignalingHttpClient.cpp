#include "SignalingHttpClient.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>

#include <string>
#include <utility>

#pragma comment(lib, "winhttp.lib")

namespace gupt::core::network {
namespace {

std::wstring WidenAscii(const std::string& value) {
    return std::wstring(value.begin(), value.end());
}

void CloseIfValid(HINTERNET handle) {
    if (handle) WinHttpCloseHandle(handle);
}

} // namespace

SignalingHttpClient::SignalingHttpClient(std::string host, unsigned short port)
    : host_(std::move(host)), port_(port) {}

std::string SignalingHttpClient::Get(const std::string& path) const {
    if (host_.empty() || path.empty() || path.front() != '/') return {};

    HINTERNET session = WinHttpOpen(
        L"Gupt/1.0",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    );
    if (!session) return {};

    WinHttpSetTimeouts(session, 5000, 5000, 5000, 5000);
    HINTERNET connection = WinHttpConnect(session, WidenAscii(host_).c_str(), port_, 0);
    if (!connection) {
        CloseIfValid(session);
        return {};
    }

    const DWORD flags = port_ == INTERNET_DEFAULT_HTTPS_PORT ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET request = WinHttpOpenRequest(
        connection,
        L"GET",
        WidenAscii(path).c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        flags
    );
    if (!request) {
        CloseIfValid(connection);
        CloseIfValid(session);
        return {};
    }

    std::string response;
    if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                           WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr)) {
        for (;;) {
            DWORD available = 0;
            if (!WinHttpQueryDataAvailable(request, &available) || available == 0) break;

            std::string chunk(available, '\0');
            DWORD received = 0;
            if (!WinHttpReadData(request, chunk.data(), available, &received) || received == 0) break;
            chunk.resize(received);
            response += chunk;
        }
    }

    CloseIfValid(request);
    CloseIfValid(connection);
    CloseIfValid(session);
    return response;
}

} // namespace gupt::core::network
