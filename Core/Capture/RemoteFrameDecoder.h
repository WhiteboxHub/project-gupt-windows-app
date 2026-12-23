#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>
#include <wincodec.h>

namespace gupt::core::capture {

class RemoteFrameDecoder {
public:
    RemoteFrameDecoder() = default;
    ~RemoteFrameDecoder();

    RemoteFrameDecoder(const RemoteFrameDecoder&) = delete;
    RemoteFrameDecoder& operator=(const RemoteFrameDecoder&) = delete;

    bool Process(
        const std::vector<uint8_t>& packet,
        std::mutex& frameMutex,
        std::vector<uint8_t>& latestFrame,
        uint32_t& frameWidth,
        uint32_t& frameHeight,
        std::atomic<bool>& frameDirty
    );

private:
    IWICImagingFactory* factory_ = nullptr;
    std::vector<uint8_t> pixelBuffer_;
};

} // namespace gupt::core::capture
