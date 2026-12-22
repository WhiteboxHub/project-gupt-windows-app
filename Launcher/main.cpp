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
#include <cstdio>
#include <shellapi.h>
#include <shlobj.h>
#include "Shared/Protocol.h"
#include "Core/Network/TcpNetwork.h"
#include "Core/Input/InputInjector.h"
#include "Core/Capture/ScreenCapturer.h"
#include "Core/Capture/ScreenshotService.h"
#include "Core/IPC/NamedPipeBridge.h"
#include "Core/Lifecycle/BackendProcessManager.h"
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
    std::atomic<bool> connected{false};
    std::mutex mtx;
    bool Open(std::string host, int port, std::string path, bool secure) {
        Close();
        hSession = WinHttpOpen(L"Gupt/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if(!hSession) return false;
        WinHttpSetTimeouts(hSession, 5000, 5000, 5000, 15000);
        std::wstring wHost(host.begin(), host.end());
        hConnect = WinHttpConnect(hSession, wHost.c_str(), port, 0);
        if(!hConnect) { Close(); return false; }
        DWORD flags = secure ? WINHTTP_FLAG_SECURE : 0;
        std::wstring wPath(path.begin(), path.end());
        hRequest = WinHttpOpenRequest(hConnect, L"GET", wPath.c_str(), NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if(!hRequest) { Close(); return false; }
        WinHttpSetOption(hRequest, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, NULL, 0);
        if (WinHttpSendRequest(hRequest, NULL, 0, NULL, 0, 0, 0) && WinHttpReceiveResponse(hRequest, NULL)) {
            hWS = WinHttpWebSocketCompleteUpgrade(hRequest, NULL);
            WinHttpCloseHandle(hRequest); hRequest = NULL;
            if(hWS) { connected.store(true); return true; }
        }
        Close();
        return false;
    }
    void Close() {
        connected.store(false);
        HINTERNET ws = NULL, req = NULL, conn = NULL, sess = NULL;
        {
            std::lock_guard<std::mutex> lk(mtx);
            ws = hWS; hWS = NULL;
            req = hRequest; hRequest = NULL;
            conn = hConnect; hConnect = NULL;
            sess = hSession; hSession = NULL;
        }
        if(req) WinHttpCloseHandle(req);
        if(ws) { WinHttpWebSocketClose(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0); WinHttpCloseHandle(ws); }
        if(conn) WinHttpCloseHandle(conn);
        if(sess) WinHttpCloseHandle(sess);
    }
    bool Send(const void* data, uint32_t len) { 
        if(!connected.load()) return false;
        std::lock_guard<std::mutex> lk(mtx);
        if(!hWS || !connected.load()) return false;
        DWORD r = WinHttpWebSocketSend(hWS, WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE, (void*)data, len);
        if(r != 0) connected.store(false);
        return r == 0;
    }
    std::vector<uint8_t> Recv() {
        HINTERNET ws = NULL;
        {
            std::lock_guard<std::mutex> lk(mtx);
            if(!connected.load() || !hWS) return {};
            ws = hWS;
        }
        std::vector<uint8_t> buf, frag(64*1024);
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type; DWORD read = 0;
        do { 
            DWORD r = WinHttpWebSocketReceive(ws, frag.data(), (DWORD)frag.size(), &read, &type);
            if(r != 0) { connected.store(false); return {}; }
            buf.insert(buf.end(), frag.begin(), frag.begin()+read);
            if(buf.size() > 32 * 1024 * 1024) { connected.store(false); return {}; }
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

static std::atomic<bool> g_RecEnabled{false}, g_RecActive{false}, g_RecQuit{false};
static std::atomic<uint64_t> g_FrameSeq{0}, g_RecStartTick{0};
static std::mutex g_RecMtx;
static std::string g_RecError;
static std::thread g_RecThread;
static RECT g_RecToggleRect = {0,0,0,0}, g_RecAudioRect = {0,0,0,0};
static std::atomic<int> g_RecAudioMode{3};
static std::atomic<bool> g_RecHasAudio{false};
static std::string g_RecAudioNote;

// Unified AI Assistant Panel Layout & Embedded Child State (Phase 2 & 3)
static const UINT WM_APP_AI_PANEL_READY = WM_APP + 101;
static const UINT WM_APP_BACKEND_READY = WM_APP + 102;
static const UINT WM_APP_BACKEND_STATUS = WM_APP + 103;
static const UINT WM_APP_SET_TITLE = WM_APP + 104;
static const UINT WM_APP_AI_FOCUSED = WM_APP + 105;
static const UINT WM_APP_CHILD_BACKEND_RECONNECTED = WM_APP + 102; // Sent to g_AiChildHwnd
static const UINT WM_APP_CHILD_CLEAR_FOCUS = WM_APP + 103;         // Sent to g_AiChildHwnd
static const int kSplitterWidth = 12;
static const int kMinViewerWidth = 320;
static const int kMinAiPanelWidth = 300;
static int g_AiPanelWidth = 440;
static bool g_AiPanelVisible = true;
static bool g_EnableAiPanel = true;
static bool g_SplitterDragging = false;
static bool g_ViewerFocused = false;
static bool g_RemoteLeftDown = false;
static bool g_RemoteRightDown = false;
static std::vector<uint16_t> g_PressedRemoteKeys;
static HWND g_ClientMainHwnd = NULL;
static HWND g_AiChildHwnd = NULL;
static HANDLE g_AiChildProcess = NULL;
static RECT g_AiToggleBtnRect = {0,0,0,0};
static HINSTANCE g_ClientHInst = NULL;
static std::atomic<bool> g_FrameDirty{true};
static int g_LastChildX = -1, g_LastChildW = -1, g_LastChildH = -1;
static bool g_LastChildVisible = true;
static std::mutex g_TitleMtx;
static std::string g_PendingTitle;
static gupt::core::lifecycle::BackendProcessManager* g_BackendMgr = nullptr;
static std::mutex g_BackendUiMtx;
static gupt::core::lifecycle::BackendState g_BackendUiState = gupt::core::lifecycle::BackendState::Stopped;
static std::string g_BackendUiText = "Starting AI backend...";

static void PostWindowTitle(HWND hWnd, const std::string& title) {
    if (!hWnd || !IsWindow(hWnd)) return;
    {
        std::lock_guard<std::mutex> lk(g_TitleMtx);
        g_PendingTitle = title;
    }
    PostMessageA(hWnd, WM_APP_SET_TITLE, 0, 0);
}

static int GetViewerWidth() {
    if (g_WinW <= 0) return 800;
    if (!g_EnableAiPanel) return g_WinW;
    if (!g_AiPanelVisible) {
        return (std::max)(160, g_WinW - kSplitterWidth);
    }
    int maxPanelW = (std::max)(kMinAiPanelWidth, g_WinW - kMinViewerWidth - kSplitterWidth);
    int panelW = (std::min)(maxPanelW, (std::max)(kMinAiPanelWidth, g_AiPanelWidth));
    int viewerW = g_WinW - panelW - kSplitterWidth;
    if (viewerW < 160) {
        viewerW = (std::max)(160, g_WinW / 2);
    }
    return viewerW;
}

static void LayoutAiPanel(HWND hWnd, bool force = false) {
    int vw = GetViewerWidth();
    g_SidebarX = g_SidebarOpen ? (std::max)(0, vw - 260) : vw;
    if (!g_AiChildHwnd || !IsWindow(g_AiChildHwnd)) return;
    if (!g_EnableAiPanel || !g_AiPanelVisible) {
        if (force || g_LastChildVisible) {
            g_LastChildVisible = false;
            ShowWindowAsync(g_AiChildHwnd, SW_HIDE);
        }
        return;
    }
    int panelX = vw + kSplitterWidth;
    int panelW = (std::max)(160, g_WinW - panelX);
    int panelH = (std::max)(1, g_WinH);
    if (!g_LastChildVisible || force) {
        g_LastChildVisible = true;
        ShowWindowAsync(g_AiChildHwnd, SW_SHOWNOACTIVATE);
    }
    if (force || panelX != g_LastChildX || panelW != g_LastChildW || panelH != g_LastChildH) {
        g_LastChildX = panelX;
        g_LastChildW = panelW;
        g_LastChildH = panelH;
        SetWindowPos(
            g_AiChildHwnd,
            NULL,
            panelX,
            0,
            panelW,
            panelH,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS
        );
    }
}

static void PushEv(std::vector<uint8_t> m);

static void ReleasePressedRemoteInputs() {
    if (g_RemoteLeftDown) {
        g_RemoteLeftDown = false;
        if (g_IsConnected) {
            PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::MouseEvent, gupt::shared::MouseEvent{0.5f, 0.5f, 0, false, 0}));
        }
    }
    if (g_RemoteRightDown) {
        g_RemoteRightDown = false;
        if (g_IsConnected) {
            PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::MouseEvent, gupt::shared::MouseEvent{0.5f, 0.5f, 1, false, 0}));
        }
    }
    if (!g_PressedRemoteKeys.empty()) {
        for (uint16_t vk : g_PressedRemoteKeys) {
            if (g_IsConnected) {
                gupt::shared::KeyboardEvent ke = {vk, false};
                PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::KeyboardEvent, ke));
            }
        }
        g_PressedRemoteKeys.clear();
    }
}

