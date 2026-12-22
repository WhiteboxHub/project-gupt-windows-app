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
#include <winhttp.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <condition_variable>
#include <algorithm>
#include <shellapi.h>
#include <shlobj.h>
#include "Shared/Protocol.h"
#include "Core/Network/TcpNetwork.h"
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
static bool g_ForceFullScan = true;
static bool g_IsConnected = false, g_UsingRelay = false, g_SidebarOpen = false, g_IsFullscreen = false, g_SessionActive = false, g_ClipboardSyncEnabled = true;

static std::mutex g_FrameMutex, g_hostClipMtx, g_EvMtx, g_SendMtx, g_EncMtx;
static std::vector<uint8_t> g_PendingFrame, g_RawQueue;
static uint32_t g_RawW=0, g_RawH=0;
static uint32_t g_DirtyX=0, g_DirtyY=0, g_DirtyW=0, g_DirtyH=0;
static bool g_HasDirtyBounds=false;
static std::vector<std::vector<uint8_t>> g_SendQueue;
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

class WsRelay {
public:
    HINTERNET hSession=NULL, hConnect=NULL, hRequest=NULL, hWS=NULL;
    bool connected=false;
    std::mutex mtx;
    bool Open(std::string host, int port, std::string path, bool secure) {
        if(connected) Close();
        hSession = WinHttpOpen(L"Gupt/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if(!hSession) return false;
        std::wstring wHost(host.begin(), host.end());
        hConnect = WinHttpConnect(hSession, wHost.c_str(), port, 0);
        if(!hConnect) return false;
        DWORD flags = secure ? WINHTTP_FLAG_SECURE : 0;
        std::wstring wPath(path.begin(), path.end());
        hRequest = WinHttpOpenRequest(hConnect, L"GET", wPath.c_str(), NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        WinHttpSetOption(hRequest, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, NULL, 0);
        if (WinHttpSendRequest(hRequest, NULL, 0, NULL, 0, 0, 0) && WinHttpReceiveResponse(hRequest, NULL)) {
            hWS = WinHttpWebSocketCompleteUpgrade(hRequest, NULL);
            WinHttpCloseHandle(hRequest); hRequest = NULL;
            if(hWS) { connected = true; return true; }
        }
        return false;
    }
    void Close() { if(hWS) WinHttpWebSocketClose(hWS, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0); if(hWS) WinHttpCloseHandle(hWS); if(hConnect) WinHttpCloseHandle(hConnect); if(hSession) WinHttpCloseHandle(hSession); hWS=NULL; hConnect=NULL; hSession=NULL; connected=false; }
    bool Send(const void* data, uint32_t len) { 
        if(!connected) return false;
        std::lock_guard<std::mutex> lk(mtx); 
        DWORD r = WinHttpWebSocketSend(hWS, WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE, (void*)data, len);
        if(r != 0) connected = false;
        return r == 0;
    }
    std::vector<uint8_t> Recv() {
        if(!connected) return {};
        std::vector<uint8_t> buf, frag(64*1024);
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type; DWORD read;
        do { 
            DWORD r; r = WinHttpWebSocketReceive(hWS, frag.data(), (DWORD)frag.size(), &read, &type);
            if(r != 0) { connected=false; return {}; }
            buf.insert(buf.end(), frag.begin(), frag.begin()+read);
        } while(type == WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE);
        return buf;
    }
};
static gupt::core::network::TcpClient g_Client;
static WsRelay g_Relay;

static void PushOutbound(std::vector<uint8_t> f, bool isUrgent) {
    {
        std::lock_guard<std::mutex> lk(g_SendMtx);
        if(isUrgent || f.size() < 400) g_SendQueue.push_back(std::move(f));
        else g_PendingFrame = std::move(f);
    }
    g_SendCv.notify_one();
}

static void HostEncoderLoop(gupt::core::capture::ScreenCapturer* capturer) {
    int frameCounter = 0;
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
            if(!hasDirty || frameCounter > 240) {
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
                        PushOutbound(gupt::shared::SerializeFrame({0, w, h, tw, th, minX, minY, 32, (tw < w || th < h), 0}, jpg), false);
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
        {
            std::unique_lock<std::mutex> lk(g_SendMtx);
            g_SendCv.wait(lk, []{ return !g_SendQueue.empty() || !g_PendingFrame.empty(); });
            cmds = std::move(g_SendQueue); g_SendQueue.clear();
            frame = std::move(g_PendingFrame); g_PendingFrame.clear();
        }
        for(auto& c : cmds) {
            if(srv->IsClientConnected()) srv->SendRaw(c);
            else if(g_Relay.connected) g_Relay.Send(c.data(), (uint32_t)c.size());
        }
        if(!frame.empty()) {
            if(srv->IsClientConnected()) srv->SendRaw(frame);
            else if(g_Relay.connected) g_Relay.Send(frame.data(), (uint32_t)frame.size());
        }
    }
}

static std::vector<uint8_t> g_LatestFrame, g_DrawingFrame;
static uint32_t g_FrameW = 0, g_FrameH = 0, g_DrawW = 0, g_DrawH = 0;
static int g_DestX = 0, g_DestY = 0, g_DestW = 800, g_DestH = 600, g_WinW = 0, g_WinH = 0, g_SidebarX = 0;
static HDC g_BackDC = NULL; static HBITMAP g_BackBmp = NULL;
static RECT g_SavedRect={0,0,800,600}, g_TabRect, g_CloseBtnRect, g_FullscreenBtnRect;
static std::string g_lastFromClient, g_clientLastFromHost, g_clientLastSent;

// ── Client-side recording state ─────────────────────────────────────────────
static std::atomic<bool> g_RecEnabled{false}, g_RecActive{false}, g_RecQuit{false};
static std::atomic<uint64_t> g_FrameSeq{0}, g_RecStartTick{0};
static std::mutex g_RecMtx;                       // guards g_RecError
static std::string g_RecError;
static std::thread g_RecThread;
static RECT g_RecToggleRect = {0,0,0,0}, g_RecAudioRect = {0,0,0,0};
static std::atomic<int> g_RecAudioMode{3};        // bit 0 = microphone, bit 1 = system audio (0 = off, 3 = both)
static std::atomic<bool> g_RecHasAudio{false};
static std::string g_RecAudioNote;                // guarded by g_RecMtx

static void PushEv(std::vector<uint8_t> m) {
    { 
        std::lock_guard<std::mutex> lk(g_EvMtx); 
        if(m.size()==1 && m[0]==0xFF){ g_EvQueue.insert(g_EvQueue.begin(), std::move(m)); }
        else if(m.size()>1 && m[0]==(uint8_t)gupt::shared::MessageType::MouseEvent){
            bool replaced=false;
            for(auto& old : g_EvQueue) if(old.size()>1 && old[0]==(uint8_t)gupt::shared::MessageType::MouseEvent){ old=std::move(m); replaced=true; break; }
            if(!replaced) g_EvQueue.push_back(std::move(m));
        } else { g_EvQueue.push_back(std::move(m)); }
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

static std::string HttpGet(const std::string& path) {
    std::string res; HINTERNET hS = WinHttpOpen(L"Gupt/1.0", 0, 0, 0, 0);
    if(hS){
        std::wstring wH(g_SignalingHost.begin(), g_SignalingHost.end()), wP(path.begin(), path.end());
        HINTERNET hC = WinHttpConnect(hS, wH.c_str(), g_SignalingPort, 0);
        HINTERNET hR = WinHttpOpenRequest(hC, L"GET", wP.c_str(), 0, 0, 0, g_SignalingPort==443?WINHTTP_FLAG_SECURE:0);
        if(WinHttpSendRequest(hR, 0, 0, 0, 0, 0, 0) && WinHttpReceiveResponse(hR, 0)){
            DWORD sz=0; do{ WinHttpQueryDataAvailable(hR, &sz); if(!sz)break; char* b=new char[sz+1]; DWORD r=0;
            WinHttpReadData(hR, b, sz, &r); b[r]=0; res+=b; delete[] b; }while(sz>0);
        }
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
    }
    return res;
}
static std::string DecodeIP(const std::string& id) {
    unsigned int a,b,c,d; if(sscanf(id.c_str(), "%02X%02X%02X%02X", &a,&b,&c,&d)!=4) return "";
    char buf[16]; sprintf(buf, "%u.%u.%u.%u", a,b,c,d); return buf;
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
            if (n > 1) { res.resize(n - 1); WideCharToMultiByte(CP_UTF8, 0, w, -1, &res[0], n, 0, 0); }
            GlobalUnlock(h); } }
    CloseClipboard(); return res;
}

static std::vector<uint8_t> MakeConnectRequest() {
    gupt::shared::ConnectRequest req = {};
    strncpy(req.sessionId, g_CurrentSessionId.empty() ? "GUPT_SESSION" : g_CurrentSessionId.c_str(), sizeof(req.sessionId) - 1);
    strncpy(req.authenticationToken, "GUPT_LOCAL_TOKEN", sizeof(req.authenticationToken) - 1);
    return gupt::shared::SerializeMessage(gupt::shared::MessageType::ConnectRequest, req);
}

// ── Host: small red dot shown while the client is recording ──────────────────
// Own thread + message loop so it paints independently of the host's main loop.
static HWND g_hRecBanner = NULL;
static std::atomic<uint64_t> g_RecNoticeTick{0};

static LRESULT CALLBACK RecBannerProc(HWND hw, UINT m, WPARAM w, LPARAM l) {
    switch(m) {
    case WM_PAINT: { // solid red dot (the window itself is clipped to a circle)
        PAINTSTRUCT ps; HDC dc = BeginPaint(hw, &ps); RECT r; GetClientRect(hw, &r);
        HBRUSH b = CreateSolidBrush(RGB(220, 30, 45)); FillRect(dc, &r, b); DeleteObject(b);
        EndPaint(hw, &ps); return 0;
    }
    case WM_TIMER: // hide if the client stops refreshing the notice (e.g. it crashed or disconnected)
        if(IsWindowVisible(hw) && GetTickCount64() - g_RecNoticeTick > 6000) ShowWindow(hw, SW_HIDE);
        return 0;
    case WM_APP + 1:
        if(w) SetWindowPos(hw, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        else ShowWindow(hw, SW_HIDE);
        return 0;
    }
    return DefWindowProcW(hw, m, w, l);
}

static void RecBannerThread() {
    WNDCLASSEXW wc = {sizeof(WNDCLASSEXW)}; wc.lpfnWndProc = RecBannerProc; wc.hInstance = GetModuleHandle(NULL);
    wc.lpszClassName = L"GuptRecBanner"; wc.hCursor = LoadCursor(NULL, IDC_ARROW); RegisterClassExW(&wc);
    const int bw = 18, bh = 18;   // small red dot on the left edge of the screen
    HWND hw = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
        L"GuptRecBanner", L"Gupt recording notice", WS_POPUP, 12, 12, bw, bh, NULL, NULL, wc.hInstance, NULL);
    if(!hw) return;
    SetWindowRgn(hw, CreateEllipticRgn(0, 0, bw + 1, bh + 1), FALSE);
    SetLayeredWindowAttributes(hw, 0, 240, LWA_ALPHA);
    SetTimer(hw, 1, 1000, NULL);
    g_hRecBanner = hw;
    MSG msg; while(GetMessage(&msg, NULL, 0, 0)) { TranslateMessage(&msg); DispatchMessage(&msg); }
}

static void ShowRecordingNotice(bool on) {
    g_RecNoticeTick = GetTickCount64();
    if(g_hRecBanner) PostMessage(g_hRecBanner, WM_APP + 1, on ? 1 : 0, 0);
}

static void RunHostMode() {
    std::thread(PowerKeepAwakeLoop).detach();
    std::thread(RecBannerThread).detach();

    core::input::InputInjector injector;
    std::string json = HttpGet("/register");
    size_t pos = json.find("sessionId\":\"");
    if(pos != std::string::npos){
        g_CurrentSessionId = json.substr(pos + 12);
        size_t end = g_CurrentSessionId.find("\"");
        if(end != std::string::npos) g_CurrentSessionId = g_CurrentSessionId.substr(0, end);
    } else g_CurrentSessionId = "ERROR";

    std::string rPath = "/relay?role=host&session=" + g_CurrentSessionId;
    g_Relay.Open(g_SignalingHost, g_SignalingPort, rPath, g_SignalingPort==443);

    WNDCLASSEXA hwc={sizeof(WNDCLASSEXA)}; hwc.lpfnWndProc=[](HWND hw,UINT m,WPARAM w,LPARAM l)->LRESULT{
        if(m==WM_CLIPBOARDUPDATE){ std::string c=GetClipboardText(); if(!c.empty() && c!=g_lastFromClient){ {std::lock_guard<std::mutex> lk(g_hostClipMtx); if(c==g_lastFromClient)return 0;} auto s=shared::SerializeClipboardText(c); if(g_Relay.connected)g_Relay.Send(s.data(),s.size()); } }
        return DefWindowProcA(hw,m,w,l);
    }; hwc.lpszClassName="GuptH"; hwc.hInstance=GetModuleHandle(NULL); RegisterClassExA(&hwc);
    HWND hHidden=CreateWindowExA(0,"GuptH",0,0,0,0,0,0,HWND_MESSAGE,0,0,0);
    AddClipboardFormatListener(hHidden);

    std::thread([rPath, &injector]() {
        while (true) {
            if(!g_Relay.connected) {
                g_Relay.Open(g_SignalingHost, g_SignalingPort, rPath, g_SignalingPort==443);
                if(!g_Relay.connected) { Sleep(1000); continue; }
            }
            auto d = g_Relay.Recv(); if(d.empty()){ continue; }
            auto msgs = shared::DeserializeMessages(d);
            for(auto& msg : msgs) {
                auto t = msg.first; auto& p = msg.second;
                if(t == shared::MessageType::ConnectRequest) {
                    if(g_SessionActive) {
                        shared::ConnectResponse res={true, "OK"}; auto f = shared::SerializeMessage(shared::MessageType::ConnectResponse, res);
                        g_Relay.Send(f.data(), f.size());
                    } else if(MessageBoxA(NULL, "Remote client is requesting access via Internet. Allow?", "Gupt Security", MB_YESNO|MB_ICONQUESTION|MB_SETFOREGROUND)==IDYES) {
                        shared::ConnectResponse res={true, "OK"}; auto f = shared::SerializeMessage(shared::MessageType::ConnectResponse, res);
                        g_Relay.Send(f.data(), f.size()); g_SessionActive = true; g_UsingRelay = true; 
                    } else { shared::ConnectResponse res={false, "Denied"}; auto f = shared::SerializeMessage(shared::MessageType::ConnectResponse, res); g_Relay.Send(f.data(), f.size()); }
                }
                else if(t == shared::MessageType::MouseEvent) { injector.IngestMouseEvent(*reinterpret_cast<const shared::MouseEvent*>(p.data())); }
                else if(t == shared::MessageType::KeyboardEvent) { injector.IngestKeyboardEvent(*reinterpret_cast<const shared::KeyboardEvent*>(p.data())); }
                else if(t == shared::MessageType::RecordingState && p.size() >= sizeof(shared::RecordingNotice)) { ShowRecordingNotice(reinterpret_cast<const shared::RecordingNotice*>(p.data())->recording); }
                else if(g_ClipboardSyncEnabled && t == shared::MessageType::ClipboardText){ 
                    std::string s((char*)p.data(),p.size()); {std::lock_guard<std::mutex> lk(g_hostClipMtx); g_lastFromClient=s;} 
                    int wn=MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,0,0); 
                    if(wn>0){ HGLOBAL m=GlobalAlloc(GMEM_MOVEABLE,wn*sizeof(wchar_t)); wchar_t* d=(wchar_t*)GlobalLock(m); MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,d,wn); GlobalUnlock(m); if(OpenClipboard(NULL)){EmptyClipboard();SetClipboardData(CF_UNICODETEXT,m);CloseClipboard();} } 
                }
            }
        }
    }).detach();

