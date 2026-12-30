#include "Core/Lifecycle/BackendProcessManager.h"

#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <cstdio>
#include <ctime>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")

namespace gupt::core::lifecycle {

namespace {

bool FileExistsA(const std::string& path) {
    DWORD attr = GetFileAttributesA(path.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (len <= 0) return std::wstring();
    std::wstring out(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), len);
    return out;
}

std::string EnsureLogDirectoryPath(const std::string& overridePath) {
    if (!overridePath.empty()) return overridePath;
    auto tryDir = [](const std::string& root) -> std::string {
        if (root.empty()) return "";
        std::string guptDir = root + "\\Gupt";
        std::string logDir = guptDir + "\\logs";
        if ((CreateDirectoryA(guptDir.c_str(), NULL) || ::GetLastError() == ERROR_ALREADY_EXISTS) &&
            (CreateDirectoryA(logDir.c_str(), NULL) || ::GetLastError() == ERROR_ALREADY_EXISTS)) {
            return logDir + "\\ai_backend.log";
        }
        return "";
    };

    char localAppData[MAX_PATH] = {};
    DWORD len = GetEnvironmentVariableA("LOCALAPPDATA", localAppData, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        std::string res = tryDir(localAppData);
        if (!res.empty()) return res;
    }

    char tempDir[MAX_PATH] = {};
    DWORD tLen = GetTempPathA(MAX_PATH, tempDir);
    if (tLen > 0 && tLen < MAX_PATH) {
        std::string base(tempDir);
        while (!base.empty() && (base.back() == '\\' || base.back() == '/')) base.pop_back();
        std::string res = tryDir(base);
        if (!res.empty()) return res;
    }
    return "ai_backend.log";
}

void BuildChildEnvironmentBlock(
    const std::string& shutdownToken,
    std::vector<wchar_t>& outBlock
) {
    outBlock.clear();
    LPWCH rawEnv = GetEnvironmentStringsW();
    std::wstring tokenEntry = L"GUPT_BACKEND_SHUTDOWN_TOKEN=" + Utf8ToWide(shutdownToken);
    std::wstring extEntry = L"AI_ASSISTANT_EXTERNAL_BACKEND=0";

    if (rawEnv != nullptr) {
        const wchar_t* cur = rawEnv;
        while (*cur != L'\0') {
            std::wstring entry(cur);
            size_t len = entry.size();
            cur += len + 1;

            // Strip any inherited shutdown token or external override before appending fresh values
            if (_wcsnicmp(entry.c_str(), L"GUPT_BACKEND_SHUTDOWN_TOKEN=", 28) == 0 ||
                _wcsnicmp(entry.c_str(), L"AI_ASSISTANT_EXTERNAL_BACKEND=", 30) == 0) {
                continue;
            }
            outBlock.insert(outBlock.end(), entry.begin(), entry.end());
            outBlock.push_back(L'\0');
        }
        FreeEnvironmentStringsW(rawEnv);
    }

    if (!shutdownToken.empty()) {
        outBlock.insert(outBlock.end(), tokenEntry.begin(), tokenEntry.end());
        outBlock.push_back(L'\0');
    }
    outBlock.insert(outBlock.end(), extEntry.begin(), extEntry.end());
    outBlock.push_back(L'\0');
    outBlock.push_back(L'\0');
}

void WipeWcharBuffer(std::vector<wchar_t>& buf) {
    if (!buf.empty()) {
        SecureZeroMemory(buf.data(), buf.size() * sizeof(wchar_t));
    }
}

void WipeString(std::string& s) {
    if (!s.empty()) {
        SecureZeroMemory(s.data(), s.size());
        s.clear();
    }
}

} // namespace

BackendProcessManager::BackendProcessManager() = default;

BackendProcessManager::BackendProcessManager(const BackendManagerConfig& config)
    : config_(config) {}

BackendProcessManager::~BackendProcessManager() {
    Stop();
    WipeString(shutdownToken_);
}

void BackendProcessManager::SetStatusCallback(StatusCallback cb) {
    std::lock_guard<std::mutex> lk(stateMtx_);
    statusCb_ = std::move(cb);
}

void BackendProcessManager::SetReadyCallback(ReadyCallback cb) {
    std::lock_guard<std::mutex> lk(stateMtx_);
    readyCb_ = std::move(cb);
}

BackendState BackendProcessManager::GetState() const {
    std::lock_guard<std::mutex> lk(stateMtx_);
    return state_;
}

std::string BackendProcessManager::GetStatusMessage() const {
    std::lock_guard<std::mutex> lk(stateMtx_);
    return statusMessage_;
}

bool BackendProcessManager::IsReady() const {
    std::lock_guard<std::mutex> lk(stateMtx_);
    return state_ == BackendState::ReadyManaged || state_ == BackendState::ReadyExternal;
}

bool BackendProcessManager::OwnsBackend() const {
    return ownsBackend_.load();
}

DWORD BackendProcessManager::GetBackendPid() const {
    return backendPid_.load();
}

uint32_t BackendProcessManager::GetRestartCount() const {
    return restartCount_.load();
}

std::string BackendProcessManager::GetLastError() const {
    std::lock_guard<std::mutex> lk(stateMtx_);
    return lastError_;
}

void BackendProcessManager::SetState(BackendState state, const std::string& message) {
    StatusCallback cb;
    {
        std::lock_guard<std::mutex> lk(stateMtx_);
        state_ = state;
        statusMessage_ = message;
        if (state == BackendState::Failed) {
            lastError_ = message;
        }
        cb = statusCb_;
    }
    AppendLifecycleLog(message);
    if (cb) {
        cb(state, message);
    }
}

void BackendProcessManager::NotifyReady(bool isRestart) {
    ReadyCallback cb;
    {
        std::lock_guard<std::mutex> lk(stateMtx_);
        cb = readyCb_;
    }
    if (cb) {
        cb(isRestart);
    }
}

void BackendProcessManager::AppendLifecycleLog(const std::string& line) const {
    std::string path = EnsureLogDirectoryPath(config_.logFilePath);
    FILE* f = fopen(path.c_str(), "a");
    if (!f) return;
    std::time_t now = std::time(nullptr);
    std::tm tmNow{};
    localtime_s(&tmNow, &now);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmNow);
    fprintf(f, "[%s] [GuptLifecycle] %s\n", ts, line.c_str());
    fclose(f);
}