static void ClearViewerFocus(HWND hWnd) {
    g_ViewerFocused = false;
    if (!g_SplitterDragging && GetCapture() == hWnd) {
        ReleaseCapture();
    }
    ReleasePressedRemoteInputs();
}

static void FocusViewerWindow(HWND hWnd) {
    // Brief attach only for SetFocus handoff across Win32 processes, then detach immediately
    if (g_AiChildHwnd && IsWindow(g_AiChildHwnd)) {
        PostMessageW(g_AiChildHwnd, WM_APP_CHILD_CLEAR_FOCUS, 0, 0);
        DWORD curTid = GetCurrentThreadId();
        DWORD aiTid = GetWindowThreadProcessId(g_AiChildHwnd, NULL);
        if (aiTid != 0 && aiTid != curTid) {
            AttachThreadInput(curTid, aiTid, TRUE);
            SetFocus(hWnd);
            AttachThreadInput(curTid, aiTid, FALSE);
        } else {
            SetFocus(hWnd);
        }
    } else {
        SetFocus(hWnd);
    }
    g_ViewerFocused = true;
}

static bool IsAiPanelFocused(HWND hViewerWnd) {
    if (!g_AiChildHwnd || !IsWindow(g_AiChildHwnd) || !g_AiPanelVisible) return false;
    HWND fgWnd = GetForegroundWindow();
    if (fgWnd == NULL) return false;
    DWORD aiPid = 0;
    GetWindowThreadProcessId(g_AiChildHwnd, &aiPid);
    DWORD fgPid = 0;
    GetWindowThreadProcessId(fgWnd, &fgPid);
    if (fgPid != 0 && fgPid == aiPid) {
        return true; // AI dialog or QComboBox popup is active foreground window
    }
    if (fgWnd != hViewerWnd) return false;
    GUITHREADINFO fgGti{};
    fgGti.cbSize = sizeof(GUITHREADINFO);
    if (GetGUIThreadInfo(0, &fgGti) && fgGti.hwndFocus != NULL) {
        if (fgGti.hwndFocus == g_AiChildHwnd || IsChild(g_AiChildHwnd, fgGti.hwndFocus) == TRUE) {
            return true;
        }
    }
    return false;
}

static RECT ComputeRemoteImageRect(int winW, int winH, int viewerW, uint32_t frameW, uint32_t frameH) {
    RECT rc{0, 0, 0, 0};
    if (viewerW <= 0 || winW <= 0 || winH <= 0 || frameW == 0 || frameH == 0) {
        return rc;
    }
    int maxW = (std::min)(viewerW, winW);
    float ha = static_cast<float>(frameW) / static_cast<float>(frameH);
    float ca = static_cast<float>(maxW) / static_cast<float>(winH);
    int destW = 0, destH = 0, destX = 0, destY = 0;
    if (ca > ha) {
        destH = winH;
        destW = static_cast<int>(winH * ha);
        destX = (maxW - destW) / 2;
        destY = 0;
    } else {
        destW = maxW;
        destH = static_cast<int>(maxW / ha);
        destX = 0;
        destY = (winH - destH) / 2;
    }
    if (destW <= 0 || destH <= 0) return rc;
    rc.left = (std::max)(0, destX);
    rc.top = (std::max)(0, destY);
    rc.right = (std::min)(maxW, destX + destW);
    rc.bottom = (std::min)(winH, destY + destH);
    return rc;
}

static bool IsPointInAiChildWindow(HWND hWnd, POINT clientPt) {
    if (!g_EnableAiPanel || !g_AiPanelVisible || !g_AiChildHwnd || !IsWindow(g_AiChildHwnd)) {
        return false;
    }
    RECT aiScreenRc{};
    if (GetWindowRect(g_AiChildHwnd, &aiScreenRc)) {
        POINT sp = clientPt;
        ClientToScreen(hWnd, &sp);
        if (PtInRect(&aiScreenRc, sp)) {
            return true;
        }
    }
    return false;
}

static bool IsViewerPointTarget(HWND hWnd, POINT clientPt, RECT* outDestRect) {
    if (!g_IsConnected || g_SidebarOpen || g_SplitterDragging) return false;
    int vw = GetViewerWidth();
    if (clientPt.x < 0 || clientPt.x >= vw || clientPt.y < 0 || clientPt.y >= g_WinH) return false;
    if (PtInRect(&g_TabRect, clientPt) || (g_EnableAiPanel && PtInRect(&g_AiToggleBtnRect, clientPt))) return false;
    if (IsPointInAiChildWindow(hWnd, clientPt)) return false;

    // Verify top-most HWND under cursor is actually this viewer window (never AI child or Qt popup/menu)
    POINT screenPt = clientPt;
    ClientToScreen(hWnd, &screenPt);
    HWND hit = WindowFromPoint(screenPt);
    if (hit != hWnd) return false;

    uint32_t fw = g_DrawW ? g_DrawW : g_FrameW;
    uint32_t fh = g_DrawH ? g_DrawH : g_FrameH;
    RECT dest = ComputeRemoteImageRect(g_WinW, g_WinH, vw, fw, fh);
    if (dest.right <= dest.left || dest.bottom <= dest.top) return false;
    if (!PtInRect(&dest, clientPt)) return false;
    if (outDestRect) *outDestRect = dest;
    return true;
}