    MessageBoxA(NULL, ("Gupt Host is active!\n\nSession ID: " + g_CurrentSessionId).c_str(), "Gupt", MB_OK|MB_ICONINFORMATION);

    core::network::TcpServer server(8080); 
    injector.Initialize();
    core::capture::ScreenCapturer capturer; capturer.Initialize();

    server.SetMessageCallback([&](shared::MessageType t, const std::vector<uint8_t>& p) {
        if(t==shared::MessageType::ConnectRequest) {
            if(g_SessionActive) {
                shared::ConnectResponse res={true,"OK"}; server.SendRaw(shared::SerializeMessage(shared::MessageType::ConnectResponse,res));
            } else if(MessageBoxA(NULL, "Remote client is requesting access on LAN. Allow?", "Gupt Security", MB_YESNO|MB_ICONQUESTION|MB_SETFOREGROUND)==IDYES) {
                g_SessionActive=true; shared::ConnectResponse res={true,"OK"}; server.SendRaw(shared::SerializeMessage(shared::MessageType::ConnectResponse,res));
            } else {
                shared::ConnectResponse res={false,"Denied"}; server.SendRaw(shared::SerializeMessage(shared::MessageType::ConnectResponse,res));
            }
        }
        else if(t==shared::MessageType::MouseEvent) { injector.IngestMouseEvent(*reinterpret_cast<const shared::MouseEvent*>(p.data())); }
        else if(t==shared::MessageType::KeyboardEvent) { injector.IngestKeyboardEvent(*reinterpret_cast<const shared::KeyboardEvent*>(p.data())); }
        else if(t==shared::MessageType::RecordingState && p.size() >= sizeof(shared::RecordingNotice)) { ShowRecordingNotice(reinterpret_cast<const shared::RecordingNotice*>(p.data())->recording); }
        else if(g_ClipboardSyncEnabled && t==shared::MessageType::ClipboardText){ std::string s((char*)p.data(),p.size()); {std::lock_guard<std::mutex> lk(g_hostClipMtx); g_lastFromClient=s;} int wn=MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,0,0); if(wn>0){ HGLOBAL m=GlobalAlloc(GMEM_MOVEABLE,wn*sizeof(wchar_t)); wchar_t* d=(wchar_t*)GlobalLock(m); MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,d,wn); GlobalUnlock(m); if(OpenClipboard(NULL)){EmptyClipboard();SetClipboardData(CF_UNICODETEXT,m);CloseClipboard();} } }
    });
    
    std::thread(HostEncoderLoop, &capturer).detach();
    std::thread(HostDeliveryLoop, &server).detach();
    std::thread([](){ while(true){ if(g_SessionActive) PushOutbound({0},true); Sleep(2000); } }).detach();

    server.Start();

    while(true) {
        if(g_SessionActive) {
            uint64_t loopStart = GetTickCount64();
            std::vector<uint8_t> raw; uint32_t w, h;
            if(capturer.CaptureNextFrame(raw, w, h)) {
                uint32_t dx=0, dy=0, dw=0, dh=0;
                bool hasDirty = capturer.GetLastDirtyBounds(dx, dy, dw, dh);
                { std::lock_guard<std::mutex> lk(g_EncMtx); g_RawQueue = std::move(raw); g_RawW = w; g_RawH = h; g_DirtyX = dx; g_DirtyY = dy; g_DirtyW = dw; g_DirtyH = dh; g_HasDirtyBounds = hasDirty; }
                g_EncCv.notify_one();
            }
            uint64_t el = GetTickCount64() - loopStart;
            if(16 > el) Sleep((DWORD)(16 - el)); 
        } else { Sleep(100); }
        MSG msg; while(PeekMessage(&msg,hHidden,0,0,PM_REMOVE)){ TranslateMessage(&msg); DispatchMessage(&msg); }
    }
}

