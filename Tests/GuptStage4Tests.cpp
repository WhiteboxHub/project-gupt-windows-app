#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cassert>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <objbase.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include "../Core/Capture/ScreenshotService.h"
#include "../Core/IPC/NamedPipeBridge.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "windowscodecs.lib")

using namespace gupt::core::capture;
using namespace gupt::core::ipc;

namespace {

HANDLE ConnectTestClient(const std::wstring& pipeName) {
    DWORD lastErr = 0;
    for (int i = 0; i < 40; ++i) {
        HANDLE h = CreateFileW(
            pipeName.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            NULL,
            OPEN_EXISTING,
            0,
            NULL);
        if (h != INVALID_HANDLE_VALUE) {
            return h;
        }
        lastErr = GetLastError();
        if (lastErr == ERROR_PIPE_BUSY) {
            WaitNamedPipeW(pipeName.c_str(), 1000);
        } else {
            Sleep(25);
        }
    }
    std::cerr << "ConnectTestClient failed, lastErr=" << lastErr << "\n";
    return INVALID_HANDLE_VALUE;
}

bool WriteRaw(HANDLE pipe, const std::vector<uint8_t>& bytes) {
    DWORD total = 0;
    while (total < bytes.size()) {
        DWORD written = 0;
        if (!WriteFile(pipe, bytes.data() + total, static_cast<DWORD>(bytes.size() - total), &written, NULL)) {
            return false;
        }
        total += written;
    }
    return true;
}

bool ReadRawExact(HANDLE pipe, void* dst, DWORD size) {
    uint8_t* p = static_cast<uint8_t*>(dst);
    DWORD total = 0;
    while (total < size) {
        DWORD read = 0;
        if (!ReadFile(pipe, p + total, size - total, &read, NULL) || read == 0) {
            return false;
        }
        total += read;
    }
    return true;
}

bool SendBridgeMsg(HANDLE pipe, BridgeMessageType type, const std::string& jsonBody) {
    std::vector<uint8_t> payload(jsonBody.begin(), jsonBody.end());
    return WriteRaw(pipe, EncodeBridgeFrame(type, payload));
}

bool RecvBridgeMsg(HANDLE pipe, BridgeFrameHeader& hdr, std::vector<uint8_t>& payload) {
    if (!ReadRawExact(pipe, &hdr, sizeof(hdr))) {
        return false;
    }
    std::string err;
    if (!ValidateBridgeHeader(hdr, err)) {
        return false;
    }
    payload.resize(hdr.payloadSize);
    if (hdr.payloadSize > 0 && !ReadRawExact(pipe, payload.data(), hdr.payloadSize)) {
        return false;
    }
    return true;
}

std::wstring MakeUniquePipeName(const std::wstring& suffix) {
    return L"\\\\.\\pipe\\GuptStage4Test_" + std::to_wstring(GetCurrentProcessId()) + L"_" + suffix;
}

std::wstring MakeTempTokenPath(const std::wstring& suffix) {
    wchar_t tempDir[MAX_PATH] = {0};
    GetTempPathW(MAX_PATH, tempDir);
    return std::wstring(tempDir) + L"gupt_stage4_test_" + std::to_wstring(GetCurrentProcessId()) + L"_" + suffix + L".token";
}

std::string ReadTokenFileUtf8(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(f != INVALID_HANDLE_VALUE);
    char buf[256] = {0};
    DWORD rd = 0;
    BOOL ok = ReadFile(f, buf, sizeof(buf) - 1, &rd, NULL);
    CloseHandle(f);
    assert(ok && rd == 64);
    return std::string(buf, rd);
}

void TestHandshakeHealthAndTokenFile() {
    BridgeConfig cfg;
    cfg.pipeName = MakeUniquePipeName(L"handshake");
    cfg.tokenFilePath = MakeTempTokenPath(L"handshake");
    cfg.ioTimeoutMs = 2000;

    NamedPipeBridge bridge(cfg);
    bridge.SetStatusCallback([]() {
        BridgeStatusSnapshot s;
        s.sessionConnected = true;
        s.hasFrame = true;
        s.frameWidth = 1920;
        s.frameHeight = 1080;
        s.transport = "lan";
        return s;
    });

    assert(bridge.Start());
    const std::string token = ReadTokenFileUtf8(cfg.tokenFilePath);
    assert(token == bridge.Token());

    HANDLE client = ConnectTestClient(cfg.pipeName);
    assert(client != INVALID_HANDLE_VALUE);

    assert(SendBridgeMsg(client, BridgeMessageType::Hello, "{\"token\":\"" + token + "\",\"protocol_version\":1}"));
    BridgeFrameHeader hdr{};
    std::vector<uint8_t> payload;
    assert(RecvBridgeMsg(client, hdr, payload));
    assert(hdr.messageType == static_cast<uint16_t>(BridgeMessageType::Hello));
    std::string helloJson(payload.begin(), payload.end());
    assert(helloJson.find("\"ok\":true") != std::string::npos);
    assert(helloJson.find("\"session_connected\":true") != std::string::npos);

    assert(SendBridgeMsg(client, BridgeMessageType::HealthCheck, "{}"));
    assert(RecvBridgeMsg(client, hdr, payload));
    assert(hdr.messageType == static_cast<uint16_t>(BridgeMessageType::HealthCheck));
    std::string healthJson(payload.begin(), payload.end());
    assert(healthJson.find("\"frame_width\":1920") != std::string::npos);
    assert(healthJson.find("\"transport\":\"lan\"") != std::string::npos);

    assert(SendBridgeMsg(client, BridgeMessageType::Shutdown, "{}"));
    assert(RecvBridgeMsg(client, hdr, payload));
    assert(hdr.messageType == static_cast<uint16_t>(BridgeMessageType::Shutdown));

    CloseHandle(client);
    bridge.Stop();
    assert(GetFileAttributesW(cfg.tokenFilePath.c_str()) == INVALID_FILE_ATTRIBUTES);
    std::cout << "[PASS] TestHandshakeHealthAndTokenFile\n";
}

void TestRejectsUnauthorizedAndUnauthenticatedRequests() {
    BridgeConfig cfg;
    cfg.pipeName = MakeUniquePipeName(L"unauth");
    cfg.tokenFilePath = MakeTempTokenPath(L"unauth");
    cfg.ioTimeoutMs = 1500;

    NamedPipeBridge bridge(cfg);
    assert(bridge.Start());

    // 1. HealthCheck before Hello must be rejected
    HANDLE c1 = ConnectTestClient(cfg.pipeName);
    assert(c1 != INVALID_HANDLE_VALUE);
    assert(SendBridgeMsg(c1, BridgeMessageType::HealthCheck, "{}"));
    BridgeFrameHeader hdr{};
    std::vector<uint8_t> payload;
    assert(RecvBridgeMsg(c1, hdr, payload));
    assert(hdr.messageType == static_cast<uint16_t>(BridgeMessageType::Error));
    std::string err1(payload.begin(), payload.end());
    assert(err1.find("UNAUTHORIZED") != std::string::npos);
    CloseHandle(c1);

    // 2. Wrong token in Hello must be rejected
    HANDLE c2 = ConnectTestClient(cfg.pipeName);
    assert(c2 != INVALID_HANDLE_VALUE);
    assert(SendBridgeMsg(c2, BridgeMessageType::Hello, "{\"token\":\"wrong_token_value\"}"));
    assert(RecvBridgeMsg(c2, hdr, payload));
    assert(hdr.messageType == static_cast<uint16_t>(BridgeMessageType::Error));
    std::string err2(payload.begin(), payload.end());
    assert(err2.find("UNAUTHORIZED") != std::string::npos);
    CloseHandle(c2);

    bridge.Stop();
    std::cout << "[PASS] TestRejectsUnauthorizedAndUnauthenticatedRequests\n";
}

void TestMalformedHeaderAndDisconnectionRecovery() {
    BridgeConfig cfg;
    cfg.pipeName = MakeUniquePipeName(L"malformed");
    cfg.tokenFilePath = MakeTempTokenPath(L"malformed");
    cfg.ioTimeoutMs = 1500;

    NamedPipeBridge bridge(cfg);
    assert(bridge.Start());

    // Client 1 sends bad magic header, receives Error, then disconnects abruptly
    HANDLE c1 = ConnectTestClient(cfg.pipeName);
    assert(c1 != INVALID_HANDLE_VALUE);
    BridgeFrameHeader badHdr{0xDEADBEEF, 1, 2, 0};
    std::vector<uint8_t> raw(sizeof(badHdr));
    std::memcpy(raw.data(), &badHdr, sizeof(badHdr));
    assert(WriteRaw(c1, raw));

    BridgeFrameHeader hdr{};
    std::vector<uint8_t> payload;
    assert(RecvBridgeMsg(c1, hdr, payload));
    assert(hdr.messageType == static_cast<uint16_t>(BridgeMessageType::Error));
    std::string errJson(payload.begin(), payload.end());
    assert(errJson.find("INVALID_REQUEST") != std::string::npos);
    CloseHandle(c1);

    // Client 2 must still be able to connect sequentially and authenticate cleanly
    HANDLE c2 = ConnectTestClient(cfg.pipeName);
    assert(c2 != INVALID_HANDLE_VALUE);
    assert(SendBridgeMsg(c2, BridgeMessageType::Hello, "{\"token\":\"" + bridge.Token() + "\"}"));
    assert(RecvBridgeMsg(c2, hdr, payload));
    assert(hdr.messageType == static_cast<uint16_t>(BridgeMessageType::Hello));
    CloseHandle(c2);

    bridge.Stop();
    std::cout << "[PASS] TestMalformedHeaderAndDisconnectionRecovery\n";
}

void TestIdleClientTimeoutAndSequentialMockScreenshot() {
    BridgeConfig cfg;
    cfg.pipeName = MakeUniquePipeName(L"timeout_shot");
    cfg.tokenFilePath = MakeTempTokenPath(L"timeout_shot");
    cfg.ioTimeoutMs = 400;

    NamedPipeBridge bridge(cfg);
    bridge.SetScreenshotCallback([](const BridgeScreenshotRequest& req) {
        BridgeScreenshotResult res;
        res.ok = true;
        res.format = req.format;
        res.width = 1280;
        res.height = 720;
        res.timestampMs = 123456789ULL;
        res.imageBytes = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A}; // PNG magic sample
        return res;
    });
    assert(bridge.Start());

