#include "NamedPipeBridge.h"

#include <bcrypt.h>
#include <sddl.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <sstream>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "bcrypt.lib")

#ifndef PIPE_REJECT_REMOTE_CLIENTS
#define PIPE_REJECT_REMOTE_CLIENTS 0x00000008
#endif

namespace gupt {
namespace core {
namespace ipc {

namespace {

struct ScopedHandle {
    HANDLE handle = NULL;
    ~ScopedHandle() {
        if (handle && handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
        }
    }
};

bool AppendSidAce(std::wstring& sddl, PSID sid) {
    if (!sid) return false;
    LPWSTR sidStr = nullptr;
    if (!ConvertSidToStringSidW(sid, &sidStr) || !sidStr) {
        return false;
    }
    sddl += L"(A;;GA;;;";
    sddl += sidStr;
    sddl += L")";
    LocalFree(sidStr);
    return true;
}

bool BuildCurrentUserSddl(std::wstring& outSddl) {
    HANDLE token = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    ScopedHandle tokenGuard{token};

    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        return false;
    }

    std::vector<uint8_t> buf(needed);
    if (!GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
        return false;
    }

    const TOKEN_USER* userInfo = reinterpret_cast<const TOKEN_USER*>(buf.data());
    outSddl = L"D:";
    if (!AppendSidAce(outSddl, userInfo->User.Sid)) {
        return false;
    }

    // If running inside a Windows AppContainer, include the process's AppContainer SID
    // so same-package local clients are permitted without opening access to other users.
    DWORD acNeeded = 0;
    GetTokenInformation(token, TokenAppContainerSid, nullptr, 0, &acNeeded);
    if (acNeeded > 0) {
        std::vector<uint8_t> acBuf(acNeeded);
        if (GetTokenInformation(token, TokenAppContainerSid, acBuf.data(), acNeeded, &acNeeded)) {
            const TOKEN_APPCONTAINER_INFORMATION* acInfo =
                reinterpret_cast<const TOKEN_APPCONTAINER_INFORMATION*>(acBuf.data());
            if (acInfo->TokenAppContainer) {
                AppendSidAce(outSddl, acInfo->TokenAppContainer);
            }
        }
    }

    // If running inside a Windows restricted token, restricted SIDs must also be
    // permitted in the DACL so same-context local clients are not denied access.
    DWORD rNeeded = 0;
    GetTokenInformation(token, TokenRestrictedSids, nullptr, 0, &rNeeded);
    if (rNeeded > 0) {
        std::vector<uint8_t> rBuf(rNeeded);
        if (GetTokenInformation(token, TokenRestrictedSids, rBuf.data(), rNeeded, &rNeeded)) {
            const TOKEN_GROUPS* restricted = reinterpret_cast<const TOKEN_GROUPS*>(rBuf.data());
            for (DWORD i = 0; i < restricted->GroupCount; ++i) {
                AppendSidAce(outSddl, restricted->Groups[i].Sid);
            }
        }
    }
    return true;
}

bool EnsureParentDirectoryExists(const std::wstring& filePath) {
    size_t pos = filePath.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return true;
    }
    std::wstring dir = filePath.substr(0, pos);
    if (dir.empty()) {
        return true;
    }
    if (CreateDirectoryW(dir.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS) {
        return true;
    }
    return false;
}

std::wstring DefaultTokenPath() {
    wchar_t appData[MAX_PATH] = {0};
    DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", appData, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        return std::wstring(appData) + L"\\Gupt\\bridge.token";
    }
    wchar_t tempDir[MAX_PATH] = {0};
    GetTempPathW(MAX_PATH, tempDir);
    return std::wstring(tempDir) + L"Gupt\\bridge.token";
}

} // namespace

std::string EscapeJson(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (unsigned char c : input) {
        switch (c) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

bool ExtractJsonString(const std::string& json, const std::string& key, std::string& outValue) {
    const std::string quotedKey = "\"" + key + "\"";
    size_t keyPos = json.find(quotedKey);
    if (keyPos == std::string::npos) return false;
    size_t colonPos = json.find(':', keyPos + quotedKey.size());
    if (colonPos == std::string::npos) return false;
    size_t pos = colonPos + 1;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size() || json[pos] != '\"') return false;
    ++pos;
    std::string result;
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '\\' && pos < json.size()) {
            char next = json[pos++];
            switch (next) {
                case '\"': result += '\"'; break;
                case '\\': result += '\\'; break;
                case 'n': result += '\n'; break;
                case 'r': result += '\r'; break;
                case 't': result += '\t'; break;
                default: result += next; break;
            }
        } else if (c == '\"') {
            outValue = std::move(result);
            return true;
        } else {
            result += c;
        }
    }
    return false;
}