static IWICImagingFactory* g_WICFactory=NULL;
void ProcessFrame(const std::vector<uint8_t>& p, HWND hWnd) {
    if(p.size()<sizeof(gupt::shared::FrameDataHeader)) return;
    std::unique_lock<std::mutex> lk(g_FrameMutex);   // wait briefly instead of dropping the frame (a dropped delta leaves stale patches)

    gupt::shared::FrameDataHeader* hdr = (gupt::shared::FrameDataHeader*)p.data();
    IStream* stream = SHCreateMemStream(p.data()+sizeof(gupt::shared::FrameDataHeader), (UINT)(p.size()-sizeof(gupt::shared::FrameDataHeader)));
    if(stream) {
        if(!g_WICFactory) CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_WICFactory));
        IWICBitmapDecoder* dec=NULL; g_WICFactory->CreateDecoderFromStream(stream, NULL, WICDecodeMetadataCacheOnDemand, &dec);
        if(dec){
            IWICBitmapFrameDecode* frm=NULL; dec->GetFrame(0, &frm);
            if(frm){
                IWICFormatConverter* conv=NULL; g_WICFactory->CreateFormatConverter(&conv);
                if(conv){
                    conv->Initialize(frm, GUID_WICPixelFormat32bppBGR, WICBitmapDitherTypeNone, NULL, 0.f, WICBitmapPaletteTypeCustom);
                    UINT tw, th; conv->GetSize(&tw, &th); 
                    if(tw > 4096 || th > 4096 || tw == 0 || th == 0) { conv->Release(); frm->Release(); dec->Release(); stream->Release(); return; } 
                    static std::vector<uint8_t> pix; if(pix.size() < tw*th*4) pix.resize(tw*th*4);
                    HRESULT hr = conv->CopyPixels(0, tw*4, (UINT)pix.size(), pix.data());
                    if(SUCCEEDED(hr)) { g_FrameSeq++;
                        if(g_LatestFrame.empty() || g_FrameW != hdr->totalWidth || g_FrameH != hdr->totalHeight) { g_FrameW = hdr->totalWidth; g_FrameH = hdr->totalHeight; g_LatestFrame.assign(g_FrameW * g_FrameH * 4, 0); }
                        if((hdr->targetX + tw <= g_FrameW) && (hdr->targetY + th <= g_FrameH)) { for(uint32_t row=0; row<th; ++row) { memcpy(&g_LatestFrame[((hdr->targetY + row)*g_FrameW + hdr->targetX)*4], &pix[row*tw*4], tw*4); } }
                    }
                    conv->Release();
                }
                frm->Release();
            }
            dec->Release();
        }
        stream->Release();
    }
}