    // 1. Connect and remain silent past ioTimeoutMs -> server closes idle client cleanly
    HANDLE idleClient = ConnectTestClient(cfg.pipeName);
    assert(idleClient != INVALID_HANDLE_VALUE);
    Sleep(700);
    CloseHandle(idleClient);

    // 2. Subsequent client connects and issues multiple sequential screenshot requests
    HANDLE client = ConnectTestClient(cfg.pipeName);
    assert(client != INVALID_HANDLE_VALUE);
    assert(SendBridgeMsg(client, BridgeMessageType::Hello, "{\"token\":\"" + bridge.Token() + "\"}"));
    BridgeFrameHeader hdr{};
    std::vector<uint8_t> payload;
    assert(RecvBridgeMsg(client, hdr, payload));
    assert(hdr.messageType == static_cast<uint16_t>(BridgeMessageType::Hello));

    for (int i = 0; i < 2; ++i) {
        const std::string reqId = "shot-" + std::to_string(i);
        assert(SendBridgeMsg(
            client,
            BridgeMessageType::ScreenshotRequest,
            "{\"request_id\":\"" + reqId + "\",\"format\":\"png\",\"mode\":\"full\"}"));
        assert(RecvBridgeMsg(client, hdr, payload));
        assert(hdr.messageType == static_cast<uint16_t>(BridgeMessageType::ScreenshotResponse));
        assert(payload.size() > sizeof(uint32_t));
        uint32_t metaLen = 0;
        std::memcpy(&metaLen, payload.data(), sizeof(uint32_t));
        assert(sizeof(uint32_t) + metaLen + 8 == payload.size());
        std::string meta(payload.begin() + sizeof(uint32_t), payload.begin() + sizeof(uint32_t) + metaLen);
        assert(meta.find(reqId) != std::string::npos);
        assert(meta.find("\"width\":1280") != std::string::npos);
    }

