#include "Core/Lifecycle/BackendProcessManager.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <tlhelp32.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

using gupt::core::lifecycle::BackendManagerConfig;
using gupt::core::lifecycle::BackendProcessManager;
using gupt::core::lifecycle::BackendState;

namespace {

bool WaitUntil(const std::function<bool()>& pred, uint32_t timeoutMs = 20000) {
    auto start = std::chrono::steady_clock::now();
    while (true) {
        if (pred()) return true;
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start
        ).count();
        if (elapsed >= timeoutMs) return false;
        Sleep(50);
    }
}

std::string FindPythonExeAndWorkDir(std::string& outWorkDir) {
    std::string cmd;
    if (BackendProcessManager::DiscoverBackendLaunchCommand(18765, cmd, outWorkDir)) {
        // Extract quoted executable or build explicitly from outWorkDir
        return outWorkDir + "\\.venv\\Scripts\\python.exe";
    }
    return "";
}

void KillProcessTree(DWORD rootPid) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32 pe{};
        pe.dwSize = sizeof(pe);
        if (Process32First(snap, &pe)) {
            do {
                if (pe.th32ParentProcessID == rootPid && pe.th32ProcessID != rootPid) {
                    KillProcessTree(pe.th32ProcessID);
                }
            } while (Process32Next(snap, &pe));
        }
        CloseHandle(snap);
    }
    HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, rootPid);
    if (h != NULL) {
        TerminateProcess(h, 99);
        WaitForSingleObject(h, 3000);
        CloseHandle(h);
    }
}

void TestStartupReadinessShutdownAuthAndCleanup() {
    std::string workDir;
    std::string pyExe = FindPythonExeAndWorkDir(workDir);
    assert(!pyExe.empty());

    BackendManagerConfig cfg;
    cfg.port = 18765;
    cfg.startupTimeoutMs = 20000;
    cfg.healthIntervalMs = 500;
    cfg.shutdownTimeoutMs = 4000;
    cfg.commandOverride = "\"" + pyExe + "\" -m desktop.main --backend-only --port 18765";
    cfg.workingDirOverride = workDir;

    std::atomic<int> readyEvents{0};
    std::atomic<bool> lastIsRestart{true};
    BackendProcessManager mgr(cfg);
    mgr.SetReadyCallback([&](bool isRestart) {
        lastIsRestart.store(isRestart);
        readyEvents.fetch_add(1);
    });

    mgr.Start();
    assert(WaitUntil([&]() { return mgr.IsReady(); }, 20000));
    assert(mgr.GetState() == BackendState::ReadyManaged);
    assert(mgr.OwnsBackend());
    DWORD pid = mgr.GetBackendPid();
    assert(pid != 0);
    assert(readyEvents.load() == 1);
    assert(lastIsRestart.load() == false);
    assert(BackendProcessManager::ProbeHealthLoopback(18765, 1000));

    // Reject unauthorized shutdown attempt (wrong token)
    assert(!BackendProcessManager::SendAuthorizedShutdownLoopback(18765, "invalid-token", 1000));
    assert(!BackendProcessManager::SendAuthorizedShutdownLoopback(18765, "", 1000));
    assert(BackendProcessManager::ProbeHealthLoopback(18765, 1000));

    // Graceful Stop via authorized token + WaitForSingleObject
    mgr.Stop();
    assert(mgr.GetState() == BackendState::Stopped);
    assert(!mgr.OwnsBackend());
    assert(!BackendProcessManager::ProbeHealthLoopback(18765, 600));

    HANDLE hCheck = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (hCheck != NULL) {
        DWORD w = WaitForSingleObject(hCheck, 2000);
        CloseHandle(hCheck);
        assert(w == WAIT_OBJECT_0);
    }
    printf("[PASS] TestStartupReadinessShutdownAuthAndCleanup (pid=%lu)\n", pid);
}

void TestExternalAlreadyRunningBackendNotDuplicated() {
    std::string workDir;
    std::string pyExe = FindPythonExeAndWorkDir(workDir);
    assert(!pyExe.empty());

    // Start an independent external backend process on port 18766
    std::string extCmd = "\"" + pyExe + "\" -m desktop.main --backend-only --port 18766";
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::string mutCmd = extCmd;
    assert(CreateProcessA(NULL, mutCmd.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, workDir.c_str(), &si, &pi));
    CloseHandle(pi.hThread);

    assert(WaitUntil([&]() { return BackendProcessManager::ProbeHealthLoopback(18766, 500); }, 20000));

    BackendManagerConfig cfg;
    cfg.port = 18766;
    cfg.healthIntervalMs = 500;
    BackendProcessManager mgr(cfg);
    mgr.Start();

    assert(WaitUntil([&]() { return mgr.IsReady(); }, 5000));
    assert(mgr.GetState() == BackendState::ReadyExternal);
    assert(!mgr.OwnsBackend());
    assert(mgr.GetBackendPid() == 0);

    // Stopping manager must NOT kill the pre-existing external backend
    mgr.Stop();
    assert(BackendProcessManager::ProbeHealthLoopback(18766, 800));

    KillProcessTree(pi.dwProcessId);
    CloseHandle(pi.hProcess);
    printf("[PASS] TestExternalAlreadyRunningBackendNotDuplicated\n");
}