// ── Client-side recording ───────────────────────────────────────────────────
// Recording starts automatically once screen frames are arriving (toggle ON + connected) and stops
// on disconnect, toggle OFF, or exit. Files go to <Downloads>\Gupt\YYYY-MM-DD HH-MM-SS.mp4.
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

static void NotifyHostRecording(bool on) {
    gupt::shared::RecordingNotice n = {on};
    PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::RecordingState, n));
}

static void RecordingLoop() {
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    gupt::core::recording::ScreenRecorder rec;
    gupt::core::recording::AudioCapture audio;
    const uint32_t kFps = 15;
    uint64_t seqAtStop = g_FrameSeq;      // only start once *new* frames arrive (not a stale one after reconnect)
    uint64_t lastNotify = 0;
    std::vector<uint8_t> snap; uint32_t sw = 0, sh = 0;
    std::vector<int16_t> abuf;
    uint64_t snapSeq = (uint64_t)-1;       // frame sequence number that `snap` holds
    auto grabFrame = [&]() {               // copy the latest frame only if it changed (keeps the lock free for the viewer)
        if(snapSeq == g_FrameSeq.load() && !snap.empty()) return;
        std::lock_guard<std::mutex> lk(g_FrameMutex); sw = g_FrameW; sh = g_FrameH; snap = g_LatestFrame; snapSeq = g_FrameSeq.load();
    };

    auto setNote = [](const std::string& n) { std::lock_guard<std::mutex> lk(g_RecMtx); g_RecAudioNote = n; };

    // Audio is driven by the wall clock (anchored to the recorder's start), so it stays in step with the video.
    auto pumpAudio = [&]() {
        if(!g_RecHasAudio) return;
        uint64_t target = (GetTickCount64() - rec.StartTick()) * 48;      // 48 kHz frames that should exist by now
        uint64_t written = rec.AudioFrames();
        if(target <= written + 480) return;                              // write in chunks of >= 10 ms
        uint32_t n = (uint32_t)std::min<uint64_t>(target - written, 48000);
        abuf.resize((size_t)n * 2); audio.Pull(abuf.data(), n); rec.WriteAudio(abuf.data(), n);
    };
    auto finish = [&](bool resetSeq) {
        rec.Stop(); audio.Stop(); g_RecActive = false; g_RecHasAudio = false;
        if(resetSeq) seqAtStop = g_FrameSeq;
        NotifyHostRecording(false);
    };

    while(!g_RecQuit) {
        bool want = g_RecEnabled && g_IsConnected;
        if(rec.IsActive()) {
            if(!want) { finish(true); }
            else {
                pumpAudio();
                grabFrame();
                if(snap.size() < (size_t)sw * sh * 4 || (sw & ~1u) != rec.Width() || (sh & ~1u) != rec.Height()) {
                    finish(false);                       // host resolution changed: close this file, next frame starts a new one
                } else if(!rec.WriteFrame(snap.data(), sw, sh)) {
                    { std::lock_guard<std::mutex> lk(g_RecMtx); g_RecError = "Recording stopped: " + rec.LastError(); }
                    g_RecEnabled = false; finish(true);
                } else if(GetTickCount64() - lastNotify > 2000) { lastNotify = GetTickCount64(); NotifyHostRecording(true); }
            }
        } else if(want && g_FrameSeq > seqAtStop) {
            NotifyHostRecording(true); lastNotify = GetTickCount64();       // tell the host before anything is stored

            int mode = g_RecAudioMode;
            bool haveAudio = false; std::string note;
            if(mode != 0) { haveAudio = audio.Start((mode & 1) != 0, (mode & 2) != 0); note = audio.Notes(); }

            snapSeq = (uint64_t)-1; grabFrame();
            if(!snap.empty() && snap.size() >= (size_t)sw * sh * 4) {
                SYSTEMTIME st; GetLocalTime(&st);
                wchar_t name[64]; _snwprintf(name, 64, L"\\%04d-%02d-%02d %02d-%02d-%02d.mp4", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond); name[63] = 0;
                std::wstring path = RecordingsDir() + name;
                bool started = rec.Start(path, sw, sh, kFps, haveAudio);
                if(!started && haveAudio) {                              // e.g. no AAC encoder: fall back to video only
                    audio.Stop(); haveAudio = false; note += "Audio encoder unavailable - video only. ";
                    started = rec.Start(path, sw, sh, kFps, false);
                }
                setNote(note);
                if(started) {
                    g_RecHasAudio = haveAudio; if(haveAudio) audio.Flush();
                    g_RecStartTick = GetTickCount64(); g_RecActive = true;
                    rec.WriteFrame(snap.data(), sw, sh);
                } else {
                    audio.Stop();
                    { std::lock_guard<std::mutex> lk(g_RecMtx); g_RecError = "Could not start: " + rec.LastError(); }
                    g_RecEnabled = false; NotifyHostRecording(false);
                }
            } else audio.Stop();
        }
        Sleep(1000 / kFps);
    }
    if(rec.IsActive()) { rec.Stop(); audio.Stop(); g_RecActive = false; g_RecHasAudio = false; NotifyHostRecording(false); }
    CoUninitialize();
}