static bool FileExistsA(const std::string& path) {
    DWORD attr = GetFileAttributesA(path.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

static HANDLE LaunchEmbeddedAiPanel(HWND hParentWnd) {
    RECT rc{};
    GetClientRect(hParentWnd, &rc);
    g_WinW = (std::max)(1, (int)(rc.right - rc.left));
    g_WinH = (std::max)(1, (int)(rc.bottom - rc.top));
    int vw = GetViewerWidth();
    int px = vw + kSplitterWidth;
    int pw = (std::max)(160, g_WinW - px);
    int ph = (std::max)(1, g_WinH);

    char rectArg[128];
    snprintf(rectArg, sizeof(rectArg), "%d,%d,%d,%d", px, 0, pw, ph);

    char modulePath[MAX_PATH] = {};
    GetModuleFileNameA(NULL, modulePath, MAX_PATH);
    std::string dir(modulePath);
    size_t slash = dir.find_last_of("\\/");
    if (slash != std::string::npos) dir = dir.substr(0, slash);

    std::string cmdLine;
    std::string workDir = dir;

    char envBuf[1024] = {};
    DWORD envLen = GetEnvironmentVariableA("GUPT_AI_PANEL_CMD", envBuf, sizeof(envBuf));
    if (envLen > 0 && envLen < sizeof(envBuf)) {
        char formatted[2048];
        snprintf(formatted, sizeof(formatted), "%s --no-embedded-backend --parent-hwnd 0x%p --panel-rect %s", envBuf, (void*)hParentWnd, rectArg);
        cmdLine = formatted;
    } else {
        // Probe packaged companion EXE next to Gupt.exe or workspace ai-interview-assistant/.venv
        std::string packagedExe = dir + "\\AIInterviewAssistant\\AIInterviewAssistant.exe";
        if (FileExistsA(packagedExe)) {
            char formatted[2048];
            snprintf(formatted, sizeof(formatted), "\"%s\" --no-embedded-backend --parent-hwnd 0x%p --panel-rect %s", packagedExe.c_str(), (void*)hParentWnd, rectArg);
            cmdLine = formatted;
            workDir = dir + "\\AIInterviewAssistant";
        } else {
            std::string probe = dir;
            for (int depth = 0; depth < 5; ++depth) {
                std::string candidateDir = probe + "\\ai-interview-assistant";
                std::string candidatePy = candidateDir + "\\.venv\\Scripts\\python.exe";
                if (FileExistsA(candidatePy)) {
                    char formatted[2048];
                    snprintf(
                        formatted,
                        sizeof(formatted),
                        "\"%s\" -m desktop.main --no-embedded-backend --parent-hwnd 0x%p --panel-rect %s",
                        candidatePy.c_str(),
                        (void*)hParentWnd,
                        rectArg
                    );
                    cmdLine = formatted;
                    workDir = candidateDir;
                    break;
                }
                size_t p = probe.find_last_of("\\/");
                if (p == std::string::npos) break;
                probe = probe.substr(0, p);
            }
        }
    }

    if (cmdLine.empty()) return NULL;

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<char> mutableCmd(cmdLine.begin(), cmdLine.end());
    mutableCmd.push_back('\0');
    if (!CreateProcessA(NULL, mutableCmd.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, workDir.c_str(), &si, &pi)) {
        return NULL;
    }
    CloseHandle(pi.hThread);
    if (g_BackendMgr != nullptr) {
        g_BackendMgr->AssignChildProcess(pi.hProcess);
    }
    return pi.hProcess;
}

static void PushEv(std::vector<uint8_t> m) {
    { 
        std::lock_guard<std::mutex> lk(g_EvMtx);
        if (m.size() == 1 && m[0] == 0xFF) {
            // Deduplicate pending frame ACKs so relay ACKs never flood or starve input events
            for (const auto& existing : g_EvQueue) {
                if (existing.size() == 1 && existing[0] == 0xFF) return;
            }
            g_EvQueue.insert(g_EvQueue.begin(), std::move(m));
        } else if (m.size() > 1 && m[0] == (uint8_t)gupt::shared::MessageType::MouseEvent) {
            bool replaced = false;
            for (auto& old : g_EvQueue) if (old.size() > 1 && old[0] == (uint8_t)gupt::shared::MessageType::MouseEvent) { old = std::move(m); replaced = true; break; }
            if (!replaced && g_EvQueue.size() < 64) g_EvQueue.push_back(std::move(m));
        } else if (g_EvQueue.size() < 64) {
            g_EvQueue.push_back(std::move(m));
        }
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

static HWND g_hRecBanner = NULL;
static std::atomic<uint64_t> g_RecNoticeTick{0};

static LRESULT CALLBACK RecBannerProc(HWND hw, UINT m, WPARAM w, LPARAM l) {
    switch(m) {
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(hw, &ps); RECT r; GetClientRect(hw, &r);
        HBRUSH b = CreateSolidBrush(RGB(220, 30, 45)); FillRect(dc, &r, b); DeleteObject(b);
        EndPaint(hw, &ps); return 0;
    }
    case WM_TIMER:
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
    const int bw = 18, bh = 18;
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
    std::unique_lock<std::mutex> lk(g_FrameMutex);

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
                    if(SUCCEEDED(hr)) {
                        g_FrameSeq++;
                        if(g_LatestFrame.empty() || g_FrameW != hdr->totalWidth || g_FrameH != hdr->totalHeight) { g_FrameW = hdr->totalWidth; g_FrameH = hdr->totalHeight; g_LatestFrame.assign(g_FrameW * g_FrameH * 4, 0); }
                        if((hdr->targetX + tw <= g_FrameW) && (hdr->targetY + th <= g_FrameH)) { for(uint32_t row=0; row<th; ++row) { memcpy(&g_LatestFrame[((hdr->targetY + row)*g_FrameW + hdr->targetX)*4], &pix[row*tw*4], tw*4); } }
                        g_FrameDirty.store(true);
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

static std::wstring RecordingsDir() {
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
    uint64_t seqAtStop = g_FrameSeq;
    uint64_t lastNotify = 0;
    std::vector<uint8_t> snap; uint32_t sw = 0, sh = 0;
    std::vector<int16_t> abuf;
    uint64_t snapSeq = (uint64_t)-1;
    auto grabFrame = [&]() {
        if(snapSeq == g_FrameSeq.load() && !snap.empty()) return;
        std::lock_guard<std::mutex> lk(g_FrameMutex); sw = g_FrameW; sh = g_FrameH; snap = g_LatestFrame; snapSeq = g_FrameSeq.load();
    };
    auto setNote = [](const std::string& n) { std::lock_guard<std::mutex> lk(g_RecMtx); g_RecAudioNote = n; };
    auto pumpAudio = [&]() {
        if(!g_RecHasAudio) return;
        uint64_t target = (GetTickCount64() - rec.StartTick()) * 48;
        uint64_t written = rec.AudioFrames();
        if(target <= written + 480) return;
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
                    finish(false);
                } else if(!rec.WriteFrame(snap.data(), sw, sh)) {
                    { std::lock_guard<std::mutex> lk(g_RecMtx); g_RecError = "Recording stopped: " + rec.LastError(); }
                    g_RecEnabled = false; finish(true);
                } else if(GetTickCount64() - lastNotify > 2000) { lastNotify = GetTickCount64(); NotifyHostRecording(true); }
            }
        } else if(want && g_FrameSeq > seqAtStop) {
            NotifyHostRecording(true); lastNotify = GetTickCount64();
            int mode = g_RecAudioMode;
            bool haveAudio = false; std::string note;
            if(mode != 0) { haveAudio = audio.Start((mode & 1) != 0, (mode & 2) != 0); note = audio.Notes(); }

            snapSeq = (uint64_t)-1; grabFrame();
            if(!snap.empty() && snap.size() >= (size_t)sw * sh * 4) {
                SYSTEMTIME st; GetLocalTime(&st);
                wchar_t name[64]; _snwprintf(name, 64, L"\\%04d-%02d-%02d %02d-%02d-%02d.mp4", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond); name[63] = 0;
                std::wstring path = RecordingsDir() + name;
                bool started = rec.Start(path, sw, sh, kFps, haveAudio);
                if(!started && haveAudio) {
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

LRESULT CALLBACK KbdHookProc(int code, WPARAM wp, LPARAM lp);

LRESULT CALLBACK ClientWndProc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch(msg) {
    case WM_APP_AI_PANEL_READY: {
        g_AiChildHwnd = reinterpret_cast<HWND>(wp);
        if (g_BackDC) { DeleteDC(g_BackDC); g_BackDC = NULL; }
        if (g_BackBmp) { DeleteObject(g_BackBmp); g_BackBmp = NULL; }
        LayoutAiPanel(hWnd, true);
        InvalidateRect(hWnd, NULL, TRUE);
        return 0;
    }
    case WM_APP_SET_TITLE: {
        std::string t;
        {
            std::lock_guard<std::mutex> lk(g_TitleMtx);
            t = g_PendingTitle;
        }
        SetWindowTextA(hWnd, t.c_str());
        return 0;
    }
    case WM_APP_AI_FOCUSED: {
        ClearViewerFocus(hWnd);
        return 0;
    }
    case WM_KILLFOCUS: {
        ClearViewerFocus(hWnd);
        return 0;
    }
    case WM_ACTIVATE: {
        if (LOWORD(wp) == WA_INACTIVE) {
            ClearViewerFocus(hWnd);
        }
        return 0;
    }
    case WM_CAPTURECHANGED: {
        if (reinterpret_cast<HWND>(lp) != hWnd) {
            g_SplitterDragging = false;
            ReleasePressedRemoteInputs();
        }
        return 0;
    }
    case WM_APP_BACKEND_STATUS: {
        InvalidateRect(hWnd, NULL, FALSE);
        return 0;
    }
    case WM_APP_BACKEND_READY: {
        if (!g_EnableAiPanel || !IsWindow(hWnd)) return 0;
        bool panelAlive = (g_AiChildHwnd != NULL && IsWindow(g_AiChildHwnd)) &&
                          (g_AiChildProcess == NULL || WaitForSingleObject(g_AiChildProcess, 0) != WAIT_OBJECT_0);
        if (panelAlive) {
            PostMessageW(g_AiChildHwnd, WM_APP_CHILD_BACKEND_RECONNECTED, 0, 0);
        } else {
            if (g_AiChildProcess != NULL) {
                CloseHandle(g_AiChildProcess);
                g_AiChildProcess = NULL;
            }
            g_AiChildHwnd = NULL;
            g_AiChildProcess = LaunchEmbeddedAiPanel(hWnd);
        }
        return 0;
    }
    case WM_SETCURSOR: {
        if (LOWORD(lp) == HTCLIENT && g_EnableAiPanel) {
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hWnd, &pt);
            if (PtInRect(&g_AiToggleBtnRect, pt)) {
                SetCursor(LoadCursor(NULL, IDC_HAND));
                return TRUE;
            }
            int vw = GetViewerWidth();
            if (g_AiPanelVisible && pt.x >= vw && pt.x < vw + kSplitterWidth) {
                SetCursor(LoadCursor(NULL, IDC_SIZEWE));
                return TRUE;
            }
        }
        return DefWindowProcA(hWnd, msg, wp, lp);
    }
    case WM_TIMER: {
        if(wp==4) { if (g_FrameDirty.exchange(false)) InvalidateRect(hWnd, 0, FALSE); } 
        if(wp==1){ int vw=GetViewerWidth(); int target=g_SidebarOpen?(std::max)(0, vw-260):vw; if(g_SidebarX!=target){ g_SidebarX+=(target>g_SidebarX?60:-60); if(abs(g_SidebarX-target)<60)g_SidebarX=target; InvalidateRect(hWnd,0,FALSE); } else KillTimer(hWnd,1); }
        if(wp==2){ KillTimer(hWnd,2);
            std::thread([hWnd](){
                CoInitializeEx(0, COINIT_MULTITHREADED);
                PostWindowTitle(hWnd, "Gupt - Connecting...");
                std::string session = g_HostIp;
                std::string rp="/relay?role=client&session=" + session;
                uint16_t tcpPort = 8080;
                std::string actualIp = DecodeIP(session);
                if(actualIp.empty() && session.find('.') != std::string::npos){
                    size_t colon = session.find(':');
                    if(colon != std::string::npos){
                        actualIp = session.substr(0, colon);
                        int parsedPort = atoi(session.substr(colon + 1).c_str());
                        if(parsedPort > 0 && parsedPort <= 65535) tcpPort = static_cast<uint16_t>(parsedPort);
                    } else {
                        actualIp = session;
                    }
                }
                if(actualIp.empty() || actualIp.find('.') == std::string::npos){
                    std::string j = HttpGet("/join?id=" + session);
                    size_t pos = j.find("hostIp\":\"");
                    if(pos != std::string::npos){ actualIp = j.substr(pos + 9); size_t end = actualIp.find("\""); if(end != std::string::npos) actualIp = actualIp.substr(0, end); }
                }
                while(IsWindow(hWnd)) {
                    if(!actualIp.empty() && g_Client.Connect(actualIp, tcpPort)){
                        g_UsingRelay = false;
                        PostWindowTitle(hWnd, "Gupt - Waiting for host approval (LAN)");
                        auto req = MakeConnectRequest();
                        g_Client.SendRaw(req);
                        while(IsWindow(hWnd) && g_Client.IsConnected()){Sleep(250);}
                        g_IsConnected = false;
                        PostWindowTitle(hWnd, "Gupt - Reconnecting...");
                        Sleep(1000);
                        continue;
                    }

                    if(g_Relay.Open(g_SignalingHost, g_SignalingPort, rp, g_SignalingPort==443)){
                        g_UsingRelay = true; 
                        auto req = MakeConnectRequest();
                        g_Relay.Send(req.data(), (uint32_t)req.size());
                        bool verified = false; for(int i=0; i<100 && !verified && IsWindow(hWnd); ++i){ auto d = g_Relay.Recv(); if(d.empty()){ Sleep(100); continue; } auto msgs = gupt::shared::DeserializeMessages(d); for(auto& m : msgs) if(m.first == gupt::shared::MessageType::ConnectResponse) verified = true; }
                        if(verified){
                            g_IsConnected = true; PostWindowTitle(hWnd, "Gupt - Connected (Relay)");
                            while(g_IsConnected && IsWindow(hWnd)){
                                if(g_UsingRelay && !g_Relay.connected.load()){ g_Relay.Open(g_SignalingHost, g_SignalingPort, rp, g_SignalingPort==443); if(!g_Relay.connected.load()){ Sleep(2000); continue; } }
                                auto d = g_Relay.Recv(); if(d.empty()){ Sleep(5); continue; }
                                auto msgs = gupt::shared::DeserializeMessages(d);
                                int lastVid = -1; for(int i=(int)msgs.size()-1; i>=0; --i) if(msgs[i].first == gupt::shared::MessageType::FrameData) { lastVid = i; break; }
                                for(int i=0; i<(int)msgs.size(); ++i){ if(i == lastVid) { ProcessFrame(msgs[i].second, hWnd); PushEv({0xFF}); } else if(msgs[i].first == gupt::shared::MessageType::ClipboardText){ auto& p = msgs[i].second; std::string s((char*)p.data(),p.size()); g_clientLastFromHost=s; int wn=MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,0,0); if(wn>0){ HGLOBAL m=GlobalAlloc(GMEM_MOVEABLE,wn*sizeof(wchar_t)); wchar_t* d=(wchar_t*)GlobalLock(m); MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,d,wn); GlobalUnlock(m); if(OpenClipboard(NULL)){EmptyClipboard();SetClipboardData(CF_UNICODETEXT,m);CloseClipboard();} } } }
                            }
                            g_IsConnected = false;
                        } else { PostWindowTitle(hWnd, "Gupt - Handshake failed, retrying..."); g_Relay.Close(); Sleep(2000); }
                    } else { PostWindowTitle(hWnd, "Gupt - Connection failed, retrying..."); Sleep(2000); }
                }
            }).detach();
        } break;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC hdc=BeginPaint(hWnd,&ps);
        int vw = GetViewerWidth();
        bool hasChildWindow = (g_AiChildHwnd != NULL && IsWindow(g_AiChildHwnd) && g_AiPanelVisible);
        int paintW = (g_EnableAiPanel && hasChildWindow) ? (std::min)(g_WinW, vw + kSplitterWidth) : g_WinW;
        if(paintW < 1) paintW = 1;
        if(g_WinH < 1) g_WinH = 1;
        if(!g_BackDC || !g_BackBmp){ g_BackDC=CreateCompatibleDC(hdc); g_BackBmp=CreateCompatibleBitmap(hdc,paintW,g_WinH); SelectObject(g_BackDC,g_BackBmp); }
        HBRUSH hb=CreateSolidBrush(CLR_BG); RECT wr={0,0,paintW,g_WinH}; FillRect(g_BackDC,&wr,hb); DeleteObject(hb);
        { std::unique_lock<std::mutex> lk(g_FrameMutex, std::defer_lock); if(lk.try_lock()){ if(!g_LatestFrame.empty()){ if(g_DrawingFrame.size() != g_LatestFrame.size()) g_DrawingFrame.resize(g_LatestFrame.size()); memcpy(g_DrawingFrame.data(), g_LatestFrame.data(), g_LatestFrame.size()); g_DrawW = g_FrameW; g_DrawH = g_FrameH; } } }
        if(!g_DrawingFrame.empty()){
            RECT dest = ComputeRemoteImageRect(g_WinW, g_WinH, vw, g_DrawW, g_DrawH);
            g_DestX = dest.left;
            g_DestY = dest.top;
            g_DestW = (std::max)(0L, dest.right - dest.left);
            g_DestH = (std::max)(0L, dest.bottom - dest.top);
            if (g_DestW > 0 && g_DestH > 0) {
                SetStretchBltMode(g_BackDC, HALFTONE); SetBrushOrgEx(g_BackDC, 0, 0, NULL);
                BITMAPINFO bmi = {0}; bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bmi.bmiHeader.biWidth = (int)g_DrawW;
                bmi.bmiHeader.biHeight = -(int)g_DrawH; bmi.bmiHeader.biPlanes = 1; bmi.bmiHeader.biBitCount = 32; bmi.bmiHeader.biCompression = BI_RGB;
                StretchDIBits(g_BackDC,g_DestX,g_DestY,g_DestW,g_DestH,0,0,g_DrawW,g_DrawH,g_DrawingFrame.data(),&bmi,DIB_RGB_COLORS,SRCCOPY);
            }
        } else { g_DestX = 0; g_DestY = 0; g_DestW = 0; g_DestH = 0; SetTextColor(g_BackDC, CLR_SUBTEXT); SetBkMode(g_BackDC, TRANSPARENT); RECT tr={0,0,vw,g_WinH}; DrawTextA(g_BackDC, g_IsConnected ? "Synchronizing..." : "Connecting...", -1, &tr, DT_CENTER|DT_VCENTER|DT_SINGLELINE); }
        if(g_SidebarX<vw){ RECT sr={g_SidebarX,0,vw,g_WinH}; DrawRoundedRect(g_BackDC,sr,0,CLR_CARD,CLR_BORDER,1); g_CloseBtnRect={g_SidebarX+20,80,vw-20,130}; DrawRoundedRect(g_BackDC,g_CloseBtnRect,8,CLR_ACCENT,CLR_BORDER,1); DrawTextA(g_BackDC,"Disconnect",-1,&g_CloseBtnRect,DT_CENTER|DT_VCENTER|DT_SINGLELINE); g_FullscreenBtnRect={g_SidebarX+20,150,vw-20,200}; DrawRoundedRect(g_BackDC,g_FullscreenBtnRect,8,CLR_BG,CLR_BORDER,1); DrawTextA(g_BackDC,g_IsFullscreen?"Exit Fullscreen":"Fullscreen",-1,&g_FullscreenBtnRect,DT_CENTER|DT_VCENTER|DT_SINGLELINE); RECT cr={g_SidebarX+20,220,vw-20,270}; DrawRoundedRect(g_BackDC,cr,8,g_ClipboardSyncEnabled?RGB(50,180,50):CLR_BG,CLR_BORDER,1); DrawTextA(g_BackDC,g_ClipboardSyncEnabled?"Sync Clipboard: ON":"Sync Clipboard: OFF",-1,&cr,DT_CENTER|DT_VCENTER|DT_SINGLELINE); }
        g_TabRect={g_SidebarX-30,g_WinH/2-40,g_SidebarX,g_WinH/2+40}; DrawRoundedRect(g_BackDC,g_TabRect,8,CLR_CARD,CLR_BORDER,1); SetTextColor(g_BackDC,CLR_SUBTEXT); DrawTextA(g_BackDC,g_SidebarOpen?">":"<",-1,&g_TabRect,DT_CENTER|DT_VCENTER|DT_SINGLELINE);
        if (g_EnableAiPanel) {
            RECT splitRect = {vw, 0, vw + kSplitterWidth, g_WinH};
            HBRUSH sb = CreateSolidBrush(RGB(30, 35, 48));
            FillRect(g_BackDC, &splitRect, sb);
            DeleteObject(sb);
            g_AiToggleBtnRect = {vw + 1, 18, vw + kSplitterWidth - 1, 82};
            DrawRoundedRect(g_BackDC, g_AiToggleBtnRect, 4, CLR_CARD, CLR_BORDER, 1);
            SetTextColor(g_BackDC, CLR_TEXT);
            SetBkMode(g_BackDC, TRANSPARENT);
            DrawTextA(g_BackDC, g_AiPanelVisible ? ">" : "<", -1, &g_AiToggleBtnRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            if (g_AiPanelVisible) {
                RECT grip = {vw + 4, g_WinH / 2 - 22, vw + kSplitterWidth - 4, g_WinH / 2 + 22};
                HBRUSH gb = CreateSolidBrush(RGB(90, 102, 125));
                FillRect(g_BackDC, &grip, gb);
                DeleteObject(gb);
                if (!hasChildWindow && paintW > vw + kSplitterWidth) {
                    RECT panelRc = {vw + kSplitterWidth, 0, paintW, g_WinH};
                    HBRUSH pb = CreateSolidBrush(RGB(11, 17, 32));
                    FillRect(g_BackDC, &panelRc, pb);
                    DeleteObject(pb);
                    std::string statusMsg;
                    gupt::core::lifecycle::BackendState bState;
                    {
                        std::lock_guard<std::mutex> lk(g_BackendUiMtx);
                        statusMsg = g_BackendUiText;
                        bState = g_BackendUiState;
                    }
                    SetBkMode(g_BackDC, TRANSPARENT);
                    SetTextColor(g_BackDC, bState == gupt::core::lifecycle::BackendState::Failed ? RGB(248, 113, 113) : CLR_SUBTEXT);
                    RECT msgRc = {vw + kSplitterWidth + 16, 0, paintW - 16, g_WinH};
                    DrawTextA(g_BackDC, statusMsg.c_str(), -1, &msgRc, DT_CENTER | DT_VCENTER | DT_WORDBREAK);
                }
            }
        }
        BitBlt(hdc,0,0,paintW,g_WinH,g_BackDC,0,0,SRCCOPY); EndPaint(hWnd,&ps); break;
    }
    case WM_ERASEBKGND: return 1;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: {
        if (IsAiPanelFocused(hWnd) || !g_ViewerFocused || GetForegroundWindow() != hWnd) {
            return DefWindowProcA(hWnd, msg, wp, lp);
        }
        if(wp==VK_F11 && (msg==WM_KEYDOWN||msg==WM_SYSKEYDOWN)){
            g_IsFullscreen=!g_IsFullscreen;
            if(g_IsFullscreen){
                GetWindowRect(hWnd,&g_SavedRect);
                SetWindowLongPtrA(hWnd,GWL_STYLE,WS_POPUP|WS_CLIPCHILDREN|WS_VISIBLE);
                SetWindowPos(hWnd,HWND_TOPMOST,0,0,GetSystemMetrics(SM_CXSCREEN),GetSystemMetrics(SM_CYSCREEN),SWP_FRAMECHANGED);
                if (!g_hKbdHook && g_ClientHInst) {
                    g_hKbdHook = SetWindowsHookEx(WH_KEYBOARD_LL, KbdHookProc, g_ClientHInst, 0);
                }
            } else {
                if (g_hKbdHook) { UnhookWindowsHookEx(g_hKbdHook); g_hKbdHook = NULL; }
                SetWindowLongPtrA(hWnd,GWL_STYLE,WS_OVERLAPPEDWINDOW|WS_CLIPCHILDREN|WS_VISIBLE);
                SetWindowPos(hWnd,HWND_NOTOPMOST,g_SavedRect.left,g_SavedRect.top,g_SavedRect.right-g_SavedRect.left,g_SavedRect.bottom-g_SavedRect.top,SWP_FRAMECHANGED);
            }
            InvalidateRect(hWnd, NULL, TRUE);
            return 0;
        }
        if(g_IsConnected && !g_SidebarOpen){
            uint16_t vk = static_cast<uint16_t>(wp);
            bool isDown = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
            if (isDown) {
                if (std::find(g_PressedRemoteKeys.begin(), g_PressedRemoteKeys.end(), vk) == g_PressedRemoteKeys.end() &&
                    g_PressedRemoteKeys.size() < 32) {
                    g_PressedRemoteKeys.push_back(vk);
                }
            } else {
                g_PressedRemoteKeys.erase(
                    std::remove(g_PressedRemoteKeys.begin(), g_PressedRemoteKeys.end(), vk),
                    g_PressedRemoteKeys.end()
                );
            }
            gupt::shared::KeyboardEvent ke = {vk, isDown};
            PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::KeyboardEvent, ke));
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
        ScreenToClient(hWnd, &pt);
        RECT dest{};
        if (!g_ViewerFocused || IsAiPanelFocused(hWnd) || !IsViewerPointTarget(hWnd, pt, &dest)) {
            return DefWindowProcA(hWnd, msg, wp, lp);
        }
        float dw = static_cast<float>(dest.right - dest.left);
        float dh = static_cast<float>(dest.bottom - dest.top);
        float nx = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>(pt.x - dest.left) / dw));
        float ny = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>(pt.y - dest.top) / dh));
        gupt::shared::MouseEvent me = {nx, ny, 255, false, static_cast<int16_t>(GET_WHEEL_DELTA_WPARAM(wp))};
        PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::MouseEvent, me));
        return 0;
    }
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_LBUTTONUP: case WM_RBUTTONUP: {
        POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
        int vw = GetViewerWidth();
        if (msg == WM_LBUTTONUP && g_SplitterDragging) {
            g_SplitterDragging = false;
            ReleaseCapture();
            return 0;
        }
        if (g_EnableAiPanel && msg == WM_LBUTTONDOWN) {
            if (PtInRect(&g_AiToggleBtnRect, pt)) {
                ClearViewerFocus(hWnd);
                g_AiPanelVisible = !g_AiPanelVisible;
                if (g_BackDC) { DeleteDC(g_BackDC); g_BackDC = NULL; }
                if (g_BackBmp) { DeleteObject(g_BackBmp); g_BackBmp = NULL; }
                LayoutAiPanel(hWnd);
                InvalidateRect(hWnd, NULL, TRUE);
                return 0;
            }
            if (g_AiPanelVisible && pt.x >= vw && pt.x < vw + kSplitterWidth) {
                ClearViewerFocus(hWnd);
                g_SplitterDragging = true;
                SetCapture(hWnd);
                return 0;
            }
        }
        if (IsPointInAiChildWindow(hWnd, pt)) {
            ClearViewerFocus(hWnd);
            return 0;
        }
        if (PtInRect(&g_TabRect, pt)) {
            ClearViewerFocus(hWnd);
            if (msg == WM_LBUTTONDOWN) {
                g_SidebarOpen = !g_SidebarOpen;
                SetTimer(hWnd, 1, 10, 0);
            }
            return 0;
        }
        if (g_SidebarOpen) {
            ClearViewerFocus(hWnd);
            if (msg == WM_LBUTTONDOWN) {
                if (PtInRect(&g_CloseBtnRect, pt)) PostQuitMessage(0);
                if (PtInRect(&g_FullscreenBtnRect, pt)) SendMessage(hWnd, WM_KEYDOWN, VK_F11, 0);
                RECT cr = {g_SidebarX + 20, 220, vw - 20, 270};
                if (PtInRect(&cr, pt)) {
                    g_ClipboardSyncEnabled = !g_ClipboardSyncEnabled;
                    InvalidateRect(hWnd, 0, FALSE);
                }
                HandleRecordingClick(hWnd, pt);
            }
            return 0;
        }

        const bool isLeft = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP);
        const bool isDown = (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN);

        if (!isDown) {
            const bool wasActive = isLeft ? g_RemoteLeftDown : g_RemoteRightDown;
            if (!wasActive) return 0;
            if (isLeft) g_RemoteLeftDown = false; else g_RemoteRightDown = false;
            if (!g_RemoteLeftDown && !g_RemoteRightDown && !g_SplitterDragging && GetCapture() == hWnd) {
                ReleaseCapture();
            }
            uint32_t fw = g_DrawW ? g_DrawW : g_FrameW;
            uint32_t fh = g_DrawH ? g_DrawH : g_FrameH;
            RECT dest = ComputeRemoteImageRect(g_WinW, g_WinH, vw, fw, fh);
            if (g_IsConnected && dest.right > dest.left && dest.bottom > dest.top) {
                float dw = static_cast<float>(dest.right - dest.left);
                float dh = static_cast<float>(dest.bottom - dest.top);
                float nx = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>(pt.x - dest.left) / dw));
                float ny = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>(pt.y - dest.top) / dh));
                gupt::shared::MouseEvent me = {nx, ny, static_cast<uint8_t>(isLeft ? 0 : 1), false, 0};
                PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::MouseEvent, me));
            }
            return 0;
        }

        RECT dest{};
        if (!IsViewerPointTarget(hWnd, pt, &dest)) {
            ClearViewerFocus(hWnd);
            return 0;
        }

        FocusViewerWindow(hWnd);
        if (isLeft) g_RemoteLeftDown = true; else g_RemoteRightDown = true;
        SetCapture(hWnd);
        float dw = static_cast<float>(dest.right - dest.left);
        float dh = static_cast<float>(dest.bottom - dest.top);
        float nx = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>(pt.x - dest.left) / dw));
        float ny = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>(pt.y - dest.top) / dh));
        gupt::shared::MouseEvent me = {nx, ny, static_cast<uint8_t>(isLeft ? 0 : 1), true, 0};
        PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::MouseEvent, me));
        return 0;
    }
    case WM_MOUSEMOVE: {
        int x = static_cast<short>(LOWORD(lp)), y = static_cast<short>(HIWORD(lp));
        if (g_SplitterDragging) {
            int maxPanelW = (std::max)(kMinAiPanelWidth, g_WinW - kMinViewerWidth - kSplitterWidth);
            int proposed = g_WinW - x - (kSplitterWidth / 2);
            g_AiPanelWidth = (std::min)(maxPanelW, (std::max)(kMinAiPanelWidth, proposed));
            if (g_BackDC) { DeleteDC(g_BackDC); g_BackDC = NULL; }
            if (g_BackBmp) { DeleteObject(g_BackBmp); g_BackBmp = NULL; }
            LayoutAiPanel(hWnd);
            InvalidateRect(hWnd, NULL, FALSE);
            return 0;
        }
        static uint64_t lastMove = 0; uint64_t now = GetTickCount64(); if(now - lastMove < 4) break; lastMove = now;
        POINT pt{x, y};
        int vw = GetViewerWidth();
        if (IsPointInAiChildWindow(hWnd, pt)) break;
        if (g_RemoteLeftDown || g_RemoteRightDown) {
            // While dragging inside viewer, clamp move within rendered remote image if pointer stays on viewer side
            uint32_t fw = g_DrawW ? g_DrawW : g_FrameW;
            uint32_t fh = g_DrawH ? g_DrawH : g_FrameH;
            RECT dest = ComputeRemoteImageRect(g_WinW, g_WinH, vw, fw, fh);
            if (g_IsConnected && !g_SidebarOpen && x >= 0 && x < vw && dest.right > dest.left && dest.bottom > dest.top) {
                float dw = static_cast<float>(dest.right - dest.left);
                float dh = static_cast<float>(dest.bottom - dest.top);
                float nx = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>(x - dest.left) / dw));
                float ny = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>(y - dest.top) / dh));
                gupt::shared::MouseEvent me = {nx, ny, 255, g_RemoteLeftDown, 0};
                PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::MouseEvent, me));
            }
            break;
        }
        RECT dest{};
        if (!g_ViewerFocused || IsAiPanelFocused(hWnd) || !IsViewerPointTarget(hWnd, pt, &dest)) break;
        float dw = static_cast<float>(dest.right - dest.left);
        float dh = static_cast<float>(dest.bottom - dest.top);
        float nx = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>(pt.x - dest.left) / dw));
        float ny = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>(pt.y - dest.top) / dh));
        gupt::shared::MouseEvent me = {nx, ny, 255, false, 0};
        PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::MouseEvent, me));
        break;
    }
    case WM_CLIPBOARDUPDATE: { if(g_IsConnected && OpenClipboard(hWnd)){ HANDLE h=GetClipboardData(CF_UNICODETEXT); if(h){ wchar_t* w=(wchar_t*)GlobalLock(h); if(w){ int n=WideCharToMultiByte(CP_UTF8,0,w,-1,0,0,0,0); if(n>1){ std::string s(n-1,'\0'); WideCharToMultiByte(CP_UTF8,0,w,-1,&s[0],n,0,0); if(g_ClipboardSyncEnabled && s!=g_clientLastFromHost && s!=g_clientLastSent){ g_clientLastSent=s; PushEv(gupt::shared::SerializeClipboardText(s)); } } GlobalUnlock(h); } } CloseClipboard(); } break; }
    case WM_SIZE: { g_WinW=LOWORD(lp); g_WinH=HIWORD(lp); if(g_BackDC){ DeleteDC(g_BackDC); g_BackDC=NULL; } if(g_BackBmp){ DeleteObject(g_BackBmp); g_BackBmp=NULL; } LayoutAiPanel(hWnd); InvalidateRect(hWnd, NULL, TRUE); break; }
    case WM_DPICHANGED: {
        UINT newDpi = HIWORD(wp);
        if (newDpi > 0) {
            g_AiPanelWidth = MulDiv(440, static_cast<int>(newDpi), 96);
        }
        RECT* prc = reinterpret_cast<RECT*>(lp);
        if (prc) {
            SetWindowPos(hWnd, NULL, prc->left, prc->top, prc->right - prc->left, prc->bottom - prc->top, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        LayoutAiPanel(hWnd);
        InvalidateRect(hWnd, NULL, TRUE);
        return 0;
    }
    case WM_CLOSE: PostQuitMessage(0); break;
    default: return DefWindowProcA(hWnd,msg,wp,lp);
    } return 0;
}