bool BackendProcessManager::InitJobObject() {
    if (jobHandle_ != NULL) return true;
    HANDLE hJob = CreateJobObjectA(NULL, NULL);
    if (hJob == NULL) {
        AppendLifecycleLog("Failed to create Windows Job Object.");
        return false;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli))) {
        CloseHandle(hJob);
        AppendLifecycleLog("Failed to configure JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE.");
        return false;
    }
    jobHandle_ = hJob;
    return true;
}

bool BackendProcessManager::AssignChildProcess(HANDLE processHandle) {
    if (processHandle == NULL) return false;
    if (!InitJobObject()) return false;
    return AssignProcessToJobObject(jobHandle_, processHandle) == TRUE;
}

std::string BackendProcessManager::GenerateRandomHexToken(size_t numBytes) {
    std::vector<uint8_t> raw(numBytes, 0);
    if (BCryptGenRandom(NULL, raw.data(), static_cast<ULONG>(raw.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        // Fallback entropy only if BCrypt fails unexpectedly
        ULONGLONG tick = GetTickCount64();
        DWORD pid = GetCurrentProcessId();
        for (size_t i = 0; i < raw.size(); ++i) {
            raw[i] = static_cast<uint8_t>((tick >> ((i % 8) * 8)) ^ (pid + i * 31));
        }
    }
    static const char* kHex = "0123456789abcdef";
    std::string hex;
    hex.reserve(numBytes * 2);
    for (uint8_t b : raw) {
        hex.push_back(kHex[(b >> 4) & 0xF]);
        hex.push_back(kHex[b & 0xF]);
    }
    SecureZeroMemory(raw.data(), raw.size());
    return hex;
}

bool BackendProcessManager::DiscoverBackendLaunchCommand(
    uint16_t port,
    std::string& outCmdLine,
    std::string& outWorkDir
) {
    char envBuf[1024] = {};
    DWORD envLen = GetEnvironmentVariableA("GUPT_AI_BACKEND_CMD", envBuf, sizeof(envBuf));
    if (envLen > 0 && envLen < sizeof(envBuf)) {
        char formatted[1536];
        snprintf(formatted, sizeof(formatted), "%s --backend-only --port %u", envBuf, static_cast<unsigned>(port));
        outCmdLine = formatted;
        outWorkDir.clear();
        return true;
    }

    char modulePath[MAX_PATH] = {};
    GetModuleFileNameA(NULL, modulePath, MAX_PATH);
    std::string dir(modulePath);
    size_t slash = dir.find_last_of("\\/");
    if (slash != std::string::npos) dir = dir.substr(0, slash);

    std::string packagedExe = dir + "\\AIInterviewAssistant\\AIInterviewAssistant.exe";
    if (FileExistsA(packagedExe)) {
        char formatted[1536];
        snprintf(
            formatted,
            sizeof(formatted),
            "\"%s\" --backend-only --port %u",
            packagedExe.c_str(),
            static_cast<unsigned>(port)
        );
        outCmdLine = formatted;
        outWorkDir = dir + "\\AIInterviewAssistant";
        return true;
    }

    std::string probe = dir;
    for (int depth = 0; depth < 8; ++depth) {
        // Current sibling repository layout: project-gupt-ai/.venv312.
        // desktop.main --backend-only starts the FastAPI app without opening the UI.
        std::string currentRepoDir = probe + "\\project-gupt-ai";
        std::string currentRepoPy = currentRepoDir + "\\.venv312\\Scripts\\python.exe";
        if (FileExistsA(currentRepoPy)) {
            char formatted[1536];
            snprintf(
                formatted,
                sizeof(formatted),
                "\"%s\" -m desktop.main --backend-only --port %u",
                currentRepoPy.c_str(),
                static_cast<unsigned>(port)
            );
            outCmdLine = formatted;
            outWorkDir = currentRepoDir;
            return true;
        }

        std::string candidateDir = probe + "\\ai-interview-assistant";
        std::string candidatePy = candidateDir + "\\.venv\\Scripts\\python.exe";
        if (FileExistsA(candidatePy)) {
            char formatted[1536];
            snprintf(
                formatted,
                sizeof(formatted),
                "\"%s\" -m desktop.main --backend-only --port %u",
                candidatePy.c_str(),
                static_cast<unsigned>(port)
            );
            outCmdLine = formatted;
            outWorkDir = candidateDir;
            return true;
        }
        size_t p = probe.find_last_of("\\/");
        if (p == std::string::npos) break;
        probe = probe.substr(0, p);
    }
    return false;
}

bool BackendProcessManager::ProbeHealthLoopback(uint16_t port, uint32_t timeoutMs) {
    HINTERNET hSession = WinHttpOpen(L"GuptLifecycle/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, NULL, NULL, 0);
    if (!hSession) return false;

    int to = static_cast<int>(timeoutMs);
    WinHttpSetTimeouts(hSession, to, to, to, to);

    HINTERNET hConnect = WinHttpConnect(hSession, L"127.0.0.1", port, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }

    HINTERNET hRequest = WinHttpOpenRequest(
        hConnect,
        L"GET",
        kHealthPath,
        NULL,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        0
    );
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    char serviceToken[256] = {};
    DWORD tokenLen = GetEnvironmentVariableA("GUPT_SERVICE_TOKEN", serviceToken, static_cast<DWORD>(sizeof(serviceToken)));
    std::wstring requestHeaders;
    if (tokenLen > 0 && tokenLen < sizeof(serviceToken)) {
        requestHeaders = L"Authorization: Bearer " + Utf8ToWide(serviceToken) + L"\r\n";
        SecureZeroMemory(serviceToken, sizeof(serviceToken));
    }
    BOOL ok = WinHttpSendRequest(
        hRequest,
        requestHeaders.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : requestHeaders.c_str(),
        requestHeaders.empty() ? 0 : static_cast<DWORD>(-1L),
        WINHTTP_NO_REQUEST_DATA, 0, 0, 0
    );
    if (ok) ok = WinHttpReceiveResponse(hRequest, NULL);

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    if (ok) {
        ok = WinHttpQueryHeaders(
            hRequest,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &statusCode,
            &statusSize,
            WINHTTP_NO_HEADER_INDEX
        );
    }

    bool healthy = (ok && statusCode == 200);
    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return healthy;
}

bool BackendProcessManager::SendAuthorizedShutdownLoopback(
    uint16_t port,
    const std::string& token,
    uint32_t timeoutMs
) {
    if (token.empty()) return false;

    HINTERNET hSession = WinHttpOpen(L"GuptLifecycle/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, NULL, NULL, 0);
    if (!hSession) return false;

    int to = static_cast<int>(timeoutMs);
    WinHttpSetTimeouts(hSession, to, to, to, to);

    HINTERNET hConnect = WinHttpConnect(hSession, L"127.0.0.1", port, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }

    HINTERNET hRequest = WinHttpOpenRequest(
        hConnect,
        L"POST",
        kShutdownPath,
        NULL,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        0
    );
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    std::wstring header = std::wstring(kShutdownHeader) + Utf8ToWide(token);
    BOOL ok = WinHttpSendRequest(
        hRequest,
        header.c_str(),
        static_cast<DWORD>(header.size()),
        WINHTTP_NO_REQUEST_DATA,
        0,
        0,
        0
    );
    SecureZeroMemory(header.data(), header.size() * sizeof(wchar_t));
    if (ok) ok = WinHttpReceiveResponse(hRequest, NULL);

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    if (ok) {
        ok = WinHttpQueryHeaders(
            hRequest,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &statusCode,
            &statusSize,
            WINHTTP_NO_HEADER_INDEX
        );
    }

    bool accepted = (ok && statusCode == 200);
    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return accepted;
}

bool BackendProcessManager::SpawnBackendProcess(std::string& outError) {
    InitJobObject();

    std::string cmdLine = config_.commandOverride;
    std::string workDir = config_.workingDirOverride;
    if (cmdLine.empty()) {
        if (!DiscoverBackendLaunchCommand(config_.port, cmdLine, workDir)) {
            outError = "Could not locate AI backend executable or .venv Python.";
            return false;
        }
    }

    WipeString(shutdownToken_);
    shutdownToken_ = GenerateRandomHexToken(32);

    std::vector<wchar_t> envBlock;
    BuildChildEnvironmentBlock(shutdownToken_, envBlock);

    std::string logPath = EnsureLogDirectoryPath(config_.logFilePath);
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE hLog = CreateFileA(
        logPath.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &sa,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );

    STARTUPINFOEXW siEx{};
    siEx.StartupInfo.cb = sizeof(STARTUPINFOEXW);
    LPPROC_THREAD_ATTRIBUTE_LIST attrList = nullptr;
    DWORD creationFlags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;

    if (hLog != INVALID_HANDLE_VALUE) {
        siEx.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        siEx.StartupInfo.hStdInput = NULL;
        siEx.StartupInfo.hStdOutput = hLog;
        siEx.StartupInfo.hStdError = hLog;

        SIZE_T attrSize = 0;
        InitializeProcThreadAttributeList(NULL, 1, 0, &attrSize);
        if (attrSize > 0) {
            attrList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(), 0, attrSize));
            if (attrList && InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize)) {
                if (UpdateProcThreadAttribute(
                        attrList,
                        0,
                        PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                        &hLog,
                        sizeof(HANDLE),
                        NULL,
                        NULL)) {
                    siEx.lpAttributeList = attrList;
                    creationFlags |= EXTENDED_STARTUPINFO_PRESENT;
                }
            }
        }
    }

    std::wstring wideCmd = Utf8ToWide(cmdLine);
    std::vector<wchar_t> mutableCmd(wideCmd.begin(), wideCmd.end());
    mutableCmd.push_back(L'\0');

    std::wstring wideWorkDir = Utf8ToWide(workDir);
    LPCWSTR workDirPtr = wideWorkDir.empty() ? nullptr : wideWorkDir.c_str();

    PROCESS_INFORMATION pi{};
    BOOL created = CreateProcessW(
        NULL,
        mutableCmd.data(),
        NULL,
        NULL,
        (hLog != INVALID_HANDLE_VALUE) ? TRUE : FALSE,
        creationFlags,
        envBlock.data(),
        workDirPtr,
        &siEx.StartupInfo,
        &pi
    );

    WipeWcharBuffer(envBlock);
    if (attrList) {
        DeleteProcThreadAttributeList(attrList);
        HeapFree(GetProcessHeap(), 0, attrList);
    }
    if (hLog != INVALID_HANDLE_VALUE) {
        CloseHandle(hLog);
    }

    if (!created) {
        DWORD err = ::GetLastError();
        char buf[160];
        snprintf(buf, sizeof(buf), "Failed to launch AI backend process (Win32 error %lu).", err);
        outError = buf;
        return false;
    }

    CloseHandle(pi.hThread);
    if (backendJobHandle_ != NULL) {
        CloseHandle(backendJobHandle_);
        backendJobHandle_ = NULL;
    }
    backendJobHandle_ = CreateJobObjectA(NULL, NULL);
    if (backendJobHandle_ != NULL) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION bjeli{};
        bjeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(backendJobHandle_, JobObjectExtendedLimitInformation, &bjeli, sizeof(bjeli));
        AssignProcessToJobObject(backendJobHandle_, pi.hProcess);
    } else if (jobHandle_ != NULL) {
        AssignProcessToJobObject(jobHandle_, pi.hProcess);
    }
    backendProcess_ = pi.hProcess;
    backendPid_.store(pi.dwProcessId);
    ownsBackend_.store(true);

    char pidMsg[128];
    snprintf(pidMsg, sizeof(pidMsg), "Spawned managed AI backend (PID %lu) on 127.0.0.1:%u", pi.dwProcessId, static_cast<unsigned>(config_.port));
    AppendLifecycleLog(pidMsg);
    return true;
}

