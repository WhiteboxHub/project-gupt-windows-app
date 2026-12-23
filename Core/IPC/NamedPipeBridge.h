#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gupt/protocol/ScreenshotBridge.h>

namespace gupt {
namespace core {
namespace ipc {

constexpr wchar_t kDefaultPipeName[] = L"\\\\.\\pipe\\GuptScreenshotBridge";

struct BridgeConfig {
    std::wstring pipeName = kDefaultPipeName;
    std::wstring tokenFilePath; // Empty => %LOCALAPPDATA%\Gupt\bridge.token
    std::string fixedToken;     // Optional override for deterministic unit tests
    DWORD ioTimeoutMs = 3000;
};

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