LRESULT CALLBACK KbdHookProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && g_IsFullscreen && g_IsConnected && g_ViewerFocused && !IsAiPanelFocused(g_ClientMainHwnd)) {
        KBDLLHOOKSTRUCT* hs = (KBDLLHOOKSTRUCT*)lp;
        bool sysKey = (hs->vkCode == VK_TAB && (hs->flags & LLKHF_ALTDOWN)) || (hs->vkCode == VK_LWIN) || (hs->vkCode == VK_RWIN) || (hs->vkCode == VK_ESCAPE && (GetKeyState(VK_CONTROL)&0x8000));
        if(sysKey || (GetKeyState(VK_LWIN)&0x8000) || (GetKeyState(VK_RWIN)&0x8000)) {
            gupt::shared::KeyboardEvent ke = {(uint16_t)hs->vkCode, (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN)};
            PushEv(gupt::shared::SerializeMessage(gupt::shared::MessageType::KeyboardEvent, ke));
            return 1;
        }
    }
    return CallNextHookEx(g_hKbdHook, code, wp, lp);
}

static void RunClientMode(HINSTANCE hInst) {
    std::thread(PowerKeepAwakeLoop).detach();

    RECT workRc{0, 0, 1360, 760};
    SystemParametersInfoA(SPI_GETWORKAREA, 0, &workRc, 0);
    int workW = workRc.right - workRc.left;
    int workH = workRc.bottom - workRc.top;
    int initW = (std::min)(1360, (std::max)(820, workW - 32));
    int initH = (std::min)(760, (std::max)(560, workH - 24));
    int initX = workRc.left + (workW - initW) / 2;
    int initY = workRc.top + (workH - initH) / 2;

    WNDCLASSEXA wc={sizeof(WNDCLASSEXA)}; wc.lpfnWndProc=ClientWndProc; wc.hInstance=hInst; wc.hIcon=(HICON)LoadImageA(hInst,MAKEINTRESOURCEA(101),IMAGE_ICON,32,32,0); wc.lpszClassName="GuptC"; wc.hCursor=LoadCursor(NULL,IDC_ARROW); RegisterClassExA(&wc);
    HWND hWnd=CreateWindowExA(WS_EX_APPWINDOW | WS_EX_CONTROLPARENT,"GuptC","Gupt Remote Desktop",WS_OVERLAPPEDWINDOW|WS_CLIPCHILDREN|WS_VISIBLE,initX,initY,initW,initH,NULL,NULL,hInst,NULL);
    g_ClientMainHwnd = hWnd;
    g_ClientHInst = hInst;
    UINT winDpi = GetDpiForWindow(hWnd);
    if (winDpi > 0) {
        g_AiPanelWidth = MulDiv(440, static_cast<int>(winDpi), 96);
    }
    AddClipboardFormatListener(hWnd); SetTimer(hWnd,4,33,0);
    g_Client.SetMessageCallback([hWnd](gupt::shared::MessageType t,const std::vector<uint8_t>& p){
        if(t==gupt::shared::MessageType::ConnectResponse && p.size() >= sizeof(gupt::shared::ConnectResponse)){
            auto res = reinterpret_cast<const gupt::shared::ConnectResponse*>(p.data());
            g_IsConnected = res->accepted;
            PostWindowTitle(hWnd, res->accepted ? "Gupt - Connected (LAN)" : "Gupt - Connection denied");
        } else if(t==gupt::shared::MessageType::Disconnect) {
            g_IsConnected = false;
            PostWindowTitle(hWnd, "Gupt - Disconnected");
        } else if(t==gupt::shared::MessageType::FrameData)ProcessFrame(p,hWnd); else if(t==gupt::shared::MessageType::ClipboardText){ std::string s((char*)p.data(),p.size()); g_clientLastFromHost=s; int wn=MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,0,0); if(wn>0){ HGLOBAL m=GlobalAlloc(GMEM_MOVEABLE,wn*sizeof(wchar_t)); wchar_t* d=(wchar_t*)GlobalLock(m); MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,d,wn); GlobalUnlock(m); if(OpenClipboard(NULL)){EmptyClipboard();SetClipboardData(CF_UNICODETEXT,m);CloseClipboard();} } } });
    
    // Independent Sovereign Heartbeat Thread (use 5-byte MessageHeader on LAN TCP to preserve framing)
    std::thread([](){ while(true){ if(g_IsConnected){ PushEv(g_UsingRelay ? std::vector<uint8_t>{0} : std::vector<uint8_t>(sizeof(gupt::shared::MessageHeader), 0)); } Sleep(2000); } }).detach();

    // Local Named Pipe bridge exposing user-authorized remote frame snapshots to AI Assistant
    gupt::core::capture::RemoteFrameView frameView{};
    frameView.frameMutex = &g_FrameMutex;
    frameView.latestFrame = &g_LatestFrame;
    frameView.frameWidth = &g_FrameW;
    frameView.frameHeight = &g_FrameH;
    frameView.isConnected = &g_IsConnected;
    frameView.usingRelay = &g_UsingRelay;

    gupt::core::capture::ScreenshotService screenshotService(frameView);
    gupt::core::ipc::NamedPipeBridge ipcBridge;
    ipcBridge.SetStatusCallback([&screenshotService]() {
        return screenshotService.GetStatusSnapshot();
    });
    ipcBridge.SetScreenshotCallback([&screenshotService](const gupt::core::ipc::BridgeScreenshotRequest& req) {
        return screenshotService.CaptureRemoteFrame(req);
    });
    if (ipcBridge.Start() && !ipcBridge.TokenFilePath().empty()) {
        SetEnvironmentVariableW(L"GUPT_TOKEN_PATH", ipcBridge.TokenFilePath().c_str());
    }

    gupt::core::lifecycle::BackendProcessManager backendMgr;
    if (g_EnableAiPanel) {
        g_BackendMgr = &backendMgr;
        backendMgr.SetStatusCallback([hWnd](gupt::core::lifecycle::BackendState st, const std::string& msg) {
            {
                std::lock_guard<std::mutex> lk(g_BackendUiMtx);
                g_BackendUiState = st;
                g_BackendUiText = msg;
            }
            if (IsWindow(hWnd)) {
                PostMessageA(hWnd, WM_APP_BACKEND_STATUS, 0, 0);
            }
        });
        backendMgr.SetReadyCallback([hWnd](bool isRestart) {
            if (IsWindow(hWnd)) {
                PostMessageA(hWnd, WM_APP_BACKEND_READY, isRestart ? 1 : 0, 0);
            }
        });
        backendMgr.Start();
    }

    g_RecThread = std::thread(RecordingLoop);

    SetTimer(hWnd,2,100,0); MSG m; while(GetMessage(&m,0,0,0)){TranslateMessage(&m);DispatchMessage(&m);}
    g_RecQuit = true; if(g_RecThread.joinable()) g_RecThread.join();
    if (g_hKbdHook) { UnhookWindowsHookEx(g_hKbdHook); g_hKbdHook = NULL; }
    if (g_AiChildHwnd && IsWindow(g_AiChildHwnd)) {
        PostMessageW(g_AiChildHwnd, WM_CLOSE, 0, 0);
    }
    if (IsWindow(hWnd)) {
        DestroyWindow(hWnd);
    }
    if (g_AiChildProcess) {
        if (WaitForSingleObject(g_AiChildProcess, 2500) != WAIT_OBJECT_0) {
            TerminateProcess(g_AiChildProcess, 0);
        }
        CloseHandle(g_AiChildProcess);
        g_AiChildProcess = NULL;
    }
    backendMgr.Stop();
    g_BackendMgr = nullptr;
    ipcBridge.Stop();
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