void BackendProcessManager::TerminateOwnedProcess(bool allowGracefulHttp) {
    if (!ownsBackend_.load() || backendProcess_ == NULL) {
        if (backendJobHandle_ != NULL) {
            TerminateJobObject(backendJobHandle_, 0);
            CloseHandle(backendJobHandle_);
            backendJobHandle_ = NULL;
        }
        ownsBackend_.store(false);
        backendPid_.store(0);
        return;
    }

    DWORD waitRes = WaitForSingleObject(backendProcess_, 0);
    if (waitRes != WAIT_OBJECT_0) {
        if (allowGracefulHttp && !shutdownToken_.empty()) {
            SendAuthorizedShutdownLoopback(config_.port, shutdownToken_, (std::min)(config_.shutdownTimeoutMs, 1500u));
        }
        waitRes = WaitForSingleObject(backendProcess_, config_.shutdownTimeoutMs);
        if (waitRes != WAIT_OBJECT_0) {
            AppendLifecycleLog("Graceful backend shutdown timed out; terminating process tree.");
            if (backendJobHandle_ != NULL) {
                TerminateJobObject(backendJobHandle_, 0);
            } else {
                TerminateProcess(backendProcess_, 0);
            }
            WaitForSingleObject(backendProcess_, 1500);
        } else {
            AppendLifecycleLog("AI backend exited gracefully.");
        }
    }

    if (backendJobHandle_ != NULL) {
        // Ensure any remaining child processes under venv launcher shim are terminated
        TerminateJobObject(backendJobHandle_, 0);
        CloseHandle(backendJobHandle_);
        backendJobHandle_ = NULL;
    }
    CloseHandle(backendProcess_);
    backendProcess_ = NULL;
    ownsBackend_.store(false);
    backendPid_.store(0);
    WipeString(shutdownToken_);
}

