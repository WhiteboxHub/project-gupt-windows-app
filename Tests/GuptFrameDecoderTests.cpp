#include "Core/Capture/RemoteFrameDecoder.h"
#include "Shared/Protocol.h"

#include <atomic>
#include <cassert>
#include <cstring>
#include <mutex>
#include <vector>

int main() {
    gupt::core::capture::RemoteFrameDecoder decoder;
    std::mutex frameMutex;
    std::vector<uint8_t> latestFrame;
    uint32_t frameWidth = 0;
    uint32_t frameHeight = 0;
    std::atomic<bool> frameDirty{false};

    const std::vector<uint8_t> empty;
    assert(!decoder.Process(empty, frameMutex, latestFrame, frameWidth, frameHeight, frameDirty));

    gupt::shared::FrameDataHeader header{};
    header.totalWidth = 8193;
    header.totalHeight = 1;
    std::vector<uint8_t> packet(sizeof(header));
    std::memcpy(packet.data(), &header, sizeof(header));
    assert(!decoder.Process(packet, frameMutex, latestFrame, frameWidth, frameHeight, frameDirty));

    header.totalWidth = 8192;
    header.totalHeight = 8192; // Exceeds the configured decoded-pixel budget.
    std::memcpy(packet.data(), &header, sizeof(header));
    assert(!decoder.Process(packet, frameMutex, latestFrame, frameWidth, frameHeight, frameDirty));

    header.totalWidth = 2;
    header.totalHeight = 2;
    std::memcpy(packet.data(), &header, sizeof(header)); // Missing encoded frame bytes.
    assert(!decoder.Process(packet, frameMutex, latestFrame, frameWidth, frameHeight, frameDirty));

    assert(latestFrame.empty());
    assert(frameWidth == 0 && frameHeight == 0);
    assert(!frameDirty.load());
    return 0;
}
