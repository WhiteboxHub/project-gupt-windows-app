#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "../IPC/NamedPipeBridge.h"

namespace gupt {
namespace core {
namespace capture {

struct RemoteFrameView {
    std::mutex* frameMutex = nullptr;
    const std::vector<uint8_t>* latestFrame = nullptr;
    const uint32_t* frameWidth = nullptr;
    const uint32_t* frameHeight = nullptr;
    const bool* isConnected = nullptr;
    const bool* usingRelay = nullptr;
    std::function<bool()> isConnectedFn;
    std::function<bool()> usingRelayFn;
};

struct CopiedRemoteFrame {
    bool connected = false;
    bool usingRelay = false;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> bgraPixels;
};

// Provides user-authorized snapshots of the latest remote Host frame displayed by Gupt Client.
class ScreenshotService {
public:
    ScreenshotService() = default;
    explicit ScreenshotService(RemoteFrameView view);

    void SetRemoteFrameView(RemoteFrameView view);

    // Lightweight status snapshot for NamedPipeBridge HEALTH_CHECK.
    gupt::core::ipc::BridgeStatusSnapshot GetStatusSnapshot() const;

    // Copies the latest remote Host frame under g_FrameMutex, then encodes outside the lock via WIC.
    gupt::core::ipc::BridgeScreenshotResult CaptureRemoteFrame(
        const gupt::core::ipc::BridgeScreenshotRequest& request) const;

    // Encodes a 32bpp BGRA top-down pixel buffer into PNG or JPEG via WIC.
    static bool EncodeBgra32(
        const std::vector<uint8_t>& bgraPixels,
        uint32_t width,
        uint32_t height,
        const std::string& format,
        int quality,
        std::vector<uint8_t>& outEncoded,
        std::string& outError);

private:
    CopiedRemoteFrame CopyLatestFrameSafely() const;

    mutable std::mutex m_ViewMtx;
    RemoteFrameView m_View;
};

} // namespace capture
} // namespace core
} // namespace gupt
