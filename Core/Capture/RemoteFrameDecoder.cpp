#include "RemoteFrameDecoder.h"

#include "Shared/Protocol.h"

#include <cstring>
#include <limits>
#include <shlwapi.h>

#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace gupt::core::capture {

RemoteFrameDecoder::~RemoteFrameDecoder() {
    if (factory_) {
        factory_->Release();
        factory_ = nullptr;
    }
}

bool RemoteFrameDecoder::Process(
    const std::vector<uint8_t>& packet,
    std::mutex& frameMutex,
    std::vector<uint8_t>& latestFrame,
    uint32_t& frameWidth,
    uint32_t& frameHeight,
    std::atomic<bool>& frameDirty
) {
    if (packet.size() < sizeof(gupt::shared::FrameDataHeader)) return false;

    std::unique_lock<std::mutex> lock(frameMutex, std::defer_lock);
    if (!lock.try_lock()) return false;

    const auto* header = reinterpret_cast<const gupt::shared::FrameDataHeader*>(packet.data());
    const uint64_t totalPixels = static_cast<uint64_t>(header->totalWidth) * header->totalHeight;
    if (header->totalWidth == 0 || header->totalHeight == 0 ||
        header->totalWidth > 8192 || header->totalHeight > 8192 ||
        totalPixels > 32u * 1024u * 1024u) {
        return false;
    }

    const size_t jpegSize = packet.size() - sizeof(gupt::shared::FrameDataHeader);
    if (jpegSize == 0 || jpegSize > (std::numeric_limits<UINT>::max)()) return false;

    IStream* stream = SHCreateMemStream(
        packet.data() + sizeof(gupt::shared::FrameDataHeader),
        static_cast<UINT>(jpegSize)
    );
    if (!stream) return false;

    if (!factory_) {
        CoCreateInstance(
            CLSID_WICImagingFactory,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&factory_)
        );
    }
    if (!factory_) {
        stream->Release();
        return false;
    }

    IWICBitmapDecoder* decoder = nullptr;
    const HRESULT decoderResult = factory_->CreateDecoderFromStream(
        stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder
    );
    if (FAILED(decoderResult) || !decoder) {
        stream->Release();
        return false;
    }

    IWICBitmapFrameDecode* frame = nullptr;
    const HRESULT frameResult = decoder->GetFrame(0, &frame);
    if (FAILED(frameResult) || !frame) {
        decoder->Release();
        stream->Release();
        return false;
    }

    IWICFormatConverter* converter = nullptr;
    const HRESULT converterResult = factory_->CreateFormatConverter(&converter);
    if (FAILED(converterResult) || !converter) {
        frame->Release();
        decoder->Release();
        stream->Release();
        return false;
    }

    bool updated = false;
    const HRESULT initResult = converter->Initialize(
        frame,
        GUID_WICPixelFormat32bppBGR,
        WICBitmapDitherTypeNone,
        nullptr,
        0.0,
        WICBitmapPaletteTypeCustom
    );

    UINT tileWidth = 0;
    UINT tileHeight = 0;
    if (SUCCEEDED(initResult) && SUCCEEDED(converter->GetSize(&tileWidth, &tileHeight)) &&
        tileWidth > 0 && tileHeight > 0 && tileWidth <= 4096 && tileHeight <= 4096) {
        const size_t requiredBytes = static_cast<size_t>(tileWidth) * tileHeight * 4;
        if (pixelBuffer_.size() < requiredBytes) pixelBuffer_.resize(requiredBytes);
        const HRESULT copyResult = converter->CopyPixels(
            nullptr,
            tileWidth * 4,
            static_cast<UINT>(pixelBuffer_.size()),
            pixelBuffer_.data()
        );

        if (SUCCEEDED(copyResult)) {
            if (latestFrame.empty() || frameWidth != header->totalWidth || frameHeight != header->totalHeight) {
                frameWidth = header->totalWidth;
                frameHeight = header->totalHeight;
                latestFrame.assign(static_cast<size_t>(frameWidth) * frameHeight * 4, 0);
            }

            if (tileWidth <= frameWidth && tileHeight <= frameHeight &&
                header->targetX <= frameWidth - tileWidth &&
                header->targetY <= frameHeight - tileHeight) {
                for (uint32_t row = 0; row < tileHeight; ++row) {
                    const size_t destinationOffset =
                        (static_cast<size_t>(header->targetY + row) * frameWidth + header->targetX) * 4;
                    const size_t sourceOffset = static_cast<size_t>(row) * tileWidth * 4;
                    std::memcpy(&latestFrame[destinationOffset], &pixelBuffer_[sourceOffset], tileWidth * 4);
                }
                frameDirty.store(true);
                updated = true;
            }
        }
    }

    converter->Release();
    frame->Release();
    decoder->Release();
    stream->Release();
    return updated;
}

} // namespace gupt::core::capture
