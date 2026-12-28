#include "ScreenshotService.h"

#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <chrono>
#include <cstring>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace gupt {
namespace core {
namespace capture {

using Microsoft::WRL::ComPtr;

namespace {

constexpr uint32_t kMaxSupportedDimension = 7680; // Up to 8K width/height

struct ScopedComInit {
    bool shouldUninit = false;
    ScopedComInit() {
        HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
        if (hr == S_OK || hr == S_FALSE) {
            shouldUninit = true;
        }
    }
    ~ScopedComInit() {
        if (shouldUninit) {
            CoUninitialize();
        }
    }
};

uint64_t CurrentEpochMs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

} // namespace

ScreenshotService::ScreenshotService(RemoteFrameView view)
    : m_View(view) {}

void ScreenshotService::SetRemoteFrameView(RemoteFrameView view) {
    std::lock_guard<std::mutex> lk(m_ViewMtx);
    m_View = view;
}

CopiedRemoteFrame ScreenshotService::CopyLatestFrameSafely() const {
    RemoteFrameView view;
    {
        std::lock_guard<std::mutex> lk(m_ViewMtx);
        view = m_View;
    }

    CopiedRemoteFrame copy;
    if (!view.frameMutex || !view.latestFrame || !view.frameWidth || !view.frameHeight || (!view.isConnected && !view.isConnectedFn)) {
        return copy;
    }

    copy.connected = view.isConnectedFn ? view.isConnectedFn() : *view.isConnected;
    copy.usingRelay = view.usingRelayFn ? view.usingRelayFn() : (view.usingRelay ? *view.usingRelay : false);
    if (!copy.connected) {
        return copy;
    }

    // Hold g_FrameMutex strictly for the in-memory copy; never hold it during WIC encoding.
    std::lock_guard<std::mutex> frameLk(*view.frameMutex);
    copy.width = *view.frameWidth;
    copy.height = *view.frameHeight;
    if (!view.latestFrame->empty()) {
        copy.bgraPixels = *view.latestFrame;
    }
    return copy;
}

gupt::core::ipc::BridgeStatusSnapshot ScreenshotService::GetStatusSnapshot() const {
    RemoteFrameView view;
    {
        std::lock_guard<std::mutex> lk(m_ViewMtx);
        view = m_View;
    }

    gupt::core::ipc::BridgeStatusSnapshot snap;
    if ((!view.isConnected && !view.isConnectedFn) || !view.frameMutex || !view.latestFrame || !view.frameWidth || !view.frameHeight) {
        return snap;
    }

    snap.sessionConnected = view.isConnectedFn ? view.isConnectedFn() : *view.isConnected;
    if (!snap.sessionConnected) {
        snap.transport = "disconnected";
        return snap;
    }

    const bool relay = view.usingRelayFn ? view.usingRelayFn() : (view.usingRelay ? *view.usingRelay : false);
    snap.transport = relay ? "relay" : "lan";

    std::unique_lock<std::mutex> lk(*view.frameMutex, std::try_to_lock);
    if (lk.owns_lock()) {
        snap.hasFrame = !view.latestFrame->empty() && *view.frameWidth > 0 && *view.frameHeight > 0;
        snap.frameWidth = snap.hasFrame ? *view.frameWidth : 0;
        snap.frameHeight = snap.hasFrame ? *view.frameHeight : 0;
    }
    return snap;
}

bool ScreenshotService::EncodeBgra32(
    const std::vector<uint8_t>& bgraPixels,
    uint32_t width,
    uint32_t height,
    const std::string& format,
    int quality,
    std::vector<uint8_t>& outEncoded,
    std::string& outError) {
    outEncoded.clear();
    outError.clear();

    if (width == 0 || height == 0 || width > kMaxSupportedDimension || height > kMaxSupportedDimension) {
        outError = "Invalid remote frame dimensions";
        return false;
    }

    const uint64_t expectedBytes = static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * 4ULL;
    if (bgraPixels.size() < expectedBytes) {
        outError = "Remote frame buffer size is smaller than expected";
        return false;
    }

    if (format != "png" && format != "jpeg") {
        outError = "Unsupported image format (expected png or jpeg)";
        return false;
    }

    // Convert 32bpp BGRX -> contiguous 24bpp BGR for universal PNG and JPEG WIC support.
    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    std::vector<uint8_t> bgr24(pixelCount * 3);
    for (size_t i = 0; i < pixelCount; ++i) {
        bgr24[i * 3 + 0] = bgraPixels[i * 4 + 0];
        bgr24[i * 3 + 1] = bgraPixels[i * 4 + 1];
        bgr24[i * 3 + 2] = bgraPixels[i * 4 + 2];
    }

    ScopedComInit comGuard;

    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory,
        NULL,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&factory));
    if (FAILED(hr) || !factory) {
        outError = "Failed to initialize WIC imaging factory";
        return false;
    }

    const GUID containerGuid = (format == "jpeg") ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng;
    ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(containerGuid, NULL, &encoder);
    if (FAILED(hr) || !encoder) {
        outError = "Failed to create WIC image encoder";
        return false;
    }

