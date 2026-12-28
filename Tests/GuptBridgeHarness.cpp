#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

#include "../Core/Capture/ScreenshotService.h"
#include "../Core/IPC/NamedPipeBridge.h"

using namespace gupt::core::capture;
using namespace gupt::core::ipc;

namespace {

std::atomic<bool> g_KeepRunning{true};

std::vector<uint8_t> MakeTestBgraFrame(uint32_t w, uint32_t h) {
    std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4, 0);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            size_t idx = (static_cast<size_t>(y) * w + x) * 4;
            bgra[idx + 0] = static_cast<uint8_t>((x * 3) & 0xFF);
            bgra[idx + 1] = static_cast<uint8_t>((y * 5) & 0xFF);
            bgra[idx + 2] = static_cast<uint8_t>(((x + y) * 2) & 0xFF);
            bgra[idx + 3] = 0xFF;
        }
    }
    return bgra;
}

std::wstring ToWide(const char* s) {
    if (!s) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 1) return L"";
    std::wstring w(n - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}

} // namespace

// Standalone C++ IPC server harness for real cross-process Python <-> C++ Named Pipe testing.
// Usage: GuptBridgeHarness.exe <pipe_name> <token_file_path> [width] [height]
int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "Usage: GuptBridgeHarness.exe <pipe_name> <token_file_path> [width] [height]\n";
        return 2;
    }

    BridgeConfig cfg;
    cfg.pipeName = ToWide(argv[1]);
    cfg.tokenFilePath = ToWide(argv[2]);
    cfg.ioTimeoutMs = 3000;

    uint32_t width = (argc >= 4) ? static_cast<uint32_t>(std::stoul(argv[3])) : 1920u;
    uint32_t height = (argc >= 5) ? static_cast<uint32_t>(std::stoul(argv[4])) : 1080u;

    std::mutex frameMtx;
    std::vector<uint8_t> frame = MakeTestBgraFrame(width, height);
    bool isConnected = true;
    bool usingRelay = false;

    ScreenshotService svc(RemoteFrameView{&frameMtx, &frame, &width, &height, &isConnected, &usingRelay});
    NamedPipeBridge bridge(cfg);
    bridge.SetStatusCallback([&svc]() { return svc.GetStatusSnapshot(); });
    bridge.SetScreenshotCallback([&svc](const BridgeScreenshotRequest& req) {
        return svc.CaptureRemoteFrame(req);
    });

    if (!bridge.Start()) {
        std::cerr << "FAILED_TO_START_BRIDGE\n";
        return 1;
    }

    std::cout << "BRIDGE_READY\n" << std::flush;

    std::string line;
    while (g_KeepRunning.load() && std::getline(std::cin, line)) {
        if (line == "DISCONNECT") {
            isConnected = false;
            std::cout << "STATE_DISCONNECTED\n" << std::flush;
        } else if (line == "CONNECT") {
            isConnected = true;
            std::cout << "STATE_CONNECTED\n" << std::flush;
        } else if (line == "CLEAR_FRAME") {
            std::lock_guard<std::mutex> lk(frameMtx);
            frame.clear();
            std::cout << "FRAME_CLEARED\n" << std::flush;
        } else if (line == "RESTORE_FRAME") {
            std::lock_guard<std::mutex> lk(frameMtx);
            frame = MakeTestBgraFrame(width, height);
            std::cout << "FRAME_RESTORED\n" << std::flush;
        } else if (line == "QUIT") {
            break;
        }
    }

    bridge.Stop();
    return 0;
}
