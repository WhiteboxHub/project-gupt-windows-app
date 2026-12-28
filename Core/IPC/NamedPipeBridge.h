#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace gupt {
namespace core {
namespace ipc {

constexpr uint32_t kBridgeMagic = 0x47555054; // "GUPT"
constexpr uint16_t kBridgeProtocolVersion = 1;
constexpr uint32_t kMaxBridgePayloadBytes = 16u * 1024u * 1024u; // 16 MB
constexpr wchar_t kDefaultPipeName[] = L"\\\\.\\pipe\\GuptScreenshotBridge";

enum class BridgeMessageType : uint16_t {
    Hello = 1,
    HealthCheck = 2,
    ScreenshotRequest = 3,
    ScreenshotResponse = 4,
    Error = 5,
    Shutdown = 6
};

#pragma pack(push, 1)
struct BridgeFrameHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t messageType;
    uint32_t payloadSize;
};
#pragma pack(pop)

static_assert(sizeof(BridgeFrameHeader) == 12, "BridgeFrameHeader must be 12 bytes");

struct BridgeStatusSnapshot {
    bool sessionConnected = false;
    bool hasFrame = false;
    uint32_t frameWidth = 0;
    uint32_t frameHeight = 0;
    std::string transport = "disconnected"; // "lan", "relay", or "disconnected"
};

struct BridgeScreenshotRequest {
    std::string requestId;
    std::string format = "png"; // "png" or "jpeg"
    int quality = 90;
    std::string mode = "full";  // "full" (extensible for monitor/window/region)
};

struct BridgeScreenshotResult {
    bool ok = false;
    std::string errorCode;
    std::string errorMessage;
    std::string format;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t timestampMs = 0;
    std::vector<uint8_t> imageBytes;
};

using StatusCallback = std::function<BridgeStatusSnapshot()>;
using ScreenshotCallback = std::function<BridgeScreenshotResult(const BridgeScreenshotRequest&)>;

struct BridgeConfig {
    std::wstring pipeName = kDefaultPipeName;
    std::wstring tokenFilePath; // Empty => %LOCALAPPDATA%\Gupt\bridge.token
    std::string fixedToken;     // Optional override for deterministic unit tests
    DWORD ioTimeoutMs = 3000;
};

// Encodes/decodes a framed bridge message with strict header & size validation.
std::vector<uint8_t> EncodeBridgeFrame(BridgeMessageType type, const std::vector<uint8_t>& payload);
bool ValidateBridgeHeader(const BridgeFrameHeader& hdr, std::string& outError);

// Encodes ScreenshotResponse payload: [uint32_t metaJsonLen][metaJson][raw image bytes]
std::vector<uint8_t> EncodeScreenshotResponsePayload(
    const std::string& requestId,
    const BridgeScreenshotResult& result);

// Minimal JSON string-field / integer-field extraction helpers for fixed bridge schemas.
bool ExtractJsonString(const std::string& json, const std::string& key, std::string& outValue);
bool ExtractJsonInt(const std::string& json, const std::string& key, int& outValue);
std::string EscapeJson(const std::string& input);

class NamedPipeBridge {
public:
    explicit NamedPipeBridge(BridgeConfig config = {});
    ~NamedPipeBridge();

    NamedPipeBridge(const NamedPipeBridge&) = delete;
    NamedPipeBridge& operator=(const NamedPipeBridge&) = delete;

    void SetStatusCallback(StatusCallback cb);
    void SetScreenshotCallback(ScreenshotCallback cb);

    // Starts the non-blocking background pipe server thread and writes the session token file.
    bool Start();
    void Stop();

    bool IsRunning() const { return m_Running.load(); }
    const std::wstring& PipeName() const { return m_Config.pipeName; }
    const std::wstring& TokenFilePath() const { return m_TokenFilePath; }
    std::string Token() const;

private:
    void ServerThreadLoop(HANDLE firstPipe);
    void HandleClientPipe(HANDLE pipeHandle);
    HANDLE CreateSecurePipeInstance(bool firstInstance);

    bool ReadFrameOverlapped(HANDLE pipe, BridgeFrameHeader& outHeader, std::vector<uint8_t>& outPayload, DWORD timeoutMs, bool& outDisconnected);
    bool WriteFrameOverlapped(HANDLE pipe, BridgeMessageType type, const std::vector<uint8_t>& payload, DWORD timeoutMs);
    bool ReadExactOverlapped(HANDLE pipe, void* buffer, DWORD size, DWORD timeoutMs, bool& outDisconnected);
    bool WriteExactOverlapped(HANDLE pipe, const void* buffer, DWORD size, DWORD timeoutMs);

    bool SendError(HANDLE pipe, const std::string& requestId, const std::string& code, const std::string& message);
    bool WriteTokenFile(const std::string& token);
    void RemoveTokenFile();

    static std::string GenerateRandomTokenHex();
    static bool ConstantTimeEquals(const std::string& a, const std::string& b);

    BridgeConfig m_Config;
    std::wstring m_TokenFilePath;
    std::string m_AuthToken;
    mutable std::mutex m_ConfigMtx;

    StatusCallback m_StatusCb;
    ScreenshotCallback m_ScreenshotCb;

    HANDLE m_StopEvent = NULL;
    std::atomic<bool> m_Running{false};
    std::thread m_Worker;
};

} // namespace ipc
} // namespace core
} // namespace gupt