bool ExtractJsonInt(const std::string& json, const std::string& key, int& outValue) {
    const std::string quotedKey = "\"" + key + "\"";
    size_t keyPos = json.find(quotedKey);
    if (keyPos == std::string::npos) return false;
    size_t colonPos = json.find(':', keyPos + quotedKey.size());
    if (colonPos == std::string::npos) return false;
    size_t pos = colonPos + 1;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size()) return false;
    bool negative = false;
    if (json[pos] == '-') {
        negative = true;
        ++pos;
    }
    if (pos >= json.size() || !std::isdigit(static_cast<unsigned char>(json[pos]))) return false;
    int val = 0;
    while (pos < json.size() && std::isdigit(static_cast<unsigned char>(json[pos]))) {
        val = val * 10 + (json[pos] - '0');
        ++pos;
    }
    outValue = negative ? -val : val;
    return true;
}

std::vector<uint8_t> EncodeBridgeFrame(BridgeMessageType type, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> buffer(sizeof(BridgeFrameHeader) + payload.size());
    BridgeFrameHeader hdr{};
    hdr.magic = kBridgeMagic;
    hdr.version = kBridgeProtocolVersion;
    hdr.messageType = static_cast<uint16_t>(type);
    hdr.payloadSize = static_cast<uint32_t>(payload.size());
    std::memcpy(buffer.data(), &hdr, sizeof(hdr));
    if (!payload.empty()) {
        std::memcpy(buffer.data() + sizeof(hdr), payload.data(), payload.size());
    }
    return buffer;
}

bool ValidateBridgeHeader(const BridgeFrameHeader& hdr, std::string& outError) {
    if (hdr.magic != kBridgeMagic) {
        outError = "Invalid bridge magic header";
        return false;
    }
    if (hdr.version != kBridgeProtocolVersion) {
        outError = "Unsupported bridge protocol version";
        return false;
    }
    if (hdr.payloadSize > kMaxBridgePayloadBytes) {
        outError = "Payload exceeds 16 MB limit";
        return false;
    }
    if (hdr.messageType < static_cast<uint16_t>(BridgeMessageType::Hello) ||
        hdr.messageType > static_cast<uint16_t>(BridgeMessageType::Shutdown)) {
        outError = "Unknown bridge message type";
        return false;
    }
    return true;
}

std::vector<uint8_t> EncodeScreenshotResponsePayload(
    const std::string& requestId,
    const BridgeScreenshotResult& result) {
    std::ostringstream oss;
    oss << "{\"request_id\":\"" << EscapeJson(requestId)
        << "\",\"format\":\"" << EscapeJson(result.format)
        << "\",\"width\":" << result.width
        << ",\"height\":" << result.height
        << ",\"timestamp_ms\":" << result.timestampMs
        << ",\"byte_size\":" << result.imageBytes.size() << "}";
    const std::string meta = oss.str();
    const uint32_t metaLen = static_cast<uint32_t>(meta.size());

    std::vector<uint8_t> payload(sizeof(uint32_t) + metaLen + result.imageBytes.size());
    std::memcpy(payload.data(), &metaLen, sizeof(uint32_t));
    std::memcpy(payload.data() + sizeof(uint32_t), meta.data(), metaLen);
    if (!result.imageBytes.empty()) {
        std::memcpy(payload.data() + sizeof(uint32_t) + metaLen, result.imageBytes.data(), result.imageBytes.size());
    }
    return payload;
}

NamedPipeBridge::NamedPipeBridge(BridgeConfig config)
    : m_Config(std::move(config)) {
    if (m_Config.pipeName.empty()) {
        m_Config.pipeName = kDefaultPipeName;
    }
    m_TokenFilePath = m_Config.tokenFilePath.empty() ? DefaultTokenPath() : m_Config.tokenFilePath;
}

NamedPipeBridge::~NamedPipeBridge() {
    Stop();
}

void NamedPipeBridge::SetStatusCallback(StatusCallback cb) {
    std::lock_guard<std::mutex> lk(m_ConfigMtx);
    m_StatusCb = std::move(cb);
}