    CloseHandle(client);
    bridge.Stop();
    std::cout << "[PASS] TestIdleClientTimeoutAndSequentialMockScreenshot\n";
}

void TestOversizedPayloadSessionErrorAndFastStop() {
    BridgeConfig cfg;
    cfg.pipeName = MakeUniquePipeName(L"oversized");
    cfg.tokenFilePath = MakeTempTokenPath(L"oversized");
    cfg.ioTimeoutMs = 1500;

    NamedPipeBridge bridge(cfg);
    bridge.SetScreenshotCallback([](const BridgeScreenshotRequest&) {
        BridgeScreenshotResult res;
        res.ok = false;
        res.errorCode = "NOT_CONNECTED";
        res.errorMessage = "No active Gupt remote session";
        return res;
    });
    assert(bridge.Start());

    // 1. Authenticated client requests screenshot while session is unavailable -> structured ERROR
    HANDLE c1 = ConnectTestClient(cfg.pipeName);
    assert(c1 != INVALID_HANDLE_VALUE);
    assert(SendBridgeMsg(c1, BridgeMessageType::Hello, "{\"token\":\"" + bridge.Token() + "\"}"));
    BridgeFrameHeader hdr{};
    std::vector<uint8_t> payload;
    assert(RecvBridgeMsg(c1, hdr, payload));
    assert(hdr.messageType == static_cast<uint16_t>(BridgeMessageType::Hello));

    assert(SendBridgeMsg(c1, BridgeMessageType::ScreenshotRequest, "{\"request_id\":\"s-unavail\",\"format\":\"png\",\"mode\":\"full\"}"));
    assert(RecvBridgeMsg(c1, hdr, payload));
    assert(hdr.messageType == static_cast<uint16_t>(BridgeMessageType::Error));
    std::string err1(payload.begin(), payload.end());
    assert(err1.find("NOT_CONNECTED") != std::string::npos);

    // 2. Oversized payload header (> 16 MB) is rejected cleanly without OOM
    BridgeFrameHeader hugeHdr{kBridgeMagic, kBridgeProtocolVersion, static_cast<uint16_t>(BridgeMessageType::HealthCheck), kMaxBridgePayloadBytes + 1};
    std::vector<uint8_t> raw(sizeof(hugeHdr));
    std::memcpy(raw.data(), &hugeHdr, sizeof(hugeHdr));
    assert(WriteRaw(c1, raw));
    assert(RecvBridgeMsg(c1, hdr, payload));
    assert(hdr.messageType == static_cast<uint16_t>(BridgeMessageType::Error));
    std::string err2(payload.begin(), payload.end());
    assert(err2.find("INVALID_REQUEST") != std::string::npos);
    CloseHandle(c1);

    // 3. Stop() cancels WaitForMultipleObjects quickly without blocking
    auto t0 = std::chrono::steady_clock::now();
    bridge.Stop();
    auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    assert(elapsedMs < 1000);
    std::cout << "[PASS] TestOversizedPayloadSessionErrorAndFastStop (stop=" << elapsedMs << "ms)\n";
}