static void EnableBestDpiAwareness() {
    HMODULE user32 = GetModuleHandleA("user32.dll");
    if (user32) {
        typedef BOOL(WINAPI* SetDpiCtxFn)(HANDLE);
        auto fn = reinterpret_cast<SetDpiCtxFn>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
        if (fn && fn(reinterpret_cast<HANDLE>(static_cast<LONG_PTR>(-4)))) {
            return;
        }
    }
    SetProcessDPIAware();
}

int WINAPI WinMain(HINSTANCE h, HINSTANCE, LPSTR lpCmdLine, int) {
    EnableBestDpiAwareness(); CoInitializeEx(0, COINIT_MULTITHREADED);
    if (lpCmdLine && *lpCmdLine) {
        std::string args(lpCmdLine);
        if (args.find("--no-ai-panel") != std::string::npos) {
            g_EnableAiPanel = false;
        }
        size_t pos = args.find("--client ");
        if (pos != std::string::npos) {
            std::string rest = args.substr(pos + 9);
            size_t end = rest.find(' ');
            g_HostIp = (end == std::string::npos) ? rest : rest.substr(0, end);
            g_LaunchAsHost = false;
            g_Launched = true;
            std::thread(EvSenderLoop).detach();
            CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_WICFactory));
            RunClientMode(h);
            return 0;
        }
    }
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