void NamedPipeBridge::SetScreenshotCallback(ScreenshotCallback cb) {
    std::lock_guard<std::mutex> lk(m_ConfigMtx);
    m_ScreenshotCb = std::move(cb);
}

std::string NamedPipeBridge::Token() const {
    std::lock_guard<std::mutex> lk(m_ConfigMtx);
    return m_AuthToken;
}

std::string NamedPipeBridge::GenerateRandomTokenHex() {
    uint8_t bytes[32] = {0};
    NTSTATUS status = BCryptGenRandom(NULL, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (status != 0) {
        // Fallback entropy using ticks + PID if BCrypt fails unexpectedly
        ULONGLONG ticks = GetTickCount64();
        DWORD pid = GetCurrentProcessId();
        for (size_t i = 0; i < sizeof(bytes); ++i) {
            bytes[i] = static_cast<uint8_t>((ticks >> ((i % 8) * 8)) ^ (pid + i * 31));
        }
    }
    static const char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (uint8_t b : bytes) {
        out.push_back(hex[(b >> 4) & 0x0F]);
        out.push_back(hex[b & 0x0F]);
    }
    return out;
}

bool NamedPipeBridge::ConstantTimeEquals(const std::string& a, const std::string& b) {
    if (a.size() != b.size() || a.empty()) {
        return false;
    }
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

bool NamedPipeBridge::WriteTokenFile(const std::string& token) {
    if (!EnsureParentDirectoryExists(m_TokenFilePath)) {
        return false;
    }

    std::wstring sddl;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    PSECURITY_DESCRIPTOR pSd = nullptr;
    if (BuildCurrentUserSddl(sddl)) {
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &pSd, nullptr)) {
            sa.lpSecurityDescriptor = pSd;
        }
    }

    HANDLE hFile = CreateFileW(
        m_TokenFilePath.c_str(),
        GENERIC_WRITE,
        0,
        pSd ? &sa : nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        NULL);
    if (pSd) {
        LocalFree(pSd);
    }
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    DWORD written = 0;
    BOOL ok = WriteFile(hFile, token.data(), static_cast<DWORD>(token.size()), &written, NULL);
    CloseHandle(hFile);
    return ok && written == token.size();
}

void NamedPipeBridge::RemoveTokenFile() {
    if (!m_TokenFilePath.empty()) {
        DeleteFileW(m_TokenFilePath.c_str());
    }
}

HANDLE NamedPipeBridge::CreateSecurePipeInstance(bool firstInstance) {
    std::wstring sddl;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    PSECURITY_DESCRIPTOR pSd = nullptr;
    if (BuildCurrentUserSddl(sddl)) {
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &pSd, nullptr)) {
            sa.lpSecurityDescriptor = pSd;
        }
    }

    DWORD openMode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
    if (firstInstance) {
        openMode |= FILE_FLAG_FIRST_PIPE_INSTANCE;
    }
    DWORD pipeMode = PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS;

    HANDLE pipe = CreateNamedPipeW(
        m_Config.pipeName.c_str(),
        openMode,
        pipeMode,
        1,
        1024 * 1024,
        64 * 1024,
        m_Config.ioTimeoutMs,
        pSd ? &sa : nullptr);

    if (pSd) {
        LocalFree(pSd);
    }
    return pipe;
}

bool NamedPipeBridge::Start() {
    if (m_Running.load()) {
        return true;
    }

    {
        std::lock_guard<std::mutex> lk(m_ConfigMtx);
        m_AuthToken = m_Config.fixedToken.empty() ? GenerateRandomTokenHex() : m_Config.fixedToken;
    }

    if (!WriteTokenFile(Token())) {
        if (m_Config.tokenFilePath.empty()) {
            wchar_t tempDir[MAX_PATH] = {0};
            DWORD tLen = GetTempPathW(MAX_PATH, tempDir);
            if (tLen > 0 && tLen < MAX_PATH) {
                std::wstring fallback = std::wstring(tempDir);
                if (!fallback.empty() && fallback.back() != L'\\' && fallback.back() != L'/') {
                    fallback.push_back(L'\\');
                }
                fallback += L"Gupt\\bridge.token";
                if (fallback != m_TokenFilePath) {
                    m_TokenFilePath = std::move(fallback);
                    if (WriteTokenFile(Token())) {
                        goto token_written;
                    }
                }
            }
        }
        return false;
    }
token_written:

    m_StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!m_StopEvent) {
        RemoveTokenFile();
        return false;
    }

    // Claim the first pipe instance synchronously before returning so clients can connect immediately.
    HANDLE firstPipe = CreateSecurePipeInstance(true);
    if (firstPipe == INVALID_HANDLE_VALUE) {
        CloseHandle(m_StopEvent);
        m_StopEvent = NULL;
        RemoveTokenFile();
        return false;
    }

    m_Running.store(true);
    m_Worker = std::thread(&NamedPipeBridge::ServerThreadLoop, this, firstPipe);
    return true;
}