std::vector<uint8_t> MakeSyntheticBgraFrame(uint32_t w, uint32_t h) {
    std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4, 0);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            size_t idx = (static_cast<size_t>(y) * w + x) * 4;
            bgra[idx + 0] = static_cast<uint8_t>(x & 0xFF);        // B
            bgra[idx + 1] = static_cast<uint8_t>(y & 0xFF);        // G
            bgra[idx + 2] = static_cast<uint8_t>((x + y) & 0xFF);  // R
            bgra[idx + 3] = 0xFF;
        }
    }
    return bgra;
}

void VerifyWicDecodesDimensions(const std::vector<uint8_t>& encoded, uint32_t expectedW, uint32_t expectedH) {
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    Microsoft::WRL::ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(encoded.data(), static_cast<UINT>(encoded.size())));
    assert(stream != nullptr);

    Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
    assert(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))));
    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    assert(SUCCEEDED(factory->CreateDecoderFromStream(stream.Get(), NULL, WICDecodeMetadataCacheOnDemand, &decoder)));
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    assert(SUCCEEDED(decoder->GetFrame(0, &frame)));
    UINT w = 0, h = 0;
    assert(SUCCEEDED(frame->GetSize(&w, &h)));
    assert(w == expectedW && h == expectedH);
}

void TestScreenshotServiceEncodesPngAndJpeg() {
    std::mutex mtx;
    uint32_t w = 320, h = 240;
    bool connected = true;
    bool usingRelay = false;
    std::vector<uint8_t> frame = MakeSyntheticBgraFrame(w, h);

    ScreenshotService svc(RemoteFrameView{&mtx, &frame, &w, &h, &connected, &usingRelay});

    BridgeScreenshotRequest pngReq;
    pngReq.requestId = "enc-png";
    pngReq.format = "png";
    BridgeScreenshotResult pngRes = svc.CaptureRemoteFrame(pngReq);
    assert(pngRes.ok);
    assert(pngRes.width == 320 && pngRes.height == 240);
    assert(pngRes.imageBytes.size() > 8);
    assert(pngRes.imageBytes[0] == 0x89 && pngRes.imageBytes[1] == 0x50 &&
           pngRes.imageBytes[2] == 0x4E && pngRes.imageBytes[3] == 0x47);
    VerifyWicDecodesDimensions(pngRes.imageBytes, 320, 240);

    BridgeScreenshotRequest jpgReq;
    jpgReq.requestId = "enc-jpg";
    jpgReq.format = "jpeg";
    jpgReq.quality = 88;
    BridgeScreenshotResult jpgRes = svc.CaptureRemoteFrame(jpgReq);
    assert(jpgRes.ok);
    assert(jpgRes.width == 320 && jpgRes.height == 240);
    assert(jpgRes.imageBytes.size() > 4);
    assert(jpgRes.imageBytes[0] == 0xFF && jpgRes.imageBytes[1] == 0xD8);
    VerifyWicDecodesDimensions(jpgRes.imageBytes, 320, 240);

    std::cout << "[PASS] TestScreenshotServiceEncodesPngAndJpeg (png=" << pngRes.imageBytes.size()
              << "B, jpg=" << jpgRes.imageBytes.size() << "B)\n";
}