    ComPtr<IStream> stream;
    hr = CreateStreamOnHGlobal(NULL, TRUE, &stream);
    if (FAILED(hr) || !stream) {
        outError = "Failed to create WIC memory stream";
        return false;
    }

    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) {
        outError = "Failed to initialize WIC encoder stream";
        return false;
    }

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    hr = encoder->CreateNewFrame(&frame, &props);
    if (FAILED(hr) || !frame) {
        outError = "Failed to create WIC frame";
        return false;
    }

    if (format == "jpeg" && props) {
        const int clampedQuality = (quality < 10) ? 10 : (quality > 100 ? 100 : quality);
        PROPBAG2 opts[2] = {};
        VARIANT vals[2];
        VariantInit(&vals[0]);
        VariantInit(&vals[1]);
        opts[0].pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        vals[0].vt = VT_R4;
        vals[0].fltVal = static_cast<float>(clampedQuality) / 100.0f;
        opts[1].pstrName = const_cast<LPOLESTR>(L"JpegYCrCbSubsampling");
        vals[1].vt = VT_UI1;
        vals[1].bVal = 0x02; // 4:4:4 subsampling for crisp remote desktop text
        props->Write(2, opts, vals);
    }

    hr = frame->Initialize(props.Get());
    if (FAILED(hr)) {
        outError = "Failed to initialize WIC frame properties";
        return false;
    }

    hr = frame->SetSize(width, height);
    if (FAILED(hr)) {
        outError = "Failed to set WIC frame size";
        return false;
    }

    WICPixelFormatGUID pixelFmt = GUID_WICPixelFormat24bppBGR;
    hr = frame->SetPixelFormat(&pixelFmt);
    if (FAILED(hr)) {
        outError = "Failed to set WIC 24bppBGR pixel format";
        return false;
    }

    const UINT stride = width * 3;
    hr = frame->WritePixels(height, stride, static_cast<UINT>(bgr24.size()), bgr24.data());
    if (FAILED(hr)) {
        outError = "Failed to write pixels to WIC encoder";
        return false;
    }

    hr = frame->Commit();
    if (FAILED(hr)) {
        outError = "Failed to commit WIC frame";
        return false;
    }

    hr = encoder->Commit();
    if (FAILED(hr)) {
        outError = "Failed to commit WIC image stream";
        return false;
    }

    STATSTG stat{};
    hr = stream->Stat(&stat, STATFLAG_NONAME);
    if (FAILED(hr) || stat.cbSize.QuadPart == 0 || stat.cbSize.QuadPart > gupt::core::ipc::kMaxBridgePayloadBytes) {
        outError = "Encoded screenshot exceeds valid size bounds";
        return false;
    }

    const size_t totalBytes = static_cast<size_t>(stat.cbSize.QuadPart);
    outEncoded.resize(totalBytes);
    LARGE_INTEGER zero{};
    hr = stream->Seek(zero, STREAM_SEEK_SET, NULL);
    if (FAILED(hr)) {
        outEncoded.clear();
        outError = "Failed to rewind WIC memory stream";
        return false;
    }

    ULONG bytesRead = 0;
    hr = stream->Read(outEncoded.data(), static_cast<ULONG>(totalBytes), &bytesRead);
    if (FAILED(hr) || bytesRead != totalBytes) {
        outEncoded.clear();
        outError = "Failed to read encoded screenshot bytes";
        return false;
    }

    return true;
}

gupt::core::ipc::BridgeScreenshotResult ScreenshotService::CaptureRemoteFrame(
    const gupt::core::ipc::BridgeScreenshotRequest& request) const {
    gupt::core::ipc::BridgeScreenshotResult result;
    result.format = request.format.empty() ? "png" : request.format;

    if (result.format != "png" && result.format != "jpeg") {
        result.errorCode = "INVALID_REQUEST";
        result.errorMessage = "Unsupported image format";
        return result;
    }

    if (!request.mode.empty() && request.mode != "full") {
        result.errorCode = "INVALID_REQUEST";
        result.errorMessage = "Only full remote frame mode is supported";
        return result;
    }

    CopiedRemoteFrame copy = CopyLatestFrameSafely();
    if (!copy.connected) {
        result.errorCode = "NOT_CONNECTED";
        result.errorMessage = "Gupt remote desktop session is not connected";
        return result;
    }

    if (copy.bgraPixels.empty() || copy.width == 0 || copy.height == 0) {
        result.errorCode = "NO_FRAME";
        result.errorMessage = "No remote desktop frame has been received yet";
        return result;
    }

    const uint64_t expectedBytes = static_cast<uint64_t>(copy.width) * static_cast<uint64_t>(copy.height) * 4ULL;
    if (copy.bgraPixels.size() < expectedBytes) {
        result.errorCode = "INVALID_IMAGE";
        result.errorMessage = "Remote frame buffer is incomplete or corrupt";
        return result;
    }

    std::string encodeErr;
    if (!EncodeBgra32(
            copy.bgraPixels,
            copy.width,
            copy.height,
            result.format,
            request.quality,
            result.imageBytes,
            encodeErr)) {
        result.errorCode = "ENCODE_FAILED";
        result.errorMessage = encodeErr.empty() ? "WIC screenshot encoding failed" : encodeErr;
        return result;
    }

    result.ok = true;
    result.width = copy.width;
    result.height = copy.height;
    result.timestampMs = CurrentEpochMs();
    return result;
}

} // namespace capture
} // namespace core
} // namespace gupt