void NamedPipeBridge::Stop() {
    if (!m_Running.exchange(false)) {
        if (m_Worker.joinable()) {
            m_Worker.join();
        }
        if (m_StopEvent) {
            CloseHandle(m_StopEvent);
            m_StopEvent = NULL;
        }
        RemoveTokenFile();
        return;
    }

    if (m_StopEvent) {
        SetEvent(m_StopEvent);
    }
    if (m_Worker.joinable()) {
        m_Worker.join();
    }
    if (m_StopEvent) {
        CloseHandle(m_StopEvent);
        m_StopEvent = NULL;
    }
    RemoveTokenFile();
}

void NamedPipeBridge::ServerThreadLoop(HANDLE firstPipe) {
    HANDLE pendingPipe = firstPipe;
    while (m_Running.load()) {
        HANDLE pipe = pendingPipe;
        pendingPipe = INVALID_HANDLE_VALUE;
        if (pipe == INVALID_HANDLE_VALUE) {
            pipe = CreateSecurePipeInstance(false);
        }
        if (pipe == INVALID_HANDLE_VALUE) {
            if (!m_Running.load()) break;
            Sleep(50);
            continue;
        }

        HANDLE connectEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!connectEvent) {
            CloseHandle(pipe);
            continue;
        }

        OVERLAPPED ov{};
        ov.hEvent = connectEvent;
        BOOL connected = ConnectNamedPipe(pipe, &ov);
        if (!connected) {
            DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            } else if (err == ERROR_IO_PENDING) {
                HANDLE waitHandles[2] = {m_StopEvent, connectEvent};
                DWORD waitRes = WaitForMultipleObjects(2, waitHandles, FALSE, INFINITE);
                if (waitRes == WAIT_OBJECT_0 || !m_Running.load()) {
                    CancelIoEx(pipe, &ov);
                    CloseHandle(connectEvent);
                    CloseHandle(pipe);
                    break;
                }
                DWORD dummy = 0;
                connected = GetOverlappedResult(pipe, &ov, &dummy, FALSE);
            }
        }
        CloseHandle(connectEvent);

        if (connected && m_Running.load()) {
            HandleClientPipe(pipe);
            FlushFileBuffers(pipe);
            DisconnectNamedPipe(pipe);
        }
        CloseHandle(pipe);
    }
}

bool NamedPipeBridge::ReadExactOverlapped(
    HANDLE pipe,
    void* buffer,
    DWORD size,
    DWORD timeoutMs,
    bool& outDisconnected) {
    outDisconnected = false;
    uint8_t* dst = static_cast<uint8_t*>(buffer);
    DWORD totalRead = 0;

    while (totalRead < size && m_Running.load()) {
        HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!ev) return false;
        OVERLAPPED ov{};
        ov.hEvent = ev;

        DWORD chunkRead = 0;
        BOOL ok = ReadFile(pipe, dst + totalRead, size - totalRead, &chunkRead, &ov);
        if (!ok) {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                HANDLE handles[2] = {m_StopEvent, ev};
                DWORD waitRes = WaitForMultipleObjects(2, handles, FALSE, timeoutMs);
                if (waitRes == WAIT_OBJECT_0 || waitRes == WAIT_TIMEOUT || waitRes == WAIT_FAILED) {
                    CancelIoEx(pipe, &ov);
                    CloseHandle(ev);
                    return false;
                }
                if (!GetOverlappedResult(pipe, &ov, &chunkRead, FALSE)) {
                    DWORD resErr = GetLastError();
                    if (resErr == ERROR_BROKEN_PIPE || resErr == ERROR_NO_DATA) {
                        outDisconnected = true;
                    }
                    CloseHandle(ev);
                    return false;
                }
            } else {
                if (err == ERROR_BROKEN_PIPE || err == ERROR_NO_DATA) {
                    outDisconnected = true;
                }
                CloseHandle(ev);
                return false;
            }
        }
        CloseHandle(ev);
        if (chunkRead == 0) {
            outDisconnected = true;
            return false;
        }
        totalRead += chunkRead;
    }
    return totalRead == size;
}