void TestScreenshotServiceErrorHandling() {
    std::mutex mtx;
    uint32_t w = 320, h = 240;
    bool connected = false;
    bool usingRelay = true;
    std::vector<uint8_t> frame = MakeSyntheticBgraFrame(w, h);

    ScreenshotService svc(RemoteFrameView{&mtx, &frame, &w, &h, &connected, &usingRelay});

    BridgeScreenshotRequest req;
    req.format = "png";

    // 1. Disconnected session
    auto r1 = svc.CaptureRemoteFrame(req);
    assert(!r1.ok && r1.errorCode == "NOT_CONNECTED");

    // 2. Connected but empty frame
    connected = true;
    frame.clear();
    auto r2 = svc.CaptureRemoteFrame(req);
    assert(!r2.ok && r2.errorCode == "NO_FRAME");

    // 3. Corrupt/undersized frame buffer
    frame.assign(100, 0xAA);
    auto r3 = svc.CaptureRemoteFrame(req);
    assert(!r3.ok && r3.errorCode == "INVALID_IMAGE");

    // 4. Unsupported format & mode
    frame = MakeSyntheticBgraFrame(w, h);
    req.format = "bmp";
    auto r4 = svc.CaptureRemoteFrame(req);
    assert(!r4.ok && r4.errorCode == "INVALID_REQUEST");

    req.format = "png";
    req.mode = "region";
    auto r5 = svc.CaptureRemoteFrame(req);
    assert(!r5.ok && r5.errorCode == "INVALID_REQUEST");

    std::cout << "[PASS] TestScreenshotServiceErrorHandling\n";
}

