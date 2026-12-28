/*
 * Gupt Remote Desktop - Professional Master Build
 * ===============================================
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commctrl.h>
#include <string>
#include <mutex>
#include <thread>
#include <atomic>
#include <vector>
#include <deque>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <winhttp.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <condition_variable>
#include <algorithm>
#include <shellapi.h>
#include <shlobj.h>
#include "Shared/Protocol.h"
#include "Core/Network/TcpNetwork.h"
#include "Core/Network/WinHttpRelay.h"
#include "Core/Network/SignalingHttpClient.h"
#include "Core/Capture/RemoteFrameDecoder.h"
#include "Core/Input/InputInjector.h"
#include "Core/Capture/ScreenCapturer.h"
#include "Core/Recording/ScreenRecorder.h"
#include "Core/Recording/AudioCapture.h"

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "comctl32.lib")

using namespace gupt;

// ── Global State & Configurations ───────────────────────────────────────────
static std::string g_SignalingHost = "gupt-signal-server-560359652969.us-central1.run.app";
static int g_SignalingPort = 443;
static std::string g_CurrentSessionId = "";
static std::string g_HostIp = "";
static bool g_LaunchAsHost = false;
static int g_Launched = 0;
static std::atomic<bool> g_ForceFullScan{true}, g_SessionActive{false};
static std::mutex g_HostConsent;
static int g_HostLink = 0; // 0 = none, 1 = LAN, 2 = relay
static std::atomic<uint64_t> g_HostSessionGeneration{0}; // writes under g_HostConsent
static std::atomic<bool> g_HostRecordingAllowed{false}; // writes under g_HostConsent
static std::atomic<uint32_t> g_HostRecordingId{0};
static uint32_t g_HostLastRecordingId = 0; // monotonic per approved session, under g_HostConsent
static std::atomic<uint64_t> g_HostRecordingGeneration{0};
static std::atomic<uint8_t> g_HostRecordingMode{0};
static std::atomic<uint64_t> g_HostRecordingLease{0};
static std::atomic<bool> g_RelaySessionEnded{false}; // explicit user action required after a lost relay session
static std::atomic<bool> g_IsConnected{false}, g_UsingRelay{false}, g_ClipboardSyncEnabled{true};
static bool g_SidebarOpen = false, g_IsFullscreen = false;

static std::mutex g_FrameMutex, g_hostClipMtx, g_EvMtx, g_SendMtx, g_EncMtx;
static std::vector<uint8_t> g_PendingFrame, g_RawQueue;
static uint32_t g_RawW=0, g_RawH=0;
static uint32_t g_DirtyX=0, g_DirtyY=0, g_DirtyW=0, g_DirtyH=0;
static bool g_HasDirtyBounds=false;
static std::vector<std::vector<uint8_t>> g_SendQueue;
static std::deque<std::pair<uint64_t, std::vector<uint8_t>>> g_HostAudioQueue;
static std::vector<std::vector<uint8_t>> g_EvQueue;
static std::condition_variable g_EvCv, g_SendCv, g_EncCv;

// UI Components
static HFONT g_FontTitle, g_FontBody, g_FontBtn;
static HWND g_hRadioHost, g_hRadioClient, g_hEditIp;
static HHOOK g_hKbdHook = NULL;

static void PowerKeepAwakeLoop() {
    while(true) {
        if(g_SessionActive || g_IsConnected) {
            SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
        } else {
            SetThreadExecutionState(ES_CONTINUOUS);
        }
        Sleep(30000);
    }
}

using gupt::core::network::WsRelay;
using gupt::core::network::IsHex;
using gupt::core::network::JsonString;
static gupt::core::network::TcpClient g_Client;
static WsRelay g_Relay;

static void PushOutbound(std::vector<uint8_t> f, bool isUrgent) {
    if (!g_SessionActive) return;
    {
        std::lock_guard<std::mutex> lk(g_SendMtx);
        if(isUrgent) g_SendQueue.push_back(std::move(f));
        else {
            if (!g_PendingFrame.empty()) g_ForceFullScan = true;
            g_PendingFrame = std::move(f);
        }
    }
    g_SendCv.notify_one();
}

static void HostEncoderLoop(gupt::core::capture::ScreenCapturer* capturer) {
    int frameCounter = 0;
    uint32_t sequence = 0;
    while(true) {
        std::vector<uint8_t> raw; uint32_t w, h;
        uint32_t minX = 0, minY = 0, tw = 0, th = 0;
        bool hasDirty = false;
        {
            std::unique_lock<std::mutex> lk(g_EncMtx);
            g_EncCv.wait(lk, []{ return !g_RawQueue.empty(); });
            raw = std::move(g_RawQueue); g_RawQueue.clear();
            w = g_RawW; h = g_RawH;
            minX = g_DirtyX; minY = g_DirtyY; tw = g_DirtyW; th = g_DirtyH; hasDirty = g_HasDirtyBounds;
        }
        if(!raw.empty()) {
            frameCounter++;
            if(g_ForceFullScan.exchange(false) || !hasDirty || frameCounter > 240) {
                minX = 0; minY = 0; tw = w; th = h; frameCounter = 0;
            }

            if(tw > 0 && th > 0) {
                uint32_t maxX = minX + tw;
                uint32_t maxY = minY + th;
                minX = (minX / 16) * 16; minY = (minY / 16) * 16;
                maxX = ((maxX + 15) / 16) * 16; maxY = ((maxY + 15) / 16) * 16;
                if(maxX > w) maxX = w;
                if(maxY > h) maxY = h;
                tw = maxX - minX; th = maxY - minY;
                if(tw >= 16 && th >= 16) {
                    std::vector<uint8_t> jpg;
                    uint64_t regionPixels = static_cast<uint64_t>(tw) * static_cast<uint64_t>(th);
                    uint64_t screenPixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
                    bool videoLike = regionPixels > (screenPixels / 3);
                    int quality = videoLike ? 72 : 88;
                    bool force444 = !videoLike;
                    if(capturer->CaptureRegionJpeg(raw, w, h, minX, minY, tw, th, jpg, quality, force444)){
                        PushOutbound(gupt::shared::SerializeFrame({++sequence, w, h, tw, th, minX, minY, 32, (tw < w || th < h), GetTickCount64()}, jpg), false);
                    }
                }
            }
        }
    }
}

static void HostDeliveryLoop(gupt::core::network::TcpServer* srv) {
    while(true) {
        std::vector<std::vector<uint8_t>> cmds;
        std::vector<uint8_t> frame;
        std::deque<std::pair<uint64_t, std::vector<uint8_t>>> audio;
        {
            std::unique_lock<std::mutex> lk(g_SendMtx);
            g_SendCv.wait(lk, []{ return !g_SendQueue.empty() || !g_PendingFrame.empty() || !g_HostAudioQueue.empty(); });
        }
        uint64_t sessionGeneration = 0;
        int link = 0;
        {
            // Keep lock ordering consistent with consent/revocation. Never hold
            // the consent lock across an entire batch of video and audio sends.
            std::lock_guard<std::mutex> consent(g_HostConsent);
            std::lock_guard<std::mutex> queue(g_SendMtx);
            sessionGeneration = g_HostSessionGeneration.load(); link = g_HostLink;
            cmds = std::move(g_SendQueue); g_SendQueue.clear();
            frame = std::move(g_PendingFrame); g_PendingFrame.clear();
            audio.swap(g_HostAudioQueue);
        }
        auto send = [&](const std::vector<uint8_t>& bytes, uint64_t audioGeneration = 0) {
            auto permitted = [&] {
                if (!g_SessionActive || g_HostSessionGeneration.load() != sessionGeneration) return false;
                if (audioGeneration && (!g_HostRecordingAllowed || !g_HostRecordingId ||
                    g_HostRecordingGeneration != audioGeneration || GetTickCount64() - g_HostRecordingLease.load() >= 6000)) return false;
                // An approval queued earlier must not start a revoked session.
                if (bytes.size() == shared::kMessageHeaderBytes + 5 &&
                    bytes[0] == static_cast<uint8_t>(shared::MessageType::RecordingPermission) && bytes.back() == 1 &&
                    (!g_HostRecordingAllowed || g_HostRecordingId != shared::ReadU32LE(bytes.data() + shared::kMessageHeaderBytes))) return false;
                return true;
            };
            if (link == 2) {
                // Check consent after the writer lock, without holding the Host
                // input/consent lock during network I/O.
                g_Relay.SendChecked(bytes.data(), static_cast<uint32_t>(bytes.size()), permitted);
            } else if (link == 1) {
                // Preserve the LAN connection binding; Host audio never uses LAN.
                std::lock_guard<std::mutex> consent(g_HostConsent);
                if (permitted() && g_HostLink == 1 && srv->IsClientConnected()) srv->SendRaw(bytes);
            }
        };
        for (auto& c : cmds) send(c);
        if (!frame.empty()) send(frame);
        for (const auto& item : audio) send(item.second, item.first);
    }
}

static std::vector<uint8_t> g_LatestFrame, g_DrawingFrame;
static uint64_t g_DrawingFrameSeq = UINT64_MAX; // UI thread only
static uint32_t g_FrameW = 0, g_FrameH = 0, g_DrawW = 0, g_DrawH = 0;
static int g_DestX = 0, g_DestY = 0, g_DestW = 0, g_DestH = 0, g_WinW = 0, g_WinH = 0, g_SidebarX = 0;
static HDC g_BackDC = NULL; static HBITMAP g_BackBmp = NULL;
static RECT g_SavedRect={0,0,800,600}, g_TabRect, g_CloseBtnRect, g_FullscreenBtnRect;
static std::string g_lastFromClient, g_clientLastFromHost, g_clientLastSent;

static std::atomic<bool> g_RecEnabled{false}, g_RecActive{false}, g_RecQuit{false};
static std::atomic<uint64_t> g_FrameSeq{0}, g_RecStartTick{0};
static std::mutex g_RecMtx;                       // guards g_RecError
static std::string g_RecError;
static std::thread g_RecThread;
static RECT g_RecToggleRect = {0,0,0,0};
static std::atomic<int> g_RecAudioMode{0};        // automatic: 3 = both on TLS relay, 0 = screen-only on LAN
static std::atomic<bool> g_RecHasAudio{false};
static std::string g_RecAudioNote;                // guarded by g_RecMtx
static std::atomic<uint32_t> g_ClientRecordingId{0};
static std::atomic<int> g_ClientRecordingPermission{0}; // 0 pending, 1 approved, -1 denied/revoked
static std::mutex g_ClientRecordingControlMutex;
static std::atomic<uint64_t> g_RecordingWorkerProgress{0};
static std::mutex g_RecordingAudioMutex;
static std::deque<int16_t> g_RecordingAudio;
static std::atomic<uint64_t> g_RecordingAudioPackets{0}, g_RecordingAudioDropped{0};

static std::atomic<bool> g_FrameDirty{true};
static bool g_ViewerFocused = false, g_RemoteLeftDown = false, g_RemoteRightDown = false;
static std::vector<uint16_t> g_PressedRemoteKeys;
static const UINT WM_APP_SET_TITLE = WM_APP + 104;
static std::mutex g_TitleMtx;
static std::string g_PendingTitle;
static void PostWindowTitle(HWND hWnd, const std::string& title) {
    if (!IsWindow(hWnd)) return;
    { std::lock_guard<std::mutex> lock(g_TitleMtx); g_PendingTitle = title; }
    PostMessageA(hWnd, WM_APP_SET_TITLE, 0, 0);
}
static int GetViewerWidth() { return g_WinW; }
static int GetRemoteContentWidth() {
    return g_SidebarX < g_WinW ? (std::max)(0, g_SidebarX - 30) : g_WinW;
}
static RECT GetPaintedRemoteRect() { return RECT{g_DestX,g_DestY,g_DestX+g_DestW,g_DestY+g_DestH}; }
static bool IsSidebarPoint(POINT pt) { return g_SidebarX < g_WinW && pt.x >= g_SidebarX && pt.x < g_WinW; }
static bool IsViewerPointTarget(HWND hwnd, POINT pt, RECT* out) {
    if (!g_IsConnected || IsSidebarPoint(pt) || PtInRect(&g_TabRect,&pt)) return false;
    RECT dest=GetPaintedRemoteRect();
    if (dest.right<=dest.left || dest.bottom<=dest.top || !PtInRect(&dest,&pt)) return false;
    POINT screen=pt; ClientToScreen(hwnd,&screen);
    if (WindowFromPoint(screen)!=hwnd) return false;
    if (out) *out=dest;
    return true;
}

static bool IsQueuedPointerMove(const std::vector<uint8_t>& message) {
    if (message.size() != shared::kMessageHeaderBytes + sizeof(shared::MouseEvent) ||
        message[0] != static_cast<uint8_t>(shared::MessageType::MouseEvent)) return false;
    shared::MouseEvent event{};
    memcpy(&event, message.data() + shared::kMessageHeaderBytes, sizeof(event));
    return event.buttonId == 255 && event.wheelDelta == 0;
}
static void PushEv(std::vector<uint8_t> m) {
    {
        std::lock_guard<std::mutex> lk(g_EvMtx);
        if (!g_IsConnected) return;
        if (!m.empty() && m[0] == static_cast<uint8_t>(shared::MessageType::FrameAck)) {
            for (auto& old : g_EvQueue)
                if (!old.empty() && old[0] == m[0]) { old = std::move(m); return; }
        }
        // Keep only the latest consecutive pointer movement. Do not reorder
        // across a click, key, wheel, or recording-control event.
        const bool movement = IsQueuedPointerMove(m);
        if (movement && !g_EvQueue.empty() && IsQueuedPointerMove(g_EvQueue.back())) {
            g_EvQueue.back() = std::move(m); return;
        }
        if (g_EvQueue.size() >= 64 && !movement) {
            auto stale = std::find_if(g_EvQueue.begin(), g_EvQueue.end(), IsQueuedPointerMove);
            if (stale != g_EvQueue.end()) g_EvQueue.erase(stale);
        }
        const bool recordingControl = !m.empty() && m[0] == static_cast<uint8_t>(shared::MessageType::RecordingRequest);
        // Reserve a few FIFO slots for scarce recording-control messages, so a
        // busy input queue is less likely to lose a cancellation or renewal.
        if (recordingControl && !g_EvQueue.empty() && g_EvQueue.back() == m) return;
        if (g_EvQueue.size() < (recordingControl ? 80u : 64u)) g_EvQueue.push_back(std::move(m));
    }
    g_EvCv.notify_one();
}

static void EvSenderLoop() {
    while(true) {
        std::vector<uint8_t> m;
        {
            std::unique_lock<std::mutex> lk(g_EvMtx);
            g_EvCv.wait(lk, []{ return !g_EvQueue.empty(); });
            m = std::move(g_EvQueue.front()); g_EvQueue.erase(g_EvQueue.begin());
        }
        if(g_IsConnected) {
            if(g_UsingRelay) g_Relay.Send(m.data(), (uint32_t)m.size()); else g_Client.SendRaw(m);
        }
    }
}


static void ReleaseRemoteInputs(HWND hwnd) {
    if (g_RemoteLeftDown) PushEv(shared::SerializeMessage(shared::MessageType::MouseEvent,shared::MouseEvent{0.5f,0.5f,0,false,0}));
    if (g_RemoteRightDown) PushEv(shared::SerializeMessage(shared::MessageType::MouseEvent,shared::MouseEvent{0.5f,0.5f,1,false,0}));
    g_RemoteLeftDown=false; g_RemoteRightDown=false;
    for (uint16_t key : g_PressedRemoteKeys) PushEv(shared::SerializeMessage(shared::MessageType::KeyboardEvent, shared::KeyboardEvent{key,false}));
    g_PressedRemoteKeys.clear(); g_ViewerFocused=false;
    if(GetCapture()==hwnd) ReleaseCapture();
}
#define CLR_BG       RGB(24, 24, 34)
#define CLR_HEADER   RGB(110, 80, 240)
#define CLR_CARD     RGB(34, 34, 50)
#define CLR_BORDER   RGB(45, 45, 70)
#define CLR_ACCENT   RGB(120, 100, 255)
#define CLR_TEXT     RGB(240, 240, 255)
#define CLR_SUBTEXT  RGB(160, 160, 190)

void DrawRoundedRect(HDC hdc, RECT r, int rad, COLORREF bg, COLORREF brd, int penW) {
    HBRUSH b = CreateSolidBrush(bg), ob = (HBRUSH)SelectObject(hdc, b);
    HPEN p = CreatePen(PS_SOLID, penW, brd), op = (HPEN)SelectObject(hdc, p);
    RoundRect(hdc, r.left, r.top, r.right, r.bottom, rad, rad);
    SelectObject(hdc, ob); DeleteObject(b);
    SelectObject(hdc, op); DeleteObject(p);
}

std::string GetClipboardText() {
    std::string res; if (!OpenClipboard(NULL)) return "";
    HANDLE h = GetClipboardData(CF_UNICODETEXT); if (h) {
        wchar_t* w = (wchar_t*)GlobalLock(h); if (w) {
            int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, 0, 0, 0, 0);
            if (n > 1) { res.resize(n); WideCharToMultiByte(CP_UTF8, 0, w, -1, &res[0], n, 0, 0); res.pop_back(); }
            GlobalUnlock(h); } }
    CloseClipboard(); return res;
}

static std::vector<uint8_t> MakeConnectRequest() {
    gupt::shared::ConnectRequest req = {};
    strncpy(req.sessionId, g_HostIp.empty() ? "GUPT_SESSION" : g_HostIp.c_str(), sizeof(req.sessionId) - 1);
    strncpy(req.authenticationToken, "GUPT_LOCAL_TOKEN", sizeof(req.authenticationToken) - 1);
    return gupt::shared::SerializeMessage(gupt::shared::MessageType::ConnectRequest, req);
}

static std::atomic<HWND> g_hRecBanner{NULL};
static std::atomic<uint64_t> g_RecNoticeTick{0};

static void RevokeHostRecordingLocked(bool notify) {
    const uint32_t id = g_HostRecordingId.exchange(0);
    ++g_HostRecordingGeneration;
    g_HostRecordingMode = 0;
    { std::lock_guard<std::mutex> q(g_SendMtx); g_HostAudioQueue.clear(); }
    if (id && notify)
        PushOutbound(shared::SerializeRecordingControl(shared::MessageType::RecordingPermission, id, 0), true);
    if (auto hw = g_hRecBanner.load()) PostMessage(hw, WM_APP + 1, 0, 0);
}
static void HostRecordingAudioLoop() {
    core::recording::AudioCapture audio;
    uint64_t current = 0;
    std::vector<int16_t> samples(3840);
    while (true) {
        const uint64_t generation = g_HostRecordingGeneration.load();
        uint32_t id = g_HostRecordingId.load();
        uint8_t mode = g_HostRecordingMode.load();
        if (!g_SessionActive || !id || !mode || GetTickCount64() - g_HostRecordingLease.load() >= 6000) {
            if (current) { audio.Stop(); current = 0; }
            Sleep(40); continue;
        }
        if (current != generation) {
            audio.Stop();
            // Requested sources keep retrying when temporarily unavailable.
            // Keep the approved video session alive even if neither audio device
            // has opened yet; Pull supplies silence until a source recovers.
            const bool ready = audio.Start((mode & 1) != 0, (mode & 2) != 0);
            const std::string notes = audio.Notes();
            if (!ready || !notes.empty()) {
                const std::string msg = "GUPT automatic Host audio: " + notes + "\n";
                OutputDebugStringA(msg.c_str());
            }
            if (!g_HostRecordingId || g_HostRecordingGeneration != generation) { audio.Stop(); current = 0; continue; }
            audio.Flush(); current = generation;
        }
        const uint64_t packetStart = GetTickCount64();
        audio.Pull(samples.data(), 1920);
        auto packet = shared::SerializeAudio(48000, 2, 16, samples.data(), samples.size());
        {
            std::lock_guard<std::mutex> q(g_SendMtx);
            if (g_HostRecordingId && g_HostRecordingGeneration == current) {
                if (g_HostAudioQueue.size() >= 5) g_HostAudioQueue.pop_front();
                g_HostAudioQueue.emplace_back(current, std::move(packet));
            }
        }
        g_SendCv.notify_one();
        const uint64_t elapsed = GetTickCount64() - packetStart;
        if (elapsed < 40) Sleep(static_cast<DWORD>(40 - elapsed));
    }
}
static LRESULT CALLBACK RecBannerProc(HWND hw, UINT m, WPARAM w, LPARAM l) {
    switch(m) {
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(hw, &ps); RECT r; GetClientRect(hw, &r);
        // A persistent high-contrast recording dot; the hover tooltip explains the stop action.
        HBRUSH border = CreateSolidBrush(RGB(245,245,245)); FillRect(dc, &r, border); DeleteObject(border);
        HBRUSH red = CreateSolidBrush(RGB(220, 25, 42));
        HGDIOBJ oldBrush = SelectObject(dc, red);
        HGDIOBJ oldPen = SelectObject(dc, GetStockObject(NULL_PEN));
        Ellipse(dc, 2, 2, r.right - 2, r.bottom - 2);
        SelectObject(dc, oldPen); SelectObject(dc, oldBrush); DeleteObject(red);
        EndPaint(hw, &ps); return 0;
    }
    case WM_LBUTTONUP: {
        std::lock_guard<std::mutex> lock(g_HostConsent);
        if (g_HostRecordingId) { g_HostRecordingAllowed = false; RevokeHostRecordingLocked(true); } return 0;
    }
    case WM_TIMER:
        if (g_HostRecordingId && GetTickCount64() - g_HostRecordingLease.load() >= 6000) {
            std::lock_guard<std::mutex> lock(g_HostConsent);
            if (g_HostRecordingId && GetTickCount64() - g_HostRecordingLease.load() >= 6000) {
                // A missing heartbeat ends this recording only. The Host's explicit
                // session-level approval still applies to a fresh manual request.
                RevokeHostRecordingLocked(true);
            }
        }
        if(IsWindowVisible(hw) && !g_HostRecordingId && GetTickCount64() - g_RecNoticeTick > 6000) ShowWindow(hw, SW_HIDE);
        return 0;
    case WM_APP + 1:
        if(w) { SetWindowPos(hw, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW); InvalidateRect(hw, NULL, TRUE); }
        else ShowWindow(hw, SW_HIDE);
        return 0;
    }
    return DefWindowProcW(hw, m, w, l);
}

static void RecBannerThread() {
    WNDCLASSEXW wc = {sizeof(WNDCLASSEXW)}; wc.lpfnWndProc = RecBannerProc; wc.hInstance = GetModuleHandle(NULL);
    wc.lpszClassName = L"GuptRecBanner"; wc.hCursor = LoadCursor(NULL, IDC_ARROW); RegisterClassExW(&wc);
    const int bw = 30, bh = 30; // persistent, clickable, visible recording indicator
    HWND hw = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
        L"GuptRecBanner", L"GUPT recording - click to stop", WS_POPUP, 12, 12, bw, bh, NULL, NULL, wc.hInstance, NULL);
    if(!hw) return;
    SetLayeredWindowAttributes(hw, 0, 255, LWA_ALPHA);
    HRGN circle = CreateEllipticRgn(0, 0, bw, bh);
    if (circle && !SetWindowRgn(hw, circle, TRUE)) DeleteObject(circle);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_WIN95_CLASSES}; InitCommonControlsEx(&icc);
    HWND tip = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, TOOLTIPS_CLASSW, NULL,
        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT,
        CW_USEDEFAULT, CW_USEDEFAULT, hw, NULL, wc.hInstance, NULL);
    if (tip) {
        static wchar_t tipText[] = L"GUPT recording is active - click red dot to stop recording";
        TOOLINFOW ti{}; ti.cbSize = sizeof(ti); ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        ti.hwnd = hw; ti.uId = reinterpret_cast<UINT_PTR>(hw); ti.lpszText = tipText;
        SendMessageW(tip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
    }
    SetTimer(hw, 1, 1000, NULL);
    g_hRecBanner = hw;
    MSG msg; while(GetMessage(&msg, NULL, 0, 0)) { TranslateMessage(&msg); DispatchMessage(&msg); }
}

static void ShowRecordingNotice(bool on) {
    g_RecNoticeTick = GetTickCount64();
    if(auto hw = g_hRecBanner.load()) PostMessage(hw, WM_APP + 1, on ? 1 : 0, 0);
}

static void RunHostMode() {
    core::input::InputInjector injector;
    core::capture::ScreenCapturer capturer;
    if (!capturer.Initialize()) {
        MessageBoxA(NULL, "GUPT could not initialize desktop capture. Remote hosting cannot start.", "GUPT Host Error", MB_OK | MB_ICONERROR);
        return;
    }
    injector.Initialize();
    std::thread(PowerKeepAwakeLoop).detach();

    std::thread(RecBannerThread).detach();
    std::thread(HostRecordingAudioLoop).detach();

    core::network::SignalingHttpClient signalingClient(g_SignalingHost, static_cast<unsigned short>(g_SignalingPort));
    std::string json = signalingClient.Get("/register");
    g_CurrentSessionId = JsonString(json, "sessionId");
    std::string hostSecret = JsonString(json, "hostSecret");
    const bool registered = IsHex(g_CurrentSessionId, 8) && IsHex(hostSecret, 64);
    if (!registered) g_CurrentSessionId = "Unavailable (LAN only)";
    auto clearConsent = [](int link) {
        std::lock_guard<std::mutex> lock(g_HostConsent);
        if (g_HostLink == link) {
            g_HostLink = 0; g_SessionActive = false;
            ++g_HostSessionGeneration; g_HostRecordingAllowed = false;
            RevokeHostRecordingLocked(false);
            std::lock_guard<std::mutex> queue(g_SendMtx);
            g_SendQueue.clear(); g_PendingFrame.clear();
        }
    };
    auto handle = [&](int link, shared::MessageType t, const std::vector<uint8_t>& p, auto send) {
        if(t == shared::MessageType::Disconnect) { clearConsent(link); return; }
        std::lock_guard<std::mutex> lock(g_HostConsent);
        if(t == shared::MessageType::ConnectRequest) {
            if (p.size() != sizeof(shared::ConnectRequest)) return;
            // Ask once before remote input or streaming is enabled. No modal
            // permission dialog is allowed during an already approved session.
            int decision = IDCANCEL;
            const bool audioPermitted = link == 2 && g_SignalingPort == 443;
            if (g_HostLink == 0) {
                const char* prompt = audioPermitted ?
                    "A remote client is requesting access via Internet.\n\n"
                    "YES: Allow remote access AND recording of your screen, microphone and system audio for this session. Files are saved on the client PC. A visible red recording dot lets you stop recording.\n\n"
                    "NO: Allow remote access ONLY (no recording permission).\n\n"
                    "CANCEL: Reject the connection." :
                    "A remote client is requesting access.\n\n"
                    "YES: Allow remote access AND screen-only recording for this session. Files are saved on the client PC. A visible red recording dot lets you stop recording.\n\n"
                    "NO: Allow remote access ONLY.\n\n"
                    "CANCEL: Reject the connection. Host audio requires a secure Internet relay.";
                decision = MessageBoxA(NULL, prompt, "GUPT - Connection and recording access",
                    MB_YESNOCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_SETFOREGROUND | MB_TOPMOST);
            }
            const bool accepted = decision == IDYES || decision == IDNO;
            shared::ConnectResponse res = {accepted, "OK"};
            if (send(shared::SerializeMessage(shared::MessageType::ConnectResponse, res)) && accepted) {
                std::lock_guard<std::mutex> queue(g_SendMtx);
                g_SendQueue.clear(); g_PendingFrame.clear(); g_HostAudioQueue.clear();
                ++g_HostSessionGeneration;
                g_HostLastRecordingId = 0;
                g_HostRecordingAllowed = decision == IDYES && g_hRecBanner.load() != NULL;
                g_ForceFullScan = true; g_HostLink = link; g_SessionActive = true;
            }
            return;
        }
        if (g_HostLink != link) return;
        if (t == shared::MessageType::MouseEvent && p.size() == sizeof(shared::MouseEvent) && p[9] <= 1) {
            shared::MouseEvent event{}; memcpy(&event, p.data(), sizeof(event));
            if (std::isfinite(event.normalizedX) && std::isfinite(event.normalizedY) &&
                event.normalizedX >= 0 && event.normalizedX <= 1 && event.normalizedY >= 0 && event.normalizedY <= 1 && (event.buttonId <= 2 || event.buttonId == 255))
                injector.IngestMouseEvent(event);
        } else if (t == shared::MessageType::KeyboardEvent && p.size() == sizeof(shared::KeyboardEvent) && p[2] <= 1) {
            shared::KeyboardEvent event{}; memcpy(&event, p.data(), sizeof(event)); injector.IngestKeyboardEvent(event);
        } else if (t == shared::MessageType::RecordingRequest) {
            uint32_t id = 0; uint8_t mode = 0;
            if (!shared::ParseRecordingControl(t, p, id, mode)) return;
            if (mode == shared::kRecordingCancel) {
                if (g_HostRecordingId == id) RevokeHostRecordingLocked(false);
                return;
            }
            // Same recording ID + same mode renews the existing lease, never creates a new recording.
            if (id && g_HostRecordingAllowed && id == g_HostRecordingId && mode == g_HostRecordingMode &&
                GetTickCount64() - g_HostRecordingLease.load() < 6000) {
                g_HostRecordingLease = GetTickCount64();
                return;
            }
            // Retired IDs cannot restart even if a delayed renewal arrives after a timeout or stop.
            const bool fresh = id > g_HostLastRecordingId;
            if (fresh) g_HostLastRecordingId = id;
            // Native LAN transport currently has no application encryption. Do not transmit private Host audio there.
            const bool allowed = fresh && g_HostRecordingAllowed && g_hRecBanner.load() &&
                !g_HostRecordingId && (mode == 0 || (link == 2 && g_SignalingPort == 443));
            if (allowed) {
                ++g_HostRecordingGeneration;
                g_HostRecordingMode = mode; g_HostRecordingLease = GetTickCount64();
                g_HostRecordingId = id;
                ShowRecordingNotice(true);
            }
            // Deliver asynchronously; never block the input receiver on a slow writer.
            PushOutbound(shared::SerializeRecordingControl(shared::MessageType::RecordingPermission, id, allowed ? 1 : 0), true);
        } else if (t == shared::MessageType::RecordingState) {
            bool isRecording = false;
            if (shared::ParseRecordingState(p, isRecording)) {
                if (isRecording && g_HostRecordingId) { g_HostRecordingLease = GetTickCount64(); ShowRecordingNotice(true); }
                else if (!isRecording && g_HostRecordingId) RevokeHostRecordingLocked(false);
                else if (!isRecording) ShowRecordingNotice(false);
                else if (g_HostRecordingAllowed) ShowRecordingNotice(true); // approved legacy screen-only notice
            }
        } else if (t == shared::MessageType::RefreshRequest) {
            g_ForceFullScan = true;
        } else if(g_ClipboardSyncEnabled && t == shared::MessageType::ClipboardText && p.size() <= 1024*1024) {
            std::string value(p.begin(), p.end());
            { std::lock_guard<std::mutex> clip(g_hostClipMtx); g_lastFromClient = value; }
            int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.c_str(), -1, nullptr, 0);
            if (n > 0) {
                HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, n*sizeof(wchar_t));
                if (mem) {
                    auto out = static_cast<wchar_t*>(GlobalLock(mem));
                    if (out) { MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.c_str(), -1, out, n); GlobalUnlock(mem);
                        if (OpenClipboard(NULL)) { EmptyClipboard(); if (SetClipboardData(CF_UNICODETEXT, mem)) mem = NULL; CloseClipboard(); }
                    }
                    if (mem) GlobalFree(mem);
                }
            }
        }
    };
    WNDCLASSEXA hwc={sizeof(WNDCLASSEXA)}; hwc.lpfnWndProc=[](HWND hw,UINT m,WPARAM w,LPARAM l)->LRESULT{
        if(m==WM_CLIPBOARDUPDATE){ std::string c=GetClipboardText(); if(!c.empty() && c!=g_lastFromClient){ {std::lock_guard<std::mutex> lk(g_hostClipMtx); if(c==g_lastFromClient)return 0;} auto s=shared::SerializeClipboardText(c); PushOutbound(std::move(s),true); } }
        return DefWindowProcA(hw,m,w,l);
    }; hwc.lpszClassName="GuptH"; hwc.hInstance=GetModuleHandle(NULL); RegisterClassExA(&hwc);
    HWND hHidden=CreateWindowExA(0,"GuptH",0,0,0,0,0,0,HWND_MESSAGE,0,0,0);
    AddClipboardFormatListener(hHidden);

    if (registered) std::thread([hostSecret, &handle, &clearConsent]() {
        while (true) {
            if (!g_Relay.connected) {
                clearConsent(2);
                if (!g_Relay.Open(g_SignalingHost, g_SignalingPort, "host", g_CurrentSessionId, hostSecret, g_SignalingPort==443)) {
                    Sleep(1500); continue;
                }
            }
            auto data = g_Relay.Recv();
            if (data.empty()) continue;
            for (auto& msg : shared::DeserializeMessages(data))
                handle(2, msg.first, msg.second, [](const std::vector<uint8_t>& bytes) {
                    return g_Relay.Send(bytes.data(), static_cast<uint32_t>(bytes.size()));
                });
        }
    }).detach();

    MessageBoxA(NULL, ("Gupt Host is active!\n\nSession ID: " + g_CurrentSessionId).c_str(), "Gupt", MB_OK|MB_ICONINFORMATION);
    core::network::TcpServer server(8080);
    server.SetMessageCallback([&](shared::MessageType t, const std::vector<uint8_t>& p) {
        handle(1, t, p, [&](const std::vector<uint8_t>& bytes) { return server.SendRaw(bytes); });
    });

    std::thread(HostEncoderLoop, &capturer).detach();
    std::thread(HostDeliveryLoop, &server).detach();
    std::thread([](){ while(true){ if(g_SessionActive) PushOutbound(shared::SerializeRawMessage(shared::MessageType::Heartbeat, nullptr, 0),true); Sleep(2000); } }).detach();

    server.Start();

    while(true) {
        if(g_SessionActive) {
            uint64_t loopStart = GetTickCount64();
            std::vector<uint8_t> raw; uint32_t w, h;
            if(capturer.CaptureNextFrame(raw, w, h)) {
                uint32_t dx=0, dy=0, dw=0, dh=0;
                bool hasDirty = capturer.GetLastDirtyBounds(dx, dy, dw, dh);
                { std::lock_guard<std::mutex> lk(g_EncMtx); if (!g_RawQueue.empty()) g_ForceFullScan = true; g_RawQueue = std::move(raw); g_RawW = w; g_RawH = h; g_DirtyX = dx; g_DirtyY = dy; g_DirtyW = dw; g_DirtyH = dh; g_HasDirtyBounds = hasDirty; }
                g_EncCv.notify_one();
            }
            uint64_t el = GetTickCount64() - loopStart;
            if(16 > el) Sleep((DWORD)(16 - el));
        } else { Sleep(100); }
        MSG msg; while(PeekMessage(&msg,hHidden,0,0,PM_REMOVE)){ TranslateMessage(&msg); DispatchMessage(&msg); }
    }
}

static core::capture::RemoteFrameDecoder g_RemoteFrameDecoder;

void ProcessFrame(const std::vector<uint8_t>& packet, HWND) {
    if (g_RemoteFrameDecoder.Process(
        packet,
        g_FrameMutex,
        g_LatestFrame,
        g_FrameW,
        g_FrameH,
        g_FrameDirty
    )) g_FrameSeq.fetch_add(1, std::memory_order_relaxed);
}

static std::wstring RecordingsDir() {
    // Saved to <Downloads>\Gupt (falls back to <Videos>\Gupt, then the temp folder).
    static const KNOWNFOLDERID kFolderDownloads = {0x374DE290, 0x123F, 0x4565, {0x91, 0x64, 0x39, 0xC4, 0x92, 0x5E, 0x46, 0x7B}};
    wchar_t base[MAX_PATH] = {0};
    PWSTR known = NULL;
    if(SUCCEEDED(SHGetKnownFolderPath(kFolderDownloads, KF_FLAG_CREATE, NULL, &known)) && known && wcslen(known) < MAX_PATH) wcscpy(base, known);
    if(known) CoTaskMemFree(known);
    if(!base[0] && FAILED(SHGetFolderPathW(NULL, CSIDL_MYVIDEO | CSIDL_FLAG_CREATE, NULL, SHGFP_TYPE_CURRENT, base))) {
        GetTempPathW(MAX_PATH, base);
        size_t n = wcslen(base); if(n > 0 && base[n-1] == L'\\') base[n-1] = 0;
    }
    std::wstring dir = std::wstring(base) + L"\\Gupt";
    CreateDirectoryW(dir.c_str(), NULL);
    return dir;
}

static void ReceiveRecordingPacket(shared::MessageType t, const std::vector<uint8_t>& p) {
    if (!g_IsConnected || !g_RecEnabled) return;
    if (t == shared::MessageType::RecordingPermission) {
        uint32_t id = 0; uint8_t allowed = 0;
        std::lock_guard<std::mutex> control(g_ClientRecordingControlMutex);
        if (!shared::ParseRecordingControl(t, p, id, allowed) || id != g_ClientRecordingId || !g_RecEnabled) return;
        g_ClientRecordingPermission = allowed ? 1 : -1;
        if (!allowed) { std::lock_guard<std::mutex> lock(g_RecordingAudioMutex); g_RecordingAudio.clear(); }
    } else if (t == shared::MessageType::AudioData && g_ClientRecordingPermission == 1 && g_RecAudioMode != 0) {
        std::vector<int16_t> samples;
        if (!shared::ParseRecordingAudio(p, samples)) return;
        std::lock_guard<std::mutex> lock(g_RecordingAudioMutex);
        if (g_ClientRecordingPermission != 1 || !g_RecEnabled) return;
        constexpr size_t maxSamples = 48000 * 2 / 5; // 200 ms bound
        while (g_RecordingAudio.size() + samples.size() > maxSamples && !g_RecordingAudio.empty()) {
            const size_t drop = (std::min)(samples.size(), g_RecordingAudio.size());
            g_RecordingAudio.erase(g_RecordingAudio.begin(), g_RecordingAudio.begin() + drop);
            ++g_RecordingAudioDropped;
        }
        g_RecordingAudio.insert(g_RecordingAudio.end(), samples.begin(), samples.end());
        ++g_RecordingAudioPackets;
    }
}
static void ResetClientRecordingPermissionLocked() {
    g_ClientRecordingId = 0; g_ClientRecordingPermission = 0; g_RecAudioMode = 0;
    std::lock_guard<std::mutex> lock(g_RecordingAudioMutex); g_RecordingAudio.clear();
}
static void ResetClientRecordingPermission() {
    std::lock_guard<std::mutex> control(g_ClientRecordingControlMutex);
    ResetClientRecordingPermissionLocked();
}
static void CancelClientRecording() {
    std::lock_guard<std::mutex> control(g_ClientRecordingControlMutex);
    const uint32_t id = g_ClientRecordingId.load();
    if (id) PushEv(shared::SerializeRecordingControl(shared::MessageType::RecordingRequest, id, shared::kRecordingCancel));
    ResetClientRecordingPermissionLocked();
}
static void RecordingLeaseLoop() {
    while (!g_RecQuit) {
        {
            std::lock_guard<std::mutex> control(g_ClientRecordingControlMutex);
            const uint32_t id = g_ClientRecordingId.load();
            // Give short encoder stalls room to recover, but stop renewing when the
            // recorder has made no progress for a sustained interval.
            if (id && g_RecEnabled && g_ClientRecordingPermission == 1 &&
                GetTickCount64() - g_RecordingWorkerProgress.load() < 15000) {
                PushEv(shared::SerializeRecordingControl(shared::MessageType::RecordingRequest, id,
                    static_cast<uint8_t>(g_RecAudioMode.load())));
            }
        }
        Sleep(1000);
    }
}

static void RecordingLoop() {
    // Recording should yield CPU time to the viewer and input/network threads.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    gupt::core::recording::ScreenRecorder rec;
    uint32_t nextRecordingId = 0;
    uint64_t requestTick = 0;
    const uint32_t kFps = 15;
    std::vector<uint8_t> snap; uint32_t sw = 0, sh = 0;
    std::vector<int16_t> abuf;
    uint64_t snapSeq = (uint64_t)-1;       // frame sequence number that `snap` holds
    auto grabFrame = [&]() {               // copy the latest frame only if it changed (keeps the lock free for the viewer)
        if(snapSeq == g_FrameSeq.load() && !snap.empty()) return;
        std::lock_guard<std::mutex> lk(g_FrameMutex); sw = g_FrameW; sh = g_FrameH; snap = g_LatestFrame; snapSeq = g_FrameSeq.load();
    };

    auto setNote = [](const std::string& n) { std::lock_guard<std::mutex> lk(g_RecMtx); g_RecAudioNote = n; };
    auto setError = [](const std::string& n) { std::lock_guard<std::mutex> lk(g_RecMtx); g_RecError = n; };

    // Audio is driven by the wall clock (anchored to the recorder's start), so it stays in step with the video.
    auto pumpAudio = [&]() -> bool {
        if(!g_RecHasAudio) return true;
        uint64_t target = (GetTickCount64() - rec.StartTick()) * 48;      // 48 kHz frames that should exist by now
        uint64_t written = rec.AudioFrames();
        if(target <= written + 480) return true;                         // write in chunks of >= 10 ms
        uint32_t n = (uint32_t)std::min<uint64_t>(target - written, 48000);
        abuf.resize((size_t)n * 2);
        std::fill(abuf.begin(), abuf.end(), 0);
        { std::lock_guard<std::mutex> lock(g_RecordingAudioMutex);
          const size_t count = (std::min)(abuf.size(), g_RecordingAudio.size());
          std::copy_n(g_RecordingAudio.begin(), count, abuf.begin());
          g_RecordingAudio.erase(g_RecordingAudio.begin(), g_RecordingAudio.begin() + count); }
        if(!rec.WriteAudio(abuf.data(), n)) {
            setError("Audio recording failed: " + rec.LastError());
            return false;
        }
        return true;
    };
    auto finish = [&]() {
        // Stop host capture first; Media Foundation finalization can block.
        CancelClientRecording();
        if (g_RecHasAudio) {
            char stats[160]; snprintf(stats, sizeof(stats), "Host audio packets: %llu, client buffer drops: %llu", (unsigned long long)g_RecordingAudioPackets.load(), (unsigned long long)g_RecordingAudioDropped.load());
            OutputDebugStringA(stats); OutputDebugStringA("\n");
            setNote("");
        }
        const bool finalized = rec.Stop();
        if(!finalized && !rec.LastError().empty()) {
            setError("Could not finalize recording: " + rec.LastError());
        }
        g_RecActive = false; g_RecHasAudio = false;
    };

    while(!g_RecQuit) {
        const uint64_t loopStart = GetTickCount64();
        g_RecordingWorkerProgress = loopStart;
        bool want = g_RecEnabled && g_IsConnected;
        if (!want && !rec.IsActive() && g_ClientRecordingId) {
            CancelClientRecording();
        }
        if (want && g_ClientRecordingPermission < 0) {
            setError("Recording permission ended. Check Host approval."); g_RecEnabled = false; want = false;
        }
        if(rec.IsActive()) {
            if(!want) {
                finish();
            } else if(!pumpAudio()) {
                g_RecEnabled = false;
                finish();
            } else {
                grabFrame();
                if(snap.size() < (size_t)sw * sh * 4 || (sw & ~1u) != rec.Width() || (sh & ~1u) != rec.Height()) {
                    finish();                       // host resolution changed: close this file, next frame starts a new one
                } else if(!rec.WriteFrame(snap.data(), sw, sh)) {
                    setError("Video recording failed: " + rec.LastError());
                    g_RecEnabled = false; finish();
                }
            }
        } else if(want && g_FrameSeq > 0) {
            if (!g_ClientRecordingId) {
                std::lock_guard<std::mutex> control(g_ClientRecordingControlMutex);
                if (!g_RecEnabled || !g_IsConnected) continue;
                if (++nextRecordingId == 0) ++nextRecordingId;
                g_ClientRecordingPermission = 0; g_ClientRecordingId = nextRecordingId; requestTick = GetTickCount64();
                g_RecordingAudioPackets = 0; g_RecordingAudioDropped = 0;
                // No manual audio selector: auto-request both permitted Host sources.
                // Plain LAN/IP is screen-only because Host audio requires TLS.
                g_RecAudioMode = (g_UsingRelay && g_SignalingPort == 443) ? 3 : 0;
                setNote("Starting recording using session permission.");
                PushEv(shared::SerializeRecordingControl(shared::MessageType::RecordingRequest, nextRecordingId, static_cast<uint8_t>(g_RecAudioMode.load())));
                continue;
            }
            if (g_ClientRecordingPermission != 1) {
                if (GetTickCount64() - requestTick > 60000) { setError("Host recording response timed out."); g_RecEnabled = false; }
                Sleep(1000 / kFps); continue;
            }
            int mode = g_RecAudioMode;
            bool haveAudio = mode != 0; std::string note = haveAudio ? "Automatic Host audio; unavailable sources are retried." : "Screen only: Host audio needs secure relay.";

            snapSeq = (uint64_t)-1; grabFrame();
            if(!snap.empty() && snap.size() >= (size_t)sw * sh * 4) {
                SYSTEMTIME st; GetLocalTime(&st);
                wchar_t name[64]; _snwprintf(name, 64, L"\\%04d-%02d-%02d %02d-%02d-%02d-%03d.mp4", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds); name[63] = 0;
                std::wstring path = RecordingsDir() + name;
                bool started = rec.Start(path, sw, sh, kFps, haveAudio);
                if(!started && haveAudio) {                              // e.g. no AAC encoder: fall back to video only
                    note += " Audio encoder unavailable; recording stopped.";
                }
                setNote(note);
                if(started) {
                    g_RecHasAudio = haveAudio;
                    { std::lock_guard<std::mutex> lock(g_RecordingAudioMutex); g_RecordingAudio.clear(); }
                    g_RecStartTick = GetTickCount64(); g_RecActive = true;
                    if (!g_RecEnabled || !g_IsConnected || g_ClientRecordingPermission != 1) {
                        if (g_ClientRecordingPermission < 0) setError("Recording permission ended. Check Host approval.");
                        g_RecEnabled = false; finish();
                    } else if(!rec.WriteFrame(snap.data(), sw, sh)) {
                        setError("Initial video frame failed: " + rec.LastError());
                        g_RecEnabled = false;
                        finish();
                    }
                } else {
                    setError("Could not start: " + rec.LastError());
                    g_RecEnabled = false; CancelClientRecording();
                }
            }
        }
        const uint64_t elapsed = GetTickCount64() - loopStart;
        if (elapsed < 1000 / kFps) Sleep(static_cast<DWORD>(1000 / kFps - elapsed));
    }
    if(rec.IsActive()) finish();
    else if (g_ClientRecordingId) CancelClientRecording();
    CoUninitialize();
}

static void DrawRecordingPanel() {
    HDC dc = g_BackDC; int x0 = g_SidebarX + 20, x1 = GetViewerWidth() - 20;
    bool on = g_RecEnabled, active = g_RecActive;

    // Row: label + switch
    g_RecToggleRect = {x0, 290, x1, 340};
    DrawRoundedRect(dc, g_RecToggleRect, 8, CLR_BG, CLR_BORDER, 1);
    RECT lr = {x0 + 14, 290, x1 - 70, 340};
    DrawTextW(dc, L"Recording", -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    RECT pill = {x1 - 58, 303, x1 - 14, 327};
    DrawRoundedRect(dc, pill, 24, on ? RGB(50,180,50) : RGB(235,235,240), CLR_BORDER, 1);
    int kx = on ? pill.right - 22 : pill.left + 2;
    HBRUSH kb = CreateSolidBrush(on ? RGB(255,255,255) : RGB(190,190,196)); HBRUSH okb = (HBRUSH)SelectObject(dc, kb);
    HPEN np = (HPEN)GetStockObject(NULL_PEN); HPEN onp = (HPEN)SelectObject(dc, np);
    Ellipse(dc, kx, pill.top + 2, kx + 20, pill.bottom - 2);
    SelectObject(dc, onp); SelectObject(dc, okb); DeleteObject(kb);

    // Automatic source selection; no manual audio-mode control.
    int mode = g_RecAudioMode;

    // Status + notes use the smaller body font
    HFONT f = (HFONT)GetStockObject(DEFAULT_GUI_FONT); HFONT of = (HFONT)SelectObject(dc, f);
    std::wstring status; COLORREF sc = CLR_SUBTEXT; std::string err, note;
    { std::lock_guard<std::mutex> lk(g_RecMtx); err = g_RecError; note = g_RecAudioNote; }
    if(!on && (active || g_ClientRecordingId)) status = L"Saving recording...";
    else if(active) {
        uint64_t sec = (GetTickCount64() - g_RecStartTick) / 1000; wchar_t b[64];
        _snwprintf(b, 64, L"\u25CF REC  %02u:%02u%s", (unsigned)(sec / 60), (unsigned)(sec % 60), (mode != 0 && !g_RecHasAudio) ? L"  (no audio)" : L""); b[63] = 0;
        status = b; sc = RGB(255, 90, 90);
    } else if(!err.empty()) { status = std::wstring(err.begin(), err.end()); sc = RGB(255, 150, 90); }
    else if(on) status = g_IsConnected ? L"Armed: starts when screen is live" : L"Armed: starts when connected";
    else status = L"Recording is OFF";
    SetTextColor(dc, sc);
    RECT sr = {x0, 346, x1, 380}; DrawTextW(dc, status.c_str(), -1, &sr, DT_LEFT | DT_TOP | DT_WORDBREAK);

    // Keep status simple; packet counters remain developer-debug output.
    SetTextColor(dc, CLR_SUBTEXT);
    RECT ar = {x0, 382, x1, 414};
    const wchar_t* automaticAudio = (g_IsConnected && (!g_UsingRelay || g_SignalingPort != 443))
        ? L"Audio: screen only (LAN)" : L"Host audio: Automatic";
    DrawTextW(dc, automaticAudio, -1, &ar, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if(!note.empty() && on) {
        std::wstring wn(note.begin(), note.end());
        RECT nr = {x0, 418, x1, 475}; DrawTextW(dc, wn.c_str(), -1, &nr, DT_LEFT | DT_TOP | DT_WORDBREAK);
    }
    SelectObject(dc, of); SetTextColor(dc, CLR_TEXT);
}

static void HandleRecordingClick(HWND hWnd, POINT pt) {
    if(PtInRect(&g_RecToggleRect, pt)) {
        bool turningOn = !g_RecEnabled;
        // A second start must wait for the previous writer/cancellation to finish.
        if (turningOn && (g_RecActive || g_ClientRecordingId)) return;
        if(turningOn) { std::lock_guard<std::mutex> lk(g_RecMtx); g_RecError.clear(); g_RecAudioNote.clear(); }
        g_RecEnabled = turningOn;
        // Keep the sidebar visible so recording status remains available.
        // The next click on the remote image restores remote keyboard focus.
        if (turningOn && g_IsConnected) PushEv(shared::SerializeRawMessage(shared::MessageType::RefreshRequest, nullptr, 0));
        return;
    }
}

LRESULT CALLBACK ClientWndProc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch(msg) {
    case WM_APP_SET_TITLE: { std::lock_guard<std::mutex> lock(g_TitleMtx); SetWindowTextA(hWnd,g_PendingTitle.c_str()); return 0; }
    case WM_KILLFOCUS: ReleaseRemoteInputs(hWnd); return 0;
    case WM_CAPTURECHANGED: if(reinterpret_cast<HWND>(lp)!=hWnd && (g_RemoteLeftDown||g_RemoteRightDown)) ReleaseRemoteInputs(hWnd); return 0;
    case WM_TIMER: {
        if(wp==4) { static uint64_t lastUI=0; const uint64_t now=GetTickCount64(); if(g_FrameDirty.exchange(false) || (g_SidebarOpen && now-lastUI>=250)){lastUI=now; InvalidateRect(hWnd, 0, FALSE);} }
        if(wp==1){ int target=g_SidebarOpen?(std::max)(0,g_WinW-260):g_WinW; if(g_SidebarX!=target){ g_SidebarX+=(target>g_SidebarX?60:-60); if(abs(g_SidebarX-target)<60)g_SidebarX=target; InvalidateRect(hWnd,0,FALSE); } else KillTimer(hWnd,1); }
        if(wp==2){ KillTimer(hWnd,2);
            std::thread([hWnd](){
                CoInitializeEx(0, COINIT_MULTITHREADED);
                PostWindowTitle(hWnd, "Gupt - Connecting...");
                std::string session = g_HostIp;
                const bool relaySession = IsHex(session, 8);
                uint16_t tcpPort = 8080;
                std::string actualIp;
                if(!relaySession && session.find('.') != std::string::npos){
                    size_t colon = session.find(':');
                    if(colon != std::string::npos){
                        actualIp = session.substr(0, colon);
                        int parsedPort = atoi(session.substr(colon + 1).c_str());
                        if(parsedPort > 0 && parsedPort <= 65535) tcpPort = static_cast<uint16_t>(parsedPort);
                    } else {
                        actualIp = session;
                    }
                }
                while(IsWindow(hWnd)) {
                    if(!actualIp.empty() && g_Client.Connect(actualIp, tcpPort)){
                        g_UsingRelay = false;
                        PostWindowTitle(hWnd, "Gupt - Waiting for host approval (LAN)");
                        auto req = MakeConnectRequest();
                        g_Client.SendRaw(req);
                        while(IsWindow(hWnd) && g_Client.IsConnected()){Sleep(250);}
                        g_IsConnected = false;
                        ResetClientRecordingPermission(); g_RecEnabled = false;
                        g_RelaySessionEnded = true;
                        g_FrameDirty = true;
                        PostWindowTitle(hWnd, "Gupt - LAN session ended; reconnect manually");
                        break;
                    }

                    if(relaySession && g_Relay.Open(g_SignalingHost, g_SignalingPort, "client", session, "", g_SignalingPort==443)){
                        g_UsingRelay = true;
                        auto req = MakeConnectRequest();
                        const bool requestSent = g_Relay.Send(req.data(), (uint32_t)req.size());
                        if (!requestSent) {
                            g_Relay.Close();
                            g_RelaySessionEnded = true;
                            PostWindowTitle(hWnd, "Gupt - Access request interrupted; reconnect manually");
                            g_FrameDirty = true;
                            break;
                        }
                        bool verified = false, denied = false;
                        PostWindowTitle(hWnd, "Gupt - Waiting for host approval (Relay)");
                        while(g_Relay.connected && !verified && !denied && IsWindow(hWnd)) {
                            auto d = g_Relay.Recv();
                            for (auto& m : gupt::shared::DeserializeMessages(d)) {
                                if (m.first == shared::MessageType::ConnectResponse && m.second.size() == sizeof(shared::ConnectResponse)) {
                                    verified = m.second[0] == 1; denied = !verified;
                                }
                            }
                        }
                        if (denied) { g_Relay.Close(); g_RelaySessionEnded = true; g_FrameDirty = true; PostWindowTitle(hWnd, "Gupt - Connection denied"); break; }
                        if(verified){
                            g_IsConnected = true; PostWindowTitle(hWnd, "Gupt - Connected (Relay)");
                            PushEv(shared::SerializeRawMessage(shared::MessageType::RefreshRequest, nullptr, 0));
                            while(g_IsConnected && g_Relay.connected && IsWindow(hWnd)){
                                auto d = g_Relay.Recv(); if(d.empty()){ Sleep(5); continue; }
                                auto msgs = gupt::shared::DeserializeMessages(d);
                                // Apply all received delta frames in order; skipping tiles corrupts the reconstructed desktop.
                                for(int i=0; i<(int)msgs.size(); ++i){ if(msgs[i].first == shared::MessageType::FrameData) { ProcessFrame(msgs[i].second, hWnd); if (msgs[i].second.size() >= sizeof(shared::FrameDataHeader)) { shared::FrameDataHeader header{}; memcpy(&header, msgs[i].second.data(), sizeof(header)); PushEv(shared::SerializeMessage(shared::MessageType::FrameAck, shared::FrameAck{header.frameNumber})); } } else if(msgs[i].first == shared::MessageType::AudioData || msgs[i].first == shared::MessageType::RecordingPermission) { ReceiveRecordingPacket(msgs[i].first, msgs[i].second); } else if(msgs[i].first == gupt::shared::MessageType::ClipboardText){ auto& p = msgs[i].second; std::string s((char*)p.data(),p.size()); g_clientLastFromHost=s; int wn=MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,0,0); if(wn>0){ HGLOBAL m=GlobalAlloc(GMEM_MOVEABLE,wn*sizeof(wchar_t)); wchar_t* d=(wchar_t*)GlobalLock(m); MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,d,wn); GlobalUnlock(m); if(OpenClipboard(NULL)){EmptyClipboard();SetClipboardData(CF_UNICODETEXT,m);CloseClipboard();} } } }
                            }
                            const bool recordingInterrupted = g_RecEnabled || g_RecActive;
                            g_IsConnected = false; g_RecEnabled = false; ResetClientRecordingPermission();
                            if (recordingInterrupted) {
                                std::lock_guard<std::mutex> recLock(g_RecMtx);
                                g_RecError = "Connection lost. Recording stopped; reconnect manually.";
                            }
                            { std::lock_guard<std::mutex> lock(g_EvMtx); g_EvQueue.clear(); }
                            { std::lock_guard<std::mutex> lock(g_FrameMutex); g_LatestFrame.clear(); g_FrameW = g_FrameH = 0; }
                            g_RelaySessionEnded = true;
                            g_FrameDirty = true;
                            g_Relay.Close();
                            PostWindowTitle(hWnd, "Gupt - Connection lost; reconnect manually");
                            break; // Do not silently issue another Host access/recording request.
                        } else {
                            g_Relay.Close();
                            g_RelaySessionEnded = true;
                            g_FrameDirty = true;
                            PostWindowTitle(hWnd, "Gupt - Approval interrupted; reconnect manually");
                            break;
                        }
                    } else { PostWindowTitle(hWnd, "Gupt - Connection failed, retrying..."); Sleep(2000); }
                }
            }).detach();
        } break;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC hdc=BeginPaint(hWnd,&ps);
        if(!g_BackDC || !g_BackBmp){ g_BackDC=CreateCompatibleDC(hdc); g_BackBmp=CreateCompatibleBitmap(hdc,g_WinW,g_WinH); SelectObject(g_BackDC,g_BackBmp); }
        HBRUSH hb=CreateSolidBrush(CLR_BG); RECT wr={0,0,g_WinW,g_WinH}; FillRect(g_BackDC,&wr,hb); DeleteObject(hb);
        { std::unique_lock<std::mutex> lk(g_FrameMutex, std::defer_lock); if(lk.try_lock()){ if(!g_LatestFrame.empty() && (g_DrawingFrameSeq != g_FrameSeq.load() || g_DrawingFrame.empty())){ g_DrawingFrame = g_LatestFrame; g_DrawW = g_FrameW; g_DrawH = g_FrameH; g_DrawingFrameSeq=g_FrameSeq.load(); } } }
        if(g_IsConnected && !g_DrawingFrame.empty() && g_DrawW && g_DrawH && g_WinH>0){
            int content=GetRemoteContentWidth(); float ha=(float)g_DrawW/g_DrawH, ca=(float)content/g_WinH; if(ca>ha){ g_DestH=g_WinH; g_DestW=(int)(g_WinH*ha); g_DestX=(content-g_DestW)/2; g_DestY=0; } else { g_DestW=content; g_DestH=(int)(content/ha); g_DestX=0; g_DestY=(g_WinH-g_DestH)/2; }
            SetStretchBltMode(g_BackDC, HALFTONE); SetBrushOrgEx(g_BackDC, 0, 0, NULL);
            BITMAPINFO bmi = {0}; bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bmi.bmiHeader.biWidth = (int)g_DrawW;
            bmi.bmiHeader.biHeight = -(int)g_DrawH; bmi.bmiHeader.biPlanes = 1; bmi.bmiHeader.biBitCount = 32; bmi.bmiHeader.biCompression = BI_RGB;
            StretchDIBits(g_BackDC,g_DestX,g_DestY,g_DestW,g_DestH,0,0,g_DrawW,g_DrawH,g_DrawingFrame.data(),&bmi,DIB_RGB_COLORS,SRCCOPY);
        } else { g_DestW=g_DestH=0; SetTextColor(g_BackDC, CLR_SUBTEXT); SetBkMode(g_BackDC, TRANSPARENT); RECT tr={0,0,g_WinW,g_WinH}; DrawTextA(g_BackDC, g_IsConnected ? "Synchronizing..." : g_RelaySessionEnded.load() ? "Session ended. Disconnect and connect again." : "Connecting...", -1, &tr, DT_CENTER|DT_VCENTER|DT_SINGLELINE); }
        SetBkMode(g_BackDC, TRANSPARENT); SetTextColor(g_BackDC, CLR_TEXT);
        if(g_SidebarX<g_WinW){ RECT sr={g_SidebarX,0,g_WinW,g_WinH}; DrawRoundedRect(g_BackDC,sr,0,CLR_CARD,CLR_BORDER,1); g_CloseBtnRect={g_SidebarX+20,80,g_WinW-20,130}; DrawRoundedRect(g_BackDC,g_CloseBtnRect,8,CLR_ACCENT,CLR_BORDER,1); DrawTextA(g_BackDC,"Disconnect",-1,&g_CloseBtnRect,DT_CENTER|DT_VCENTER|DT_SINGLELINE); g_FullscreenBtnRect={g_SidebarX+20,150,g_WinW-20,200}; DrawRoundedRect(g_BackDC,g_FullscreenBtnRect,8,CLR_BG,CLR_BORDER,1); DrawTextA(g_BackDC,g_IsFullscreen?"Exit Fullscreen":"Fullscreen",-1,&g_FullscreenBtnRect,DT_CENTER|DT_VCENTER|DT_SINGLELINE); RECT cr={g_SidebarX+20,220,g_WinW-20,270}; DrawRoundedRect(g_BackDC,cr,8,g_ClipboardSyncEnabled?RGB(50,180,50):CLR_BG,CLR_BORDER,1); DrawTextA(g_BackDC,g_ClipboardSyncEnabled?"Sync Clipboard: ON":"Sync Clipboard: OFF",-1,&cr,DT_CENTER|DT_VCENTER|DT_SINGLELINE); DrawRecordingPanel(); }
        g_TabRect={g_SidebarX-30,g_WinH/2-40,g_SidebarX,g_WinH/2+40}; DrawRoundedRect(g_BackDC,g_TabRect,8,CLR_CARD,CLR_BORDER,1); SetTextColor(g_BackDC,CLR_SUBTEXT); DrawTextA(g_BackDC,g_SidebarOpen?">":"<",-1,&g_TabRect,DT_CENTER|DT_VCENTER|DT_SINGLELINE);
        BitBlt(hdc,0,0,g_WinW,g_WinH,g_BackDC,0,0,SRCCOPY); EndPaint(hWnd,&ps); break;
    }
    case WM_ERASEBKGND: return 1;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: { if(wp==VK_F11 && (msg==WM_KEYDOWN||msg==WM_SYSKEYDOWN)){ g_IsFullscreen=!g_IsFullscreen; if(g_IsFullscreen){ GetWindowRect(hWnd,&g_SavedRect); SetWindowLongPtrA(hWnd,GWL_STYLE,WS_POPUP|WS_VISIBLE); SetWindowPos(hWnd,HWND_TOPMOST,0,0,GetSystemMetrics(SM_CXSCREEN),GetSystemMetrics(SM_CYSCREEN),SWP_FRAMECHANGED); } else { SetWindowLongPtrA(hWnd,GWL_STYLE,WS_OVERLAPPEDWINDOW|WS_VISIBLE); SetWindowPos(hWnd,HWND_NOTOPMOST,g_SavedRect.left,g_SavedRect.top,g_SavedRect.right-g_SavedRect.left,g_SavedRect.bottom-g_SavedRect.top,SWP_FRAMECHANGED); } InvalidateRect(hWnd, NULL, TRUE); return 0; } if(g_IsConnected && g_ViewerFocused && GetForegroundWindow()==hWnd){ uint16_t key=(uint16_t)wp; bool down=msg==WM_KEYDOWN||msg==WM_SYSKEYDOWN; if(down){ if(std::find(g_PressedRemoteKeys.begin(),g_PressedRemoteKeys.end(),key)==g_PressedRemoteKeys.end())g_PressedRemoteKeys.push_back(key); } else g_PressedRemoteKeys.erase(std::remove(g_PressedRemoteKeys.begin(),g_PressedRemoteKeys.end(),key),g_PressedRemoteKeys.end()); PushEv(shared::SerializeMessage(shared::MessageType::KeyboardEvent,shared::KeyboardEvent{key,down})); } break; }
    case WM_MOUSEWHEEL: {
        POINT pt{(short)LOWORD(lp),(short)HIWORD(lp)}; ScreenToClient(hWnd,&pt); RECT d{};
        if(g_ViewerFocused && IsViewerPointTarget(hWnd,pt,&d))
            PushEv(shared::SerializeMessage(shared::MessageType::MouseEvent,shared::MouseEvent{float(pt.x-d.left)/(d.right-d.left),float(pt.y-d.top)/(d.bottom-d.top),255,false,GET_WHEEL_DELTA_WPARAM(wp)}));
        return 0;
    }
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_LBUTTONUP: case WM_RBUTTONUP: {
        POINT pt{(short)LOWORD(lp),(short)HIWORD(lp)};
        bool left=msg==WM_LBUTTONDOWN||msg==WM_LBUTTONUP, down=msg==WM_LBUTTONDOWN||msg==WM_RBUTTONDOWN;
        auto sendButton=[&](RECT d){
            if(d.right<=d.left||d.bottom<=d.top||!g_IsConnected)return;
            float nx=(std::max)(0.f,(std::min)(1.f,float(pt.x-d.left)/(d.right-d.left)));
            float ny=(std::max)(0.f,(std::min)(1.f,float(pt.y-d.top)/(d.bottom-d.top)));
            PushEv(shared::SerializeMessage(shared::MessageType::MouseEvent,shared::MouseEvent{nx,ny,uint8_t(left?0:1),down,0}));
        };
        if(!down){
            bool& active=left?g_RemoteLeftDown:g_RemoteRightDown;
            if(active){active=false;sendButton(GetPaintedRemoteRect());if(!g_RemoteLeftDown&&!g_RemoteRightDown&&GetCapture()==hWnd)ReleaseCapture();}
            return 0;
        }
        if(PtInRect(&g_TabRect,&pt)){
            ReleaseRemoteInputs(hWnd);if(left){g_SidebarOpen=!g_SidebarOpen;SetTimer(hWnd,1,10,0);}return 0;
        }
        if(IsSidebarPoint(pt)){
            ReleaseRemoteInputs(hWnd);
            if(left&&g_SidebarOpen){
                if(PtInRect(&g_CloseBtnRect,&pt)){PostQuitMessage(0);return 0;}
                if(PtInRect(&g_FullscreenBtnRect,&pt)){SendMessage(hWnd,WM_KEYDOWN,VK_F11,0);return 0;}
                RECT cr{g_SidebarX+20,220,g_WinW-20,270};
                if(PtInRect(&cr,&pt))g_ClipboardSyncEnabled=!g_ClipboardSyncEnabled.load();
                HandleRecordingClick(hWnd,pt);InvalidateRect(hWnd,0,FALSE);
            }
            return 0;
        }
        RECT d{}; if(!IsViewerPointTarget(hWnd,pt,&d)){ReleaseRemoteInputs(hWnd);return 0;}
        SetFocus(hWnd);g_ViewerFocused=true;(left?g_RemoteLeftDown:g_RemoteRightDown)=true;SetCapture(hWnd);sendButton(d);return 0;
    }
    case WM_MOUSEMOVE: {
        static uint64_t lastMove=0; uint64_t now=GetTickCount64(); if(now-lastMove<4)return 0;lastMove=now;
        POINT pt{(short)LOWORD(lp),(short)HIWORD(lp)}; RECT d{};
        if(g_ViewerFocused && IsViewerPointTarget(hWnd,pt,&d))
            PushEv(shared::SerializeMessage(shared::MessageType::MouseEvent,shared::MouseEvent{float(pt.x-d.left)/(d.right-d.left),float(pt.y-d.top)/(d.bottom-d.top),255,g_RemoteLeftDown,0}));
        return 0;
    }
    case WM_CLIPBOARDUPDATE: { if(g_IsConnected && OpenClipboard(hWnd)){ HANDLE h=GetClipboardData(CF_UNICODETEXT); if(h){ wchar_t* w=(wchar_t*)GlobalLock(h); if(w){ int n=WideCharToMultiByte(CP_UTF8,0,w,-1,0,0,0,0); if(n>1){ std::string s(n-1,'\0'); WideCharToMultiByte(CP_UTF8,0,w,-1,&s[0],n,0,0); if(g_ClipboardSyncEnabled && s!=g_clientLastFromHost && s!=g_clientLastSent){ g_clientLastSent=s; PushEv(gupt::shared::SerializeClipboardText(s)); } } GlobalUnlock(h); } } CloseClipboard(); } break; }
    case WM_SIZE: { g_WinW=LOWORD(lp); g_WinH=HIWORD(lp); g_SidebarX=g_SidebarOpen?(std::max)(0,g_WinW-260):g_WinW; if(g_BackDC){ DeleteDC(g_BackDC); g_BackDC=NULL; } if(g_BackBmp){ DeleteObject(g_BackBmp); g_BackBmp=NULL; } InvalidateRect(hWnd, NULL, TRUE); break; }
    case WM_CLOSE: PostQuitMessage(0); break;
    default: return DefWindowProcA(hWnd,msg,wp,lp);
    } return 0;
}

LRESULT CALLBACK KbdHookProc(int code, WPARAM wp, LPARAM lp) { if(code == HC_ACTION && g_IsFullscreen && g_IsConnected && g_ViewerFocused) { KBDLLHOOKSTRUCT* hs = (KBDLLHOOKSTRUCT*)lp; bool sysKey = (hs->vkCode == VK_TAB && (hs->flags & LLKHF_ALTDOWN)) || (hs->vkCode == VK_LWIN) || (hs->vkCode == VK_RWIN) || (hs->vkCode == VK_ESCAPE && (GetKeyState(VK_CONTROL)&0x8000)); if(sysKey || (GetKeyState(VK_LWIN)&0x8000) || (GetKeyState(VK_RWIN)&0x8000)) { gupt::shared::KeyboardEvent ke = {(uint16_t)hs->vkCode, (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN)}; PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::KeyboardEvent, ke)); return 1; } } return CallNextHookEx(g_hKbdHook, code, wp, lp); }

static void RunClientMode(HINSTANCE hInst) {
    std::thread(PowerKeepAwakeLoop).detach();

    WNDCLASSEXA wc={sizeof(WNDCLASSEXA)}; wc.lpfnWndProc=ClientWndProc; wc.hInstance=hInst; wc.hIcon=(HICON)LoadImageA(hInst,MAKEINTRESOURCEA(101),IMAGE_ICON,32,32,0); wc.lpszClassName="GuptC"; wc.hCursor=LoadCursor(NULL,IDC_ARROW); RegisterClassExA(&wc);
    HWND hWnd=CreateWindowExA(WS_EX_APPWINDOW,"GuptC","Gupt Remote Desktop",WS_OVERLAPPEDWINDOW|WS_VISIBLE,CW_USEDEFAULT,CW_USEDEFAULT,1280,720,NULL,NULL,hInst,NULL);
    AddClipboardFormatListener(hWnd); SetTimer(hWnd,4,33,0);
    g_hKbdHook = SetWindowsHookEx(WH_KEYBOARD_LL, KbdHookProc, hInst, 0);
    g_RecQuit = false;
    g_RecThread = std::thread(RecordingLoop);
    std::thread leaseThread(RecordingLeaseLoop);
    g_Client.SetMessageCallback([hWnd](gupt::shared::MessageType t,const std::vector<uint8_t>& p){
        if(t==gupt::shared::MessageType::ConnectResponse && p.size() == sizeof(gupt::shared::ConnectResponse) && p[0] <= 1){
            auto res = reinterpret_cast<const gupt::shared::ConnectResponse*>(p.data());
            g_IsConnected = res->accepted;
            PostWindowTitle(hWnd, res->accepted ? "Gupt - Connected (LAN)" : "Gupt - Connection denied");
            if(!res->accepted){g_RelaySessionEnded=true;g_FrameDirty=true;g_Client.Disconnect();}
        } else if(t==gupt::shared::MessageType::Disconnect) {
            g_IsConnected = false; g_RecEnabled = false; ResetClientRecordingPermission();
            PostWindowTitle(hWnd, "Gupt - Disconnected");
        } else if(g_IsConnected && (t==shared::MessageType::AudioData || t==shared::MessageType::RecordingPermission)) ReceiveRecordingPacket(t,p);
        else if(g_IsConnected && t==gupt::shared::MessageType::FrameData)ProcessFrame(p,hWnd); else if(g_IsConnected && t==gupt::shared::MessageType::ClipboardText && p.size() <= 1024*1024){ std::string s((char*)p.data(),p.size()); g_clientLastFromHost=s; int wn=MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,0,0); if(wn>0){ HGLOBAL m=GlobalAlloc(GMEM_MOVEABLE,wn*sizeof(wchar_t)); wchar_t* d=(wchar_t*)GlobalLock(m); MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,d,wn); GlobalUnlock(m); if(OpenClipboard(NULL)){EmptyClipboard();SetClipboardData(CF_UNICODETEXT,m);CloseClipboard();} } } });

    // Independent Sovereign Heartbeat Thread (use 5-byte MessageHeader on LAN TCP to preserve framing)
    std::thread([](){ while(true){ if(g_IsConnected){ PushEv(shared::SerializeRawMessage(shared::MessageType::Heartbeat, nullptr, 0)); } Sleep(2000); } }).detach();

    SetTimer(hWnd,2,100,0); MSG m; while(GetMessage(&m,0,0,0)){TranslateMessage(&m);DispatchMessage(&m);}

    // Finalise any recording in progress so the MP4 is playable.
    g_RecQuit = true; g_RecEnabled = false; if(leaseThread.joinable()) leaseThread.join(); if(g_RecThread.joinable()) g_RecThread.join();
}

LRESULT CALLBACK LauncherWndProc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch(msg) {
    case WM_CREATE: {
        g_FontTitle=CreateFontA(24,0,0,0,900,0,0,0,0,0,0,0,0,"Segoe UI"); g_FontBody=CreateFontA(16,0,0,0,400,0,0,0,0,0,0,0,0,"Segoe UI"); g_FontBtn=CreateFontA(18,0,0,0,700,0,0,0,0,0,0,0,0,"Segoe UI");
        HINSTANCE hi=((LPCREATESTRUCT)lp)->hInstance;
        g_hRadioHost=CreateWindowExA(0,"BUTTON","Host (Share Screen)",WS_CHILD|WS_VISIBLE|BS_AUTORADIOBUTTON,60,140,250,30,hWnd,(HMENU)101,hi,0);
        g_hRadioClient=CreateWindowExA(0,"BUTTON","Client (View Screen)",WS_CHILD|WS_VISIBLE|BS_AUTORADIOBUTTON,60,180,250,30,hWnd,(HMENU)102,hi,0);
        SendMessage(g_hRadioHost,BM_SETCHECK,BST_CHECKED,0);
        g_hEditIp=CreateWindowExA(0,"EDIT","",WS_CHILD|WS_BORDER,60,225,300,32,hWnd,(HMENU)103,hi,0);
        CreateWindowExA(0,"BUTTON","Launch Gupt",WS_CHILD|WS_VISIBLE|BS_OWNERDRAW,60,290,140,42,hWnd,(HMENU)1,hi,0);
        CreateWindowExA(0,"BUTTON","Cancel",WS_CHILD|WS_VISIBLE|BS_OWNERDRAW,220,290,140,42,hWnd,(HMENU)2,hi,0);
        SendMessage(g_hRadioHost,WM_SETFONT,(WPARAM)g_FontBody,1); SendMessage(g_hRadioClient,WM_SETFONT,(WPARAM)g_FontBody,1); SendMessage(g_hEditIp,WM_SETFONT,(WPARAM)g_FontBody,1);
        break;
    }
    case WM_CTLCOLORSTATIC: SetTextColor((HDC)wp,CLR_TEXT);SetBkColor((HDC)wp,CLR_CARD);return(LRESULT)CreateSolidBrush(CLR_CARD);
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC hdc=BeginPaint(hWnd,&ps); RECT r; GetClientRect(hWnd,&r);
        HDC hdcBack = CreateCompatibleDC(hdc); HBITMAP hbmBack = CreateCompatibleBitmap(hdc, r.right, r.bottom); HBITMAP hOld = (HBITMAP)SelectObject(hdcBack, hbmBack);
        RECT hr={0,0,r.right,100}; HBRUSH hhb=CreateSolidBrush(CLR_HEADER); FillRect(hdcBack,&hr,hhb); DeleteObject(hhb);
        RECT bbr={0,100,r.right,r.bottom}; HBRUSH bbb=CreateSolidBrush(CLR_BG); FillRect(hdcBack,&bbr,bbb); DeleteObject(bbb);
        SetBkMode(hdcBack,TRANSPARENT); SelectObject(hdcBack,g_FontTitle); SetTextColor(hdcBack,RGB(255,255,255));
        RECT tr={25,25,r.right,65}; DrawTextA(hdcBack,"Gupt Remote Desktop",-1,&tr,0);
        SelectObject(hdcBack,g_FontBody); SetTextColor(hdcBack,RGB(210,210,255));
        RECT sr={25,55,r.right,85}; DrawTextA(hdcBack,"Secure, lightweight screen sharing",-1,&sr,0);
        RECT gr={30,120,r.right-30,240}; DrawRoundedRect(hdcBack,gr,10,CLR_CARD,CLR_BORDER,1);
        BitBlt(hdc, 0, 0, r.right, r.bottom, hdcBack, 0, 0, SRCCOPY);
        SelectObject(hdcBack, hOld); DeleteObject(hbmBack); DeleteDC(hdcBack); EndPaint(hWnd,&ps); break;
    }
    case WM_COMMAND: { if(LOWORD(wp)==101)ShowWindow(g_hEditIp,0); if(LOWORD(wp)==102)ShowWindow(g_hEditIp,1); if(LOWORD(wp)==1){ g_LaunchAsHost=(SendMessage(g_hRadioHost,BM_GETCHECK,0,0)==BST_CHECKED); if(!g_LaunchAsHost){char b[64];GetWindowTextA(g_hEditIp,b,64);g_HostIp=b;} g_Launched=1; DestroyWindow(hWnd); } if(LOWORD(wp)==2)DestroyWindow(hWnd); break; }
    case WM_DRAWITEM: { LPDRAWITEMSTRUCT d=(LPDRAWITEMSTRUCT)lp; bool l=(d->CtlID==1); POINT pt; GetCursorPos(&pt); ScreenToClient(hWnd, &pt); bool h = PtInRect(&d->rcItem, pt); bool s = (d->itemState & ODS_SELECTED); COLORREF bg = l ? (s ? RGB(100, 70, 220) : (h ? RGB(130, 100, 255) : CLR_ACCENT)) : (s ? RGB(30, 30, 45) : (h ? RGB(45, 45, 65) : CLR_CARD)); DrawRoundedRect(d->hDC, d->rcItem, 8, bg, CLR_BORDER, 1); SetBkMode(d->hDC, TRANSPARENT); SetTextColor(d->hDC, CLR_TEXT); SelectObject(d->hDC, g_FontBtn); DrawTextA(d->hDC, l?"Launch Gupt":"Cancel", -1, &d->rcItem, DT_CENTER|DT_VCENTER|DT_SINGLELINE); return 1; }
    case WM_DESTROY: PostQuitMessage(0); break;
    default: return DefWindowProcA(hWnd,msg,wp,lp);
    } return 0;
}

int WINAPI WinMain(HINSTANCE h, HINSTANCE, LPSTR, int) {
    SetProcessDPIAware(); CoInitializeEx(0, COINIT_MULTITHREADED);
    std::thread(EvSenderLoop).detach();
    WNDCLASSEXA wc={sizeof(WNDCLASSEXA)}; wc.lpfnWndProc=LauncherWndProc; wc.hInstance=h; wc.hIcon=(HICON)LoadImageA(h,MAKEINTRESOURCEA(101),IMAGE_ICON,32,32,0); wc.lpszClassName="GuptL"; wc.hbrBackground=CreateSolidBrush(CLR_BG); wc.hCursor=LoadCursor(0,IDC_ARROW); RegisterClassExA(&wc);
    DWORD style = WS_SYSMENU|WS_CAPTION|WS_MINIMIZEBOX|WS_VISIBLE; RECT wr = {0, 0, 380, 380}; AdjustWindowRectEx(&wr, style, FALSE, 0);
    HWND hW=CreateWindowExA(WS_EX_APPWINDOW,"GuptL","Gupt Remote Desktop",style,CW_USEDEFAULT,CW_USEDEFAULT,wr.right-wr.left,wr.bottom-wr.top,0,0,h,0);
    ShowWindow(g_hEditIp,SW_HIDE); MSG m; while(GetMessage(&m,0,0,0)){TranslateMessage(&m);DispatchMessage(&m);}
    if(!g_Launched) return 0;
    if(g_LaunchAsHost) RunHostMode(); else RunClientMode(h);
    return 0;
}