void TestStartupFailureHandledCleanly() {
    BackendManagerConfig cfg;
    cfg.port = 18767;
    cfg.startupTimeoutMs = 3000;
    cfg.commandOverride = "cmd.exe /c exit 7";

    BackendProcessManager mgr(cfg);
    mgr.Start();

    assert(WaitUntil([&]() { return mgr.GetState() == BackendState::Failed; }, 5000));
    assert(!mgr.IsReady());
    assert(!mgr.GetLastError().empty());
    mgr.Stop();
    printf("[PASS] TestStartupFailureHandledCleanly (err=%s)\n", mgr.GetLastError().c_str());
}

void TestUnexpectedCrashTriggersRestartAndReconnect() {
    std::string workDir;
    std::string pyExe = FindPythonExeAndWorkDir(workDir);
    assert(!pyExe.empty());

    BackendManagerConfig cfg;
    cfg.port = 18768;
    cfg.startupTimeoutMs = 20000;
    cfg.healthIntervalMs = 300;
    cfg.shutdownTimeoutMs = 4000;
    cfg.maxRestarts = 3;
    cfg.commandOverride = "\"" + pyExe + "\" -m desktop.main --backend-only --port 18768";
    cfg.workingDirOverride = workDir;

    std::atomic<int> readyCount{0};
    std::atomic<bool> sawRestartCallback{false};
    BackendProcessManager mgr(cfg);
    mgr.SetReadyCallback([&](bool isRestart) {
        readyCount.fetch_add(1);
        if (isRestart) sawRestartCallback.store(true);
    });

    mgr.Start();
    assert(WaitUntil([&]() { return mgr.IsReady(); }, 20000));
    DWORD pid1 = mgr.GetBackendPid();
    assert(pid1 != 0);
    assert(readyCount.load() == 1);

    // Simulate unexpected crash by killing pid1 and its child python interpreter tree
    KillProcessTree(pid1);

    // Expect automatic restart, new PID, ReadyCallback(isRestart=true), and healthy /health
    assert(WaitUntil([&]() {
        return sawRestartCallback.load() && mgr.IsReady() && mgr.GetBackendPid() != 0 && mgr.GetBackendPid() != pid1;
    }, 25000));

    DWORD pid2 = mgr.GetBackendPid();
    HANDLE hPid2 = OpenProcess(SYNCHRONIZE, FALSE, pid2);
    assert(hPid2 != NULL);
    assert(WaitForSingleObject(hPid2, 0) == WAIT_TIMEOUT);
    CloseHandle(hPid2);
    assert(mgr.GetRestartCount() >= 1);
    assert(BackendProcessManager::ProbeHealthLoopback(18768, 1000));

    mgr.Stop();
    assert(!BackendProcessManager::ProbeHealthLoopback(18768, 600));
    printf("[PASS] TestUnexpectedCrashTriggersRestartAndReconnect (pid1=%lu -> pid2=%lu)\n", pid1, pid2);
}

void TestJobObjectAssignsChildProcess() {
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::string cmd = "cmd.exe /c ping -n 30 127.0.0.1 >nul";
    assert(CreateProcessA(NULL, cmd.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi));
    CloseHandle(pi.hThread);

    {
        BackendProcessManager mgr;
        assert(mgr.AssignChildProcess(pi.hProcess));
        mgr.Stop();
    }

    // Even without calling TerminateProcess explicitly, closing the Job Object terminates ping/cmd
    DWORD w = WaitForSingleObject(pi.hProcess, 3000);
    if (w != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 0);
    }
    CloseHandle(pi.hProcess);
    assert(w == WAIT_OBJECT_0);
    printf("[PASS] TestJobObjectAssignsChildProcess\n");
}

} // namespace

int main() {
    printf("Running Gupt Phase 3 Backend Lifecycle tests...\n");
    TestStartupReadinessShutdownAuthAndCleanup();
    TestExternalAlreadyRunningBackendNotDuplicated();
    TestStartupFailureHandledCleanly();
    TestUnexpectedCrashTriggersRestartAndReconnect();
    TestJobObjectAssignsChildProcess();
    printf("All 5 Gupt Phase 3 lifecycle tests PASSED.\n");
    return 0;
}