static const wchar_t* AudioModeLabel(int mode) {
    switch(mode) { case 1: return L"Audio: Mic only"; case 2: return L"Audio: System only"; case 3: return L"Audio: Mic + System"; }
    return L"Audio: Off";
}

static void DrawRecordingPanel() {
    HDC dc = g_BackDC; int x0 = g_SidebarX + 20, x1 = g_WinW - 20;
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

    // Audio source button (cycles Mic + System -> Mic -> System -> Off); locked while recording
    int mode = g_RecAudioMode;
    g_RecAudioRect = {x0, 382, x1, 426};
    DrawRoundedRect(dc, g_RecAudioRect, 8, CLR_BG, CLR_BORDER, 1);
    SetTextColor(dc, active ? CLR_SUBTEXT : CLR_TEXT);
    DrawTextW(dc, AudioModeLabel(mode), -1, &g_RecAudioRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SetTextColor(dc, CLR_TEXT);

    // Status + notes use the smaller body font
    HFONT f = g_FontBody ? g_FontBody : (HFONT)GetStockObject(DEFAULT_GUI_FONT); HFONT of = (HFONT)SelectObject(dc, f);
    std::wstring status; COLORREF sc = CLR_SUBTEXT; std::string err, note;
    { std::lock_guard<std::mutex> lk(g_RecMtx); err = g_RecError; note = g_RecAudioNote; }
    if(active) {
        uint64_t sec = (GetTickCount64() - g_RecStartTick) / 1000; wchar_t b[64];
        _snwprintf(b, 64, L"\u25CF REC  %02u:%02u%s", (unsigned)(sec / 60), (unsigned)(sec % 60), (mode != 0 && !g_RecHasAudio) ? L"  (no audio)" : L""); b[63] = 0;
        status = b; sc = RGB(255, 90, 90);
    } else if(!err.empty()) { status = std::wstring(err.begin(), err.end()); sc = RGB(255, 150, 90); }
    else if(on) status = g_IsConnected ? L"Armed: starts when screen is live" : L"Armed: starts when connected";
    else status = L"Recording is OFF";
    SetTextColor(dc, sc);
    RECT sr = {x0, 346, x1, 372}; DrawTextW(dc, status.c_str(), -1, &sr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    if(!note.empty()) {
        std::wstring wn(note.begin(), note.end()); SetTextColor(dc, RGB(255, 150, 90));
        RECT nr = {x0, 434, x1, 500}; DrawTextW(dc, wn.c_str(), -1, &nr, DT_LEFT | DT_TOP | DT_WORDBREAK);
    }
    SelectObject(dc, of); SetTextColor(dc, CLR_TEXT);
}

static void HandleRecordingClick(HWND, POINT pt) {
    if(PtInRect(&g_RecToggleRect, pt)) {
        bool turningOn = !g_RecEnabled;
        if(turningOn) { std::lock_guard<std::mutex> lk(g_RecMtx); g_RecError.clear(); g_RecAudioNote.clear(); }
        g_RecEnabled = turningOn; return;
    }
    if(PtInRect(&g_RecAudioRect, pt) && !g_RecActive) {
        int m = g_RecAudioMode; g_RecAudioMode = (m == 3) ? 1 : (m == 1) ? 2 : (m == 2) ? 0 : 3;
        std::lock_guard<std::mutex> lk(g_RecMtx); g_RecAudioNote.clear();
    }
}

LRESULT CALLBACK ClientWndProc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch(msg) {
    case WM_TIMER: {
        if(wp==4) { InvalidateRect(hWnd, 0, FALSE); } 
        if(wp==1){ int target=g_SidebarOpen?g_WinW-260:g_WinW; if(g_SidebarX!=target){ g_SidebarX+=(target>g_SidebarX?60:-60); if(abs(g_SidebarX-target)<60)g_SidebarX=target; InvalidateRect(hWnd,0,FALSE); } else KillTimer(hWnd,1); }
        if(wp==2){ KillTimer(hWnd,2);
            std::thread([hWnd](){
                CoInitializeEx(0, COINIT_MULTITHREADED);
                SetWindowTextA(hWnd, "Gupt - Connecting...");
                std::string session = g_HostIp;
                std::string rp="/relay?role=client&session=" + session;
                std::string actualIp = DecodeIP(session);
                if(actualIp.empty() || actualIp.find('.') == std::string::npos){
                    std::string j = HttpGet("/join?id=" + session);
                    size_t pos = j.find("hostIp\":\"");
                    if(pos != std::string::npos){ actualIp = j.substr(pos + 9); size_t end = actualIp.find("\""); if(end != std::string::npos) actualIp = actualIp.substr(0, end); }
                }
                while(true) {
                    if(!actualIp.empty() && g_Client.Connect(actualIp, 8080)){
                        g_UsingRelay = false;
                        SetWindowTextA(hWnd, "Gupt - Waiting for host approval (LAN)");
                        auto req = MakeConnectRequest();
                        g_Client.SendRaw(req);
                        while(g_Client.IsConnected()){Sleep(250);}
                        g_IsConnected = false;
                        SetWindowTextA(hWnd, "Gupt - Reconnecting...");
                        Sleep(1000);
                        continue;
                    }

                    if(g_Relay.Open(g_SignalingHost, g_SignalingPort, rp, g_SignalingPort==443)){
                        g_UsingRelay = true; 
                        auto req = MakeConnectRequest();
                        g_Relay.Send(req.data(), (uint32_t)req.size());
                        bool verified = false; for(int i=0; i<100 && !verified; ++i){ auto d = g_Relay.Recv(); if(d.empty()){ Sleep(100); continue; } auto msgs = gupt::shared::DeserializeMessages(d); for(auto& m : msgs) if(m.first == gupt::shared::MessageType::ConnectResponse) verified = true; }
                        if(verified){
                            g_IsConnected = true; SetWindowTextA(hWnd, "Gupt - Connected (Relay)");
                            while(g_IsConnected){
                                if(g_UsingRelay && !g_Relay.connected){ g_Relay.Open(g_SignalingHost, g_SignalingPort, rp, g_SignalingPort==443); if(!g_Relay.connected){ Sleep(2000); continue; } }
                                auto d = g_Relay.Recv(); if(d.empty()){ Sleep(5); continue; }
                                auto msgs = gupt::shared::DeserializeMessages(d);
                                int lastVid = -1; for(int i=(int)msgs.size()-1; i>=0; --i) if(msgs[i].first == gupt::shared::MessageType::FrameData) { lastVid = i; break; }
                                for(int i=0; i<(int)msgs.size(); ++i){ if(i == lastVid) { ProcessFrame(msgs[i].second, hWnd); PushEv({0xFF}); } else if(msgs[i].first == gupt::shared::MessageType::ClipboardText){ auto& p = msgs[i].second; std::string s((char*)p.data(),p.size()); g_clientLastFromHost=s; int wn=MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,0,0); if(wn>0){ HGLOBAL m=GlobalAlloc(GMEM_MOVEABLE,wn*sizeof(wchar_t)); wchar_t* d=(wchar_t*)GlobalLock(m); MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,d,wn); GlobalUnlock(m); if(OpenClipboard(NULL)){EmptyClipboard();SetClipboardData(CF_UNICODETEXT,m);CloseClipboard();} } } }
                            }
                            g_IsConnected = false;
                        } else { SetWindowTextA(hWnd, "Gupt - Handshake failed, retrying..."); g_Relay.Close(); Sleep(2000); }
                    } else { SetWindowTextA(hWnd, "Gupt - Connection failed, retrying..."); Sleep(2000); }
                }
            }).detach();
        } break;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC hdc=BeginPaint(hWnd,&ps); 
        if(!g_BackDC || !g_BackBmp){ g_BackDC=CreateCompatibleDC(hdc); g_BackBmp=CreateCompatibleBitmap(hdc,g_WinW,g_WinH); SelectObject(g_BackDC,g_BackBmp); }
        HBRUSH hb=CreateSolidBrush(CLR_BG); RECT wr={0,0,g_WinW,g_WinH}; FillRect(g_BackDC,&wr,hb); DeleteObject(hb);
        { std::unique_lock<std::mutex> lk(g_FrameMutex, std::defer_lock); if(lk.try_lock()){ if(!g_LatestFrame.empty()){ if(g_DrawingFrame.size() != g_LatestFrame.size()) g_DrawingFrame.resize(g_LatestFrame.size()); memcpy(g_DrawingFrame.data(), g_LatestFrame.data(), g_LatestFrame.size()); g_DrawW = g_FrameW; g_DrawH = g_FrameH; } } }
        if(!g_DrawingFrame.empty()){
            float ha=(float)g_DrawW/g_DrawH, ca=(float)g_WinW/g_WinH; if(ca>ha){ g_DestH=g_WinH; g_DestW=(int)(g_WinH*ha); g_DestX=(g_WinW-g_DestW)/2; g_DestY=0; } else { g_DestW=g_WinW; g_DestH=(int)(g_WinW/ha); g_DestX=0; g_DestY=(g_WinH-g_DestH)/2; }
            SetStretchBltMode(g_BackDC, HALFTONE); SetBrushOrgEx(g_BackDC, 0, 0, NULL); 
            BITMAPINFO bmi = {0}; bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bmi.bmiHeader.biWidth = (int)g_DrawW; 
            bmi.bmiHeader.biHeight = -(int)g_DrawH; bmi.bmiHeader.biPlanes = 1; bmi.bmiHeader.biBitCount = 32; bmi.bmiHeader.biCompression = BI_RGB;
            StretchDIBits(g_BackDC,g_DestX,g_DestY,g_DestW,g_DestH,0,0,g_DrawW,g_DrawH,g_DrawingFrame.data(),&bmi,DIB_RGB_COLORS,SRCCOPY); 
        } else { SetTextColor(g_BackDC, CLR_SUBTEXT); SetBkMode(g_BackDC, TRANSPARENT); RECT tr={0,0,g_WinW,g_WinH}; DrawTextA(g_BackDC, g_IsConnected ? "Synchronizing..." : "Connecting...", -1, &tr, DT_CENTER|DT_VCENTER|DT_SINGLELINE); }
        SetBkMode(g_BackDC, TRANSPARENT); SetTextColor(g_BackDC, CLR_TEXT);
        if(g_SidebarX<g_WinW){ RECT sr={g_SidebarX,0,g_WinW,g_WinH}; DrawRoundedRect(g_BackDC,sr,0,CLR_CARD,CLR_BORDER,1); g_CloseBtnRect={g_SidebarX+20,80,g_WinW-20,130}; DrawRoundedRect(g_BackDC,g_CloseBtnRect,8,CLR_ACCENT,CLR_BORDER,1); DrawTextA(g_BackDC,"Disconnect",-1,&g_CloseBtnRect,DT_CENTER|DT_VCENTER|DT_SINGLELINE); g_FullscreenBtnRect={g_SidebarX+20,150,g_WinW-20,200}; DrawRoundedRect(g_BackDC,g_FullscreenBtnRect,8,CLR_BG,CLR_BORDER,1); DrawTextA(g_BackDC,g_IsFullscreen?"Exit Fullscreen":"Fullscreen",-1,&g_FullscreenBtnRect,DT_CENTER|DT_VCENTER|DT_SINGLELINE); RECT cr={g_SidebarX+20,220,g_WinW-20,270}; DrawRoundedRect(g_BackDC,cr,8,g_ClipboardSyncEnabled?RGB(50,180,50):CLR_BG,CLR_BORDER,1); DrawTextA(g_BackDC,g_ClipboardSyncEnabled?"Sync Clipboard: ON":"Sync Clipboard: OFF",-1,&cr,DT_CENTER|DT_VCENTER|DT_SINGLELINE); DrawRecordingPanel(); }
        g_TabRect={g_SidebarX-30,g_WinH/2-40,g_SidebarX,g_WinH/2+40}; DrawRoundedRect(g_BackDC,g_TabRect,8,CLR_CARD,CLR_BORDER,1); SetTextColor(g_BackDC,CLR_SUBTEXT); DrawTextA(g_BackDC,g_SidebarOpen?">":"<",-1,&g_TabRect,DT_CENTER|DT_VCENTER|DT_SINGLELINE);
        BitBlt(hdc,0,0,g_WinW,g_WinH,g_BackDC,0,0,SRCCOPY); EndPaint(hWnd,&ps); break;
    }
    case WM_ERASEBKGND: return 1;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: { if(wp==VK_F11 && (msg==WM_KEYDOWN||msg==WM_SYSKEYDOWN)){ g_IsFullscreen=!g_IsFullscreen; if(g_IsFullscreen){ GetWindowRect(hWnd,&g_SavedRect); SetWindowLongPtrA(hWnd,GWL_STYLE,WS_POPUP|WS_VISIBLE); SetWindowPos(hWnd,HWND_TOPMOST,0,0,GetSystemMetrics(SM_CXSCREEN),GetSystemMetrics(SM_CYSCREEN),SWP_FRAMECHANGED); } else { SetWindowLongPtrA(hWnd,GWL_STYLE,WS_OVERLAPPEDWINDOW|WS_VISIBLE); SetWindowPos(hWnd,HWND_NOTOPMOST,g_SavedRect.left,g_SavedRect.top,g_SavedRect.right-g_SavedRect.left,g_SavedRect.bottom-g_SavedRect.top,SWP_FRAMECHANGED); } InvalidateRect(hWnd, NULL, TRUE); return 0; } if(g_IsConnected){ gupt::shared::KeyboardEvent ke={(uint16_t)wp, (msg==WM_KEYDOWN||msg==WM_SYSKEYDOWN)}; PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::KeyboardEvent,ke)); } break; }
    case WM_MOUSEWHEEL: { POINT pt; GetCursorPos(&pt); ScreenToClient(hWnd, &pt); if(g_IsConnected && !(g_SidebarOpen && pt.x >= g_SidebarX)){ gupt::shared::MouseEvent me={(float)(pt.x-g_DestX)/g_DestW, (float)(pt.y-g_DestY)/g_DestH, 255, false, (int16_t)GET_WHEEL_DELTA_WPARAM(wp)}; PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::MouseEvent,me)); } break; }
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_LBUTTONUP: case WM_RBUTTONUP: { POINT pt={(short)LOWORD(lp),(short)HIWORD(lp)}; if(PtInRect(&g_TabRect,pt)){ if(msg==WM_LBUTTONDOWN){g_SidebarOpen=!g_SidebarOpen;SetTimer(hWnd,1,10,0);} return 0; } if(g_SidebarOpen && pt.x >= g_SidebarX){ if(msg==WM_LBUTTONDOWN){ if(PtInRect(&g_CloseBtnRect,pt))PostQuitMessage(0); if(PtInRect(&g_FullscreenBtnRect,pt))SendMessage(hWnd,WM_KEYDOWN,VK_F11,0); RECT cr={g_SidebarX+20, 220, g_WinW-20, 270}; if(PtInRect(&cr,pt)) { g_ClipboardSyncEnabled = !g_ClipboardSyncEnabled; InvalidateRect(hWnd,0,FALSE); } HandleRecordingClick(hWnd, pt); } return 0; } if(g_SidebarOpen && (msg==WM_LBUTTONDOWN||msg==WM_RBUTTONDOWN)){ g_SidebarOpen=false; SetTimer(hWnd,1,10,0); } /* clicking the host screen closes the sidebar (the click still goes to the host) */ if(g_IsConnected && g_DestW > 0 && g_DestH > 0 && pt.x >= g_DestX && pt.x < g_DestX+g_DestW && pt.y >= g_DestY && pt.y < g_DestY+g_DestH){ gupt::shared::MouseEvent me={(float)(pt.x-g_DestX)/g_DestW, (float)(pt.y-g_DestY)/g_DestH, (uint8_t)((msg==WM_LBUTTONDOWN||msg==WM_LBUTTONUP)?0:1), (bool)(msg==WM_LBUTTONDOWN||msg==WM_RBUTTONDOWN), 0}; PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::MouseEvent,me)); } break; }
    case WM_MOUSEMOVE: { static uint64_t lastMove = 0; uint64_t now = GetTickCount64(); if(now - lastMove < 4) break; lastMove = now; int x=(short)LOWORD(lp),y=(short)HIWORD(lp); if(g_IsConnected && !(g_SidebarOpen && x >= g_SidebarX) && g_DestW > 0 && g_DestH > 0 && x>=g_DestX && x<g_DestX+g_DestW && y>=g_DestY && y<g_DestY+g_DestH){ gupt::shared::MouseEvent me={(float)(x-g_DestX)/g_DestW, (float)(y-g_DestY)/g_DestH, 255, (bool)(wp&MK_LBUTTON), 0}; PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::MouseEvent,me)); } break; }
    case WM_CLIPBOARDUPDATE: { if(g_IsConnected && OpenClipboard(hWnd)){ HANDLE h=GetClipboardData(CF_UNICODETEXT); if(h){ wchar_t* w=(wchar_t*)GlobalLock(h); if(w){ int n=WideCharToMultiByte(CP_UTF8,0,w,-1,0,0,0,0); if(n>1){ std::string s(n-1,'\0'); WideCharToMultiByte(CP_UTF8,0,w,-1,&s[0],n,0,0); if(g_ClipboardSyncEnabled && s!=g_clientLastFromHost && s!=g_clientLastSent){ g_clientLastSent=s; PushEv(gupt::shared::SerializeClipboardText(s)); } } GlobalUnlock(h); } } CloseClipboard(); } break; }
    case WM_SIZE: { g_WinW=LOWORD(lp); g_WinH=HIWORD(lp); g_SidebarX=g_SidebarOpen?g_WinW-260:g_WinW; if(g_BackDC){ DeleteDC(g_BackDC); g_BackDC=NULL; } if(g_BackBmp){ DeleteObject(g_BackBmp); g_BackBmp=NULL; } InvalidateRect(hWnd, NULL, TRUE); break; }
    case WM_CLOSE: PostQuitMessage(0); break;
    default: return DefWindowProcA(hWnd,msg,wp,lp);
    } return 0;
}