void TestBridgeWithScreenshotServiceEndToEnd() {
    std::mutex mtx;
    uint32_t w = 640, h = 360;
    bool connected = true;
    bool usingRelay = true;
    std::vector<uint8_t> frame = MakeSyntheticBgraFrame(w, h);

    ScreenshotService svc(RemoteFrameView{&mtx, &frame, &w, &h, &connected, &usingRelay});

    BridgeConfig cfg;
    cfg.pipeName = MakeUniquePipeName(L"e2e_shot");
    cfg.tokenFilePath = MakeTempTokenPath(L"e2e_shot");
    cfg.ioTimeoutMs = 3000;

    NamedPipeBridge bridge(cfg);
    bridge.SetStatusCallback([&svc]() { return svc.GetStatusSnapshot(); });
    bridge.SetScreenshotCallback([&svc](const BridgeScreenshotRequest& req) {
        return svc.CaptureRemoteFrame(req);
    });
    assert(bridge.Start());

    HANDLE client = ConnectTestClient(cfg.pipeName);
    assert(client != INVALID_HANDLE_VALUE);
    assert(SendBridgeMsg(client, BridgeMessageType::Hello, "{\"token\":\"" + bridge.Token() + "\"}"));

    BridgeFrameHeader hdr{};
    std::vector<uint8_t> payload;
    assert(RecvBridgeMsg(client, hdr, payload));
    assert(hdr.messageType == static_cast<uint16_t>(BridgeMessageType::Hello));

    // Verify HealthCheck reports relay + 640x360 frame
    assert(SendBridgeMsg(client, BridgeMessageType::HealthCheck, "{}"));
    assert(RecvBridgeMsg(client, hdr, payload));
    std::string healthJson(payload.begin(), payload.end());
    assert(healthJson.find("\"has_frame\":true") != std::string::npos);
    assert(healthJson.find("\"transport\":\"relay\"") != std::string::npos);

    // Request real PNG screenshot over Named Pipe and verify decoded dimensions
    assert(SendBridgeMsg(client, BridgeMessageType::ScreenshotRequest, "{\"request_id\":\"live-1\",\"format\":\"png\",\"mode\":\"full\"}"));
    assert(RecvBridgeMsg(client, hdr, payload));
    assert(hdr.messageType == static_cast<uint16_t>(BridgeMessageType::ScreenshotResponse));
    uint32_t metaLen = 0;
    std::memcpy(&metaLen, payload.data(), sizeof(uint32_t));
    std::vector<uint8_t> pngBytes(payload.begin() + sizeof(uint32_t) + metaLen, payload.end());
    VerifyWicDecodesDimensions(pngBytes, 640, 360);

    CloseHandle(client);
    bridge.Stop();
    std::cout << "[PASS] TestBridgeWithScreenshotServiceEndToEnd\n";
}

} // namespace

int main() {
    std::cout << "Running Gupt Stage 4 NamedPipeBridge + ScreenshotService tests...\n";
    TestHandshakeHealthAndTokenFile();
    TestRejectsUnauthorizedAndUnauthenticatedRequests();
    TestMalformedHeaderAndDisconnectionRecovery();
    TestIdleClientTimeoutAndSequentialMockScreenshot();
    TestOversizedPayloadSessionErrorAndFastStop();
    TestScreenshotServiceEncodesPngAndJpeg();
    TestScreenshotServiceErrorHandling();
    TestBridgeWithScreenshotServiceEndToEnd();
    std::cout << "All 8 Gupt Stage 4 tests PASSED.\n";
    return 0;
}