bool NamedPipeBridge::WriteExactOverlapped(
    HANDLE pipe,
    const void* buffer,
    DWORD size,
    DWORD timeoutMs) {
    const uint8_t* src = static_cast<const uint8_t*>(buffer);
    DWORD totalWritten = 0;

    while (totalWritten < size && m_Running.load()) {
        HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!ev) return false;
        OVERLAPPED ov{};
        ov.hEvent = ev;

        DWORD chunkWritten = 0;
        BOOL ok = WriteFile(pipe, src + totalWritten, size - totalWritten, &chunkWritten, &ov);
        if (!ok) {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                HANDLE handles[2] = {m_StopEvent, ev};
                DWORD waitRes = WaitForMultipleObjects(2, handles, FALSE, timeoutMs);
                if (waitRes == WAIT_OBJECT_0 || waitRes == WAIT_TIMEOUT || waitRes == WAIT_FAILED) {
                    CancelIoEx(pipe, &ov);
                    CloseHandle(ev);
                    return false;
                }
                if (!GetOverlappedResult(pipe, &ov, &chunkWritten, FALSE)) {
                    CloseHandle(ev);
                    return false;
                }
            } else {
                CloseHandle(ev);
                return false;
            }
        }
        CloseHandle(ev);
        totalWritten += chunkWritten;
    }
    return totalWritten == size;
}

bool NamedPipeBridge::ReadFrameOverlapped(
    HANDLE pipe,
    BridgeFrameHeader& outHeader,
    std::vector<uint8_t>& outPayload,
    DWORD timeoutMs,
    bool& outDisconnected) {
    if (!ReadExactOverlapped(pipe, &outHeader, sizeof(outHeader), timeoutMs, outDisconnected)) {
        return false;
    }
    std::string validationErr;
    if (!ValidateBridgeHeader(outHeader, validationErr)) {
        SendError(pipe, "", "INVALID_REQUEST", validationErr);
        return false;
    }
    outPayload.resize(outHeader.payloadSize);
    if (outHeader.payloadSize > 0) {
        if (!ReadExactOverlapped(pipe, outPayload.data(), outHeader.payloadSize, timeoutMs, outDisconnected)) {
            return false;
        }
    }
    return true;
}

bool NamedPipeBridge::WriteFrameOverlapped(
    HANDLE pipe,
    BridgeMessageType type,
    const std::vector<uint8_t>& payload,
    DWORD timeoutMs) {
    const auto frame = EncodeBridgeFrame(type, payload);
    return WriteExactOverlapped(pipe, frame.data(), static_cast<DWORD>(frame.size()), timeoutMs);
}

bool NamedPipeBridge::SendError(
    HANDLE pipe,
    const std::string& requestId,
    const std::string& code,
    const std::string& message) {
    std::ostringstream oss;
    oss << "{\"request_id\":\"" << EscapeJson(requestId)
        << "\",\"code\":\"" << EscapeJson(code)
        << "\",\"message\":\"" << EscapeJson(message) << "\"}";
    const std::string body = oss.str();
    std::vector<uint8_t> payload(body.begin(), body.end());
    return WriteFrameOverlapped(pipe, BridgeMessageType::Error, payload, m_Config.ioTimeoutMs);
}