LRESULT CALLBACK KbdHookProc(int code, WPARAM wp, LPARAM lp) { if(code == HC_ACTION && g_IsFullscreen && g_IsConnected) { KBDLLHOOKSTRUCT* hs = (KBDLLHOOKSTRUCT*)lp; bool sysKey = (hs->vkCode == VK_TAB && (hs->flags & LLKHF_ALTDOWN)) || (hs->vkCode == VK_LWIN) || (hs->vkCode == VK_RWIN) || (hs->vkCode == VK_ESCAPE && (GetKeyState(VK_CONTROL)&0x8000)); if(sysKey || (GetKeyState(VK_LWIN)&0x8000) || (GetKeyState(VK_RWIN)&0x8000)) { gupt::shared::KeyboardEvent ke = {(uint16_t)hs->vkCode, (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN)}; PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::KeyboardEvent, ke)); return 1; } } return CallNextHookEx(g_hKbdHook, code, wp, lp); }

static void RunClientMode(HINSTANCE hInst) {
    std::thread(PowerKeepAwakeLoop).detach();

    WNDCLASSEXA wc={sizeof(WNDCLASSEXA)}; wc.lpfnWndProc=ClientWndProc; wc.hInstance=hInst; wc.hIcon=(HICON)LoadImageA(hInst,MAKEINTRESOURCEA(101),IMAGE_ICON,32,32,0); wc.lpszClassName="GuptC"; wc.hCursor=LoadCursor(NULL,IDC_ARROW); RegisterClassExA(&wc);
    HWND hWnd=CreateWindowExA(WS_EX_APPWINDOW,"GuptC","Gupt Remote Desktop",WS_OVERLAPPEDWINDOW|WS_VISIBLE,CW_USEDEFAULT,CW_USEDEFAULT,1280,720,NULL,NULL,hInst,NULL);
    AddClipboardFormatListener(hWnd); SetTimer(hWnd,4,16,0);
    g_hKbdHook = SetWindowsHookEx(WH_KEYBOARD_LL, KbdHookProc, hInst, 0);
    g_Client.SetMessageCallback([hWnd](gupt::shared::MessageType t,const std::vector<uint8_t>& p){
        if(t==gupt::shared::MessageType::ConnectResponse && p.size() >= sizeof(gupt::shared::ConnectResponse)){
            auto res = reinterpret_cast<const gupt::shared::ConnectResponse*>(p.data());
            g_IsConnected = res->accepted;
            SetWindowTextA(hWnd, res->accepted ? "Gupt - Connected (LAN)" : "Gupt - Connection denied");
        } else if(t==gupt::shared::MessageType::Disconnect) {
            g_IsConnected = false;
            SetWindowTextA(hWnd, "Gupt - Disconnected");
        } else if(t==gupt::shared::MessageType::FrameData)ProcessFrame(p,hWnd); else if(t==gupt::shared::MessageType::ClipboardText){ std::string s((char*)p.data(),p.size()); g_clientLastFromHost=s; int wn=MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,0,0); if(wn>0){ HGLOBAL m=GlobalAlloc(GMEM_MOVEABLE,wn*sizeof(wchar_t)); wchar_t* d=(wchar_t*)GlobalLock(m); MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,d,wn); GlobalUnlock(m); if(OpenClipboard(NULL)){EmptyClipboard();SetClipboardData(CF_UNICODETEXT,m);CloseClipboard();} } } });
    
    // Independent Sovereign Heartbeat Thread
    std::thread([](){ while(true){ if(g_IsConnected){ PushEv({0}); } Sleep(2000); } }).detach();

    g_RecThread = std::thread(RecordingLoop);

    SetTimer(hWnd,2,100,0); MSG m; while(GetMessage(&m,0,0,0)){TranslateMessage(&m);DispatchMessage(&m);}

    // Finalise any recording in progress so the MP4 is playable.
    g_RecQuit = true; if(g_RecThread.joinable()) g_RecThread.join();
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
    CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_WICFactory));
    WNDCLASSEXA wc={sizeof(WNDCLASSEXA)}; wc.lpfnWndProc=LauncherWndProc; wc.hInstance=h; wc.hIcon=(HICON)LoadImageA(h,MAKEINTRESOURCEA(101),IMAGE_ICON,32,32,0); wc.lpszClassName="GuptL"; wc.hbrBackground=CreateSolidBrush(CLR_BG); wc.hCursor=LoadCursor(0,IDC_ARROW); RegisterClassExA(&wc);
    DWORD style = WS_SYSMENU|WS_CAPTION|WS_MINIMIZEBOX|WS_VISIBLE; RECT wr = {0, 0, 380, 380}; AdjustWindowRectEx(&wr, style, FALSE, 0);
    HWND hW=CreateWindowExA(WS_EX_APPWINDOW,"GuptL","Gupt Remote Desktop",style,CW_USEDEFAULT,CW_USEDEFAULT,wr.right-wr.left,wr.bottom-wr.top,0,0,h,0);
    ShowWindow(g_hEditIp,SW_HIDE); MSG m; while(GetMessage(&m,0,0,0)){TranslateMessage(&m);DispatchMessage(&m);}
    if(!g_Launched) return 0;
    if(g_LaunchAsHost) RunHostMode(); else RunClientMode(h);
    return 0;
}