void BackendProcessManager::Start() {
    if (running_.exchange(true)) return;
    stopRequested_.store(false);
    InitJobObject();
    monitorThread_ = std::thread(&BackendProcessManager::MonitorLoop, this);
}

void BackendProcessManager::Stop() {
    if (!running_.load()) {
        if (jobHandle_ != NULL) {
            CloseHandle(jobHandle_);
            jobHandle_ = NULL;
        }
        return;
    }
    stopRequested_.store(true);
    wakeCv_.notify_all();
    if (monitorThread_.joinable()) {
        monitorThread_.join();
    }
    TerminateOwnedProcess(true);
    if (jobHandle_ != NULL) {
        CloseHandle(jobHandle_);
        jobHandle_ = NULL;
    }
    managedMode_.store(false);
    running_.store(false);
    SetState(BackendState::Stopped, "AI Backend stopped");
}

void BackendProcessManager::MonitorLoop() {
    SetState(BackendState::Starting, "Checking AI backend health...");

    if (ProbeHealthLoopback(config_.port, 900)) {
        managedMode_.store(false);
        ownsBackend_.store(false);
        backendPid_.store(0);
        SetState(BackendState::ReadyExternal, "AI Backend: Connected (external instance)");
        NotifyReady(false);
    } else {
        managedMode_.store(true);
        std::string spawnErr;
        if (!SpawnBackendProcess(spawnErr)) {
            SetState(BackendState::Failed, spawnErr);
            return;
        }

        const ULONGLONG deadline = GetTickCount64() + config_.startupTimeoutMs;
        bool becameHealthy = false;
        while (!stopRequested_.load() && GetTickCount64() < deadline) {
            if (backendProcess_ != NULL && WaitForSingleObject(backendProcess_, 0) == WAIT_OBJECT_0) {
                DWORD exitCode = 0;
                GetExitCodeProcess(backendProcess_, &exitCode);
                TerminateOwnedProcess(false);
                char msg[160];
                snprintf(msg, sizeof(msg), "AI backend exited during startup (exit code %lu).", exitCode);
                SetState(BackendState::Failed, msg);
                return;
            }
            if (ProbeHealthLoopback(config_.port, 600)) {
                becameHealthy = true;
                break;
            }
            std::unique_lock<std::mutex> lk(wakeMtx_);
            wakeCv_.wait_for(lk, std::chrono::milliseconds(150), [this]() { return stopRequested_.load(); });
        }

        if (stopRequested_.load()) return;

        if (!becameHealthy) {
            TerminateOwnedProcess(false);
            SetState(BackendState::Failed, "Timed out waiting for AI backend /health readiness.");
            return;
        }

        SetState(BackendState::ReadyManaged, "AI Backend: Connected");
        NotifyReady(false);
    }

    // Ongoing health & crash recovery loop
    uint32_t consecutiveHealthFails = 0;
    while (!stopRequested_.load()) {
        {
            std::unique_lock<std::mutex> lk(wakeMtx_);
            wakeCv_.wait_for(lk, std::chrono::milliseconds(config_.healthIntervalMs), [this]() { return stopRequested_.load(); });
        }
        if (stopRequested_.load()) break;

        if (managedMode_.load()) {
            bool missingOrCrashed = (backendProcess_ == NULL) || (WaitForSingleObject(backendProcess_, 0) == WAIT_OBJECT_0);
            bool healthy = missingOrCrashed ? false : ProbeHealthLoopback(config_.port, 1000);
            if (!missingOrCrashed && healthy) {
                consecutiveHealthFails = 0;
                continue;
            }

            if (!missingOrCrashed) {
                consecutiveHealthFails++;
                if (consecutiveHealthFails < 3) {
                    continue;
                }
                AppendLifecycleLog("Managed AI backend failed 3 consecutive health checks; restarting.");
            } else {
                AppendLifecycleLog("Managed AI backend terminated unexpectedly; initiating restart.");
            }

            TerminateOwnedProcess(false);
            consecutiveHealthFails = 0;

            uint32_t attempt = restartCount_.fetch_add(1) + 1;
            if (attempt > config_.maxRestarts) {
                SetState(BackendState::Failed, "AI backend crashed repeatedly; auto-restart limit reached.");
                return;
            }

            char msg[128];
            snprintf(msg, sizeof(msg), "AI backend restarting (attempt %u/%u)...", attempt, config_.maxRestarts);
            SetState(BackendState::Restarting, msg);

            uint32_t backoffMs = (std::min)(3000u, 400u * attempt);
            {
                std::unique_lock<std::mutex> lk(wakeMtx_);
                wakeCv_.wait_for(lk, std::chrono::milliseconds(backoffMs), [this]() { return stopRequested_.load(); });
            }
            if (stopRequested_.load()) break;

            // Avoid duplicating if another healthy instance appeared during backoff
            if (ProbeHealthLoopback(config_.port, 800)) {
                ownsBackend_.store(false);
                SetState(BackendState::ReadyExternal, "AI Backend: Connected (external instance)");
                NotifyReady(true);
                continue;
            }

            std::string spawnErr;
            if (!SpawnBackendProcess(spawnErr)) {
                SetState(BackendState::Failed, spawnErr);
                return;
            }

            const ULONGLONG restartDeadline = GetTickCount64() + config_.startupTimeoutMs;
            bool restartedHealthy = false;
            while (!stopRequested_.load() && GetTickCount64() < restartDeadline) {
                if (backendProcess_ != NULL && WaitForSingleObject(backendProcess_, 0) == WAIT_OBJECT_0) {
                    break;
                }
                if (ProbeHealthLoopback(config_.port, 600)) {
                    restartedHealthy = true;
                    break;
                }
                std::unique_lock<std::mutex> lk(wakeMtx_);
                wakeCv_.wait_for(lk, std::chrono::milliseconds(150), [this]() { return stopRequested_.load(); });
            }

            if (stopRequested_.load()) break;

            if (!restartedHealthy) {
                TerminateOwnedProcess(false);
                SetState(BackendState::Restarting, "AI backend restart did not pass /health; retrying...");
                continue;
            }

            SetState(BackendState::ReadyManaged, "AI Backend: Reconnected");
            NotifyReady(true);
        } else {
            // External backend check: notify if external backend vanishes or recovers
            bool healthy = ProbeHealthLoopback(config_.port, 1000);
            BackendState cur = GetState();
            if (!healthy && cur == BackendState::ReadyExternal) {
                SetState(BackendState::Restarting, "External AI backend unavailable; waiting or reconnecting...");
            } else if (healthy && cur != BackendState::ReadyExternal) {
                SetState(BackendState::ReadyExternal, "AI Backend: Reconnected (external instance)");
                NotifyReady(true);
            }
        }
    }
}

} // namespace gupt::core::lifecycle
