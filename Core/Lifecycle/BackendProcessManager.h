#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace gupt::core::lifecycle {

enum class BackendState {
    Stopped,
    Starting,
    ReadyManaged,
    ReadyExternal,
    Restarting,
    Failed,
};

struct BackendManagerConfig {
    uint16_t port = 8765;
    uint32_t startupTimeoutMs = 30000;
    uint32_t healthIntervalMs = 1500;
    uint32_t shutdownTimeoutMs = 3000;
    uint32_t maxRestarts = 5;
    std::string commandOverride;
    std::string workingDirOverride;
    std::string logFilePath;
};

class BackendProcessManager {
public:
    using StatusCallback = std::function<void(BackendState, const std::string&)>;
    using ReadyCallback = std::function<void(bool /*isRestart*/)>;

    BackendProcessManager();
    explicit BackendProcessManager(const BackendManagerConfig& config);
    ~BackendProcessManager();

    BackendProcessManager(const BackendProcessManager&) = delete;
    BackendProcessManager& operator=(const BackendProcessManager&) = delete;

    void SetStatusCallback(StatusCallback cb);
    void SetReadyCallback(ReadyCallback cb);

    // Non-blocking start on a background thread.
    void Start();

    // Graceful shutdown: authorized POST /api/system/shutdown + wait + Job/Terminate fallback.
    void Stop();

    // Assign a companion child process (e.g. embedded PySide6 panel) into the Kill-on-Close Job.
    bool AssignChildProcess(HANDLE processHandle);

    BackendState GetState() const;
    std::string GetStatusMessage() const;
    bool IsReady() const;
    bool OwnsBackend() const;
    DWORD GetBackendPid() const;
    uint32_t GetRestartCount() const;
    std::string GetLastError() const;

    // Helpers exposed for unit/integration tests and launcher path discovery.
    static bool DiscoverBackendLaunchCommand(
        uint16_t port,
        std::string& outCmdLine,
        std::string& outWorkDir
    );
    static bool ProbeHealthLoopback(uint16_t port, uint32_t timeoutMs = 1000);
    static bool SendAuthorizedShutdownLoopback(
        uint16_t port,
        const std::string& token,
        uint32_t timeoutMs = 2000
    );
    static std::string GenerateRandomHexToken(size_t numBytes = 32);

private:
    void MonitorLoop();
    bool SpawnBackendProcess(std::string& outError);
    void TerminateOwnedProcess(bool allowGracefulHttp);
    void SetState(BackendState state, const std::string& message);
    void NotifyReady(bool isRestart);
    void AppendLifecycleLog(const std::string& line) const;
    bool InitJobObject();

    BackendManagerConfig config_;

    mutable std::mutex stateMtx_;
    BackendState state_ = BackendState::Stopped;
    std::string statusMessage_ = "Stopped";
    std::string lastError_;

    StatusCallback statusCb_;
    ReadyCallback readyCb_;

    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> ownsBackend_{false};
    std::atomic<bool> managedMode_{false};
    std::atomic<DWORD> backendPid_{0};
    std::atomic<uint32_t> restartCount_{0};

    std::mutex wakeMtx_;
    std::condition_variable wakeCv_;

    HANDLE jobHandle_ = NULL;
    HANDLE backendJobHandle_ = NULL;
    HANDLE backendProcess_ = NULL;
    std::string shutdownToken_;
    std::thread monitorThread_;
};

} // namespace gupt::core::lifecycle