void NamedPipeBridge::HandleClientPipe(HANDLE pipeHandle) {
    ULONG clientPid = 0;
    GetNamedPipeClientProcessId(pipeHandle, &clientPid);

    bool authenticated = false;
    while (m_Running.load()) {
        BridgeFrameHeader hdr{};
        std::vector<uint8_t> payload;
        bool disconnected = false;

        // Wait up to ioTimeoutMs for an incoming request (longer idle check loop keeps shutdown responsive)
        if (!ReadFrameOverlapped(pipeHandle, hdr, payload, m_Config.ioTimeoutMs, disconnected)) {
            break;
        }

        const auto msgType = static_cast<BridgeMessageType>(hdr.messageType);
        const std::string body(payload.begin(), payload.end());

        if (msgType == BridgeMessageType::Shutdown) {
            std::vector<uint8_t> ack;
            const std::string ackJson = "{\"ok\":true}";
            ack.assign(ackJson.begin(), ackJson.end());
            WriteFrameOverlapped(pipeHandle, BridgeMessageType::Shutdown, ack, m_Config.ioTimeoutMs);
            break;
        }

        if (msgType == BridgeMessageType::Hello) {
            std::string clientToken;
            if (!ExtractJsonString(body, "token", clientToken) || !ConstantTimeEquals(clientToken, Token())) {
                SendError(pipeHandle, "", "UNAUTHORIZED", "Invalid bridge authentication token");
                break;
            }
            authenticated = true;

            BridgeStatusSnapshot snap;
            {
                StatusCallback cb;
                {
                    std::lock_guard<std::mutex> lk(m_ConfigMtx);
                    cb = m_StatusCb;
                }
                if (cb) snap = cb();
            }

            std::ostringstream oss;
            oss << "{\"ok\":true,\"gupt_version\":\"1.0\",\"protocol_version\":" << kBridgeProtocolVersion
                << ",\"client_pid\":" << clientPid
                << ",\"session_connected\":" << (snap.sessionConnected ? "true" : "false") << "}";
            const std::string reply = oss.str();
            WriteFrameOverlapped(
                pipeHandle,
                BridgeMessageType::Hello,
                std::vector<uint8_t>(reply.begin(), reply.end()),
                m_Config.ioTimeoutMs);
            continue;
        }

        if (!authenticated) {
            SendError(pipeHandle, "", "UNAUTHORIZED", "HELLO authentication required before requests");
            break;
        }

        if (msgType == BridgeMessageType::HealthCheck) {
            BridgeStatusSnapshot snap;
            StatusCallback cb;
            {
                std::lock_guard<std::mutex> lk(m_ConfigMtx);
                cb = m_StatusCb;
            }
            if (cb) snap = cb();

            std::ostringstream oss;
            oss << "{\"ok\":true"
                << ",\"session_connected\":" << (snap.sessionConnected ? "true" : "false")
                << ",\"has_frame\":" << (snap.hasFrame ? "true" : "false")
                << ",\"frame_width\":" << snap.frameWidth
                << ",\"frame_height\":" << snap.frameHeight
                << ",\"transport\":\"" << EscapeJson(snap.transport) << "\"}";
            const std::string reply = oss.str();
            WriteFrameOverlapped(
                pipeHandle,
                BridgeMessageType::HealthCheck,
                std::vector<uint8_t>(reply.begin(), reply.end()),
                m_Config.ioTimeoutMs);
            continue;
        }

        if (msgType == BridgeMessageType::ScreenshotRequest) {
            BridgeScreenshotRequest req;
            ExtractJsonString(body, "request_id", req.requestId);
            ExtractJsonString(body, "format", req.format);
            ExtractJsonString(body, "mode", req.mode);
            ExtractJsonInt(body, "quality", req.quality);

            if (req.format != "png" && req.format != "jpeg") {
                SendError(pipeHandle, req.requestId, "INVALID_REQUEST", "Unsupported screenshot format");
                continue;
            }
            if (req.mode != "full") {
                SendError(pipeHandle, req.requestId, "INVALID_REQUEST", "Only full capture mode is currently enabled");
                continue;
            }
            if (req.quality < 10 || req.quality > 100) {
                req.quality = 90;
            }

            ScreenshotCallback cb;
            {
                std::lock_guard<std::mutex> lk(m_ConfigMtx);
                cb = m_ScreenshotCb;
            }
            if (!cb) {
                SendError(pipeHandle, req.requestId, "NOT_IMPLEMENTED", "ScreenshotService is not attached");
                continue;
            }

            BridgeScreenshotResult result = cb(req);
            if (!result.ok) {
                SendError(
                    pipeHandle,
                    req.requestId,
                    result.errorCode.empty() ? "CAPTURE_FAILED" : result.errorCode,
                    result.errorMessage.empty() ? "Screenshot capture failed" : result.errorMessage);
                continue;
            }
            if (result.imageBytes.empty() || result.imageBytes.size() > kMaxBridgePayloadBytes - 4096) {
                SendError(pipeHandle, req.requestId, "INVALID_IMAGE", "Captured image payload is empty or oversized");
                continue;
            }

            const auto respPayload = EncodeScreenshotResponsePayload(req.requestId, result);
            WriteFrameOverlapped(pipeHandle, BridgeMessageType::ScreenshotResponse, respPayload, m_Config.ioTimeoutMs);
            continue;
        }

        SendError(pipeHandle, "", "INVALID_REQUEST", "Unexpected message type from client");
    }
}

} // namespace ipc
} // namespace core
} // namespace gupt
