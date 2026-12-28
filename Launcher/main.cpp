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
#include <shlwapi.h>
#include <condition_variable>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <shlobj.h>
#include "Shared/Protocol.h"
#include "Core/Recording/ScreenRecorder.h"
#include "Core/Recording/AudioCapture.h"
#include "Core/Network/TcpNetwork.h"
#include "Core/Network/WinHttpRelay.h"
#include "Core/Network/SignalingHttpClient.h"
#include "Core/Capture/RemoteFrameDecoder.h"
#include "Core/UI/Win32Drawing.h"
#include "Launcher/LauncherWindow.h"
#include "Core/Input/InputInjector.h"
#include "Core/Capture/ScreenCapturer.h"
#include "Core/Capture/ScreenshotService.h"
#include "Core/IPC/NamedPipeBridge.h"
#include "Core/Lifecycle/BackendProcessManager.h"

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
static bool g_IsConnected = false, g_UsingRelay = false, g_SidebarOpen = false, g_IsFullscreen = false, g_ClipboardSyncEnabled = true;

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
        if(isUrgent || f.size() < 400) g_SendQueue.push_back(std::move(f));
        else g_PendingFrame = std::move(f);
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

// Unified AI Assistant Panel & Embedded Child State (Phase 2 & 3)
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

// Reserve space for the sidebar and its tab instead of covering the remote image.
static int GetRemoteContentWidth() {
    const int vw = GetViewerWidth();
    return g_SidebarX < vw ? (std::max)(0, g_SidebarX - 30) : vw;
}

// Input always uses the actual last painted image, not a separately recomputed size.
static RECT GetPaintedRemoteRect() {
    return RECT{g_DestX, g_DestY, g_DestX + g_DestW, g_DestY + g_DestH};
}

static bool IsSidebarPoint(POINT pt) {
    const int vw = GetViewerWidth();
    return g_SidebarX < vw && pt.x >= g_SidebarX && pt.x < vw && pt.y >= 0 && pt.y < g_WinH;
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
    if (!g_IsConnected || g_SplitterDragging || IsSidebarPoint(clientPt)) return false;
    int vw = GetViewerWidth();
    if (clientPt.x < 0 || clientPt.x >= vw || clientPt.y < 0 || clientPt.y >= g_WinH) return false;
    if (PtInRect(&g_TabRect, clientPt) || (g_EnableAiPanel && PtInRect(&g_AiToggleBtnRect, clientPt))) return false;
    if (IsPointInAiChildWindow(hWnd, clientPt)) return false;

    // Verify top-most HWND under cursor is actually this viewer window (never AI child or Qt popup/menu)
    POINT screenPt = clientPt;
    ClientToScreen(hWnd, &screenPt);
    HWND hit = WindowFromPoint(screenPt);
    if (hit != hWnd) return false;

    RECT dest = GetPaintedRemoteRect();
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

#define CLR_BG       RGB(24, 24, 34)
#define CLR_HEADER   RGB(110, 80, 240)
#define CLR_CARD     RGB(34, 34, 50)
#define CLR_BORDER   RGB(45, 45, 70)
#define CLR_ACCENT   RGB(120, 100, 255)
#define CLR_TEXT     RGB(240, 240, 255)
#define CLR_SUBTEXT  RGB(160, 160, 190)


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
    RECT capturedMonitorBounds{};
    if (!capturer.GetDesktopBounds(capturedMonitorBounds) || !injector.Initialize(capturedMonitorBounds)) {
        MessageBoxA(NULL, "GUPT could not determine the captured monitor bounds. Remote input cannot be mapped safely.", "GUPT Host Error", MB_OK | MB_ICONERROR);
        return;
    }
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
                RECT updatedCaptureBounds{};
                if (capturer.GetDesktopBounds(updatedCaptureBounds)) {
                    injector.UpdateCaptureBounds(updatedCaptureBounds);
                }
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

static core::capture::RemoteFrameDecoder g_RemoteFrameDecoder;

void ProcessFrame(const std::vector<uint8_t>& packet, HWND) {
    g_RemoteFrameDecoder.Process(
        packet,
        g_FrameMutex,
        g_LatestFrame,
        g_FrameW,
        g_FrameH,
        g_FrameDirty
    );
    g_FrameSeq.fetch_add(1, std::memory_order_relaxed);
}

LRESULT CALLBACK KbdHookProc(int code, WPARAM wp, LPARAM lp);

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
    uint64_t seqAtStop = g_FrameSeq;      // only start once *new* frames arrive (not a stale one after reconnect)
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
    auto finish = [&](bool resetSeq) {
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
        if(resetSeq) seqAtStop = g_FrameSeq;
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
                finish(true);
            } else if(!pumpAudio()) {
                g_RecEnabled = false;
                finish(true);
            } else {
                grabFrame();
                if(snap.size() < (size_t)sw * sh * 4 || (sw & ~1u) != rec.Width() || (sh & ~1u) != rec.Height()) {
                    finish(false);                       // host resolution changed: close this file, next frame starts a new one
                } else if(!rec.WriteFrame(snap.data(), sw, sh)) {
                    setError("Video recording failed: " + rec.LastError());
                    g_RecEnabled = false; finish(true);
                }
            }
        } else if(want && g_FrameSeq > seqAtStop) {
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
                        g_RecEnabled = false; finish(true);
                    } else if(!rec.WriteFrame(snap.data(), sw, sh)) {
                        setError("Initial video frame failed: " + rec.LastError());
                        g_RecEnabled = false;
                        finish(true);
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
    if(rec.IsActive()) finish(true);
    else if (g_ClientRecordingId) CancelClientRecording();
    CoUninitialize();
}

static void DrawRecordingPanel() {
    HDC dc = g_BackDC; int x0 = g_SidebarX + 20, x1 = GetViewerWidth() - 20;
    bool on = g_RecEnabled, active = g_RecActive;

    // Row: label + switch
    g_RecToggleRect = {x0, 290, x1, 340};
    core::ui::DrawRoundedRect(dc, g_RecToggleRect, 8, CLR_BG, CLR_BORDER, 1);
    RECT lr = {x0 + 14, 290, x1 - 70, 340};
    DrawTextW(dc, L"Recording", -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    RECT pill = {x1 - 58, 303, x1 - 14, 327};
    core::ui::DrawRoundedRect(dc, pill, 24, on ? RGB(50,180,50) : RGB(235,235,240), CLR_BORDER, 1);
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
                        PostWindowTitle(hWnd, "Gupt - Reconnecting...");
                        Sleep(1000);
                        continue;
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
                                int lastVid = -1; for(int i=(int)msgs.size()-1; i>=0; --i) if(msgs[i].first == gupt::shared::MessageType::FrameData) { lastVid = i; break; }
                                for(int i=0; i<(int)msgs.size(); ++i){ if(i == lastVid) { ProcessFrame(msgs[i].second, hWnd); if (msgs[i].second.size() >= sizeof(shared::FrameDataHeader)) { shared::FrameDataHeader header{}; memcpy(&header, msgs[i].second.data(), sizeof(header)); PushEv(shared::SerializeMessage(shared::MessageType::FrameAck, shared::FrameAck{header.frameNumber})); } } else if(msgs[i].first == shared::MessageType::AudioData || msgs[i].first == shared::MessageType::RecordingPermission) { ReceiveRecordingPacket(msgs[i].first, msgs[i].second); } else if(msgs[i].first == gupt::shared::MessageType::ClipboardText){ auto& p = msgs[i].second; std::string s((char*)p.data(),p.size()); g_clientLastFromHost=s; int wn=MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,0,0); if(wn>0){ HGLOBAL m=GlobalAlloc(GMEM_MOVEABLE,wn*sizeof(wchar_t)); wchar_t* d=(wchar_t*)GlobalLock(m); MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,d,wn); GlobalUnlock(m); if(OpenClipboard(NULL)){EmptyClipboard();SetClipboardData(CF_UNICODETEXT,m);CloseClipboard();} } } }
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
        int vw = GetViewerWidth();
        bool hasChildWindow = (g_AiChildHwnd != NULL && IsWindow(g_AiChildHwnd) && g_AiPanelVisible);
        int paintW = (g_EnableAiPanel && hasChildWindow) ? (std::min)(g_WinW, vw + kSplitterWidth) : g_WinW;
        if(paintW < 1) paintW = 1;
        if(g_WinH < 1) g_WinH = 1;
        if(!g_BackDC || !g_BackBmp){ g_BackDC=CreateCompatibleDC(hdc); g_BackBmp=CreateCompatibleBitmap(hdc,paintW,g_WinH); SelectObject(g_BackDC,g_BackBmp); }
        HBRUSH hb=CreateSolidBrush(CLR_BG); RECT wr={0,0,paintW,g_WinH}; FillRect(g_BackDC,&wr,hb); DeleteObject(hb);
        { std::unique_lock<std::mutex> lk(g_FrameMutex, std::defer_lock); if(lk.try_lock()){ if(!g_LatestFrame.empty()){ const uint64_t seq = g_FrameSeq.load(); if(g_DrawingFrameSeq != seq || g_DrawingFrame.empty()){ if(g_DrawingFrame.size() != g_LatestFrame.size()) g_DrawingFrame.resize(g_LatestFrame.size()); memcpy(g_DrawingFrame.data(), g_LatestFrame.data(), g_LatestFrame.size()); g_DrawW = g_FrameW; g_DrawH = g_FrameH; g_DrawingFrameSeq = seq; } } } }
        if(g_IsConnected && !g_DrawingFrame.empty()){
            RECT dest = ComputeRemoteImageRect(g_WinW, g_WinH, GetRemoteContentWidth(), g_DrawW, g_DrawH);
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
        } else { g_DestX = 0; g_DestY = 0; g_DestW = 0; g_DestH = 0; SetTextColor(g_BackDC, CLR_SUBTEXT); SetBkMode(g_BackDC, TRANSPARENT); RECT tr={0,0,vw,g_WinH}; DrawTextA(g_BackDC, g_IsConnected ? "Synchronizing..." : g_RelaySessionEnded.load() ? "Session ended. Disconnect and connect again." : "Connecting...", -1, &tr, DT_CENTER|DT_VCENTER|DT_SINGLELINE); }
        if(g_SidebarX<vw){ RECT sr={g_SidebarX,0,vw,g_WinH}; core::ui::DrawRoundedRect(g_BackDC,sr,0,CLR_CARD,CLR_BORDER,1); g_CloseBtnRect={g_SidebarX+20,80,vw-20,130}; core::ui::DrawRoundedRect(g_BackDC,g_CloseBtnRect,8,CLR_ACCENT,CLR_BORDER,1); DrawTextA(g_BackDC,"Disconnect",-1,&g_CloseBtnRect,DT_CENTER|DT_VCENTER|DT_SINGLELINE); g_FullscreenBtnRect={g_SidebarX+20,150,vw-20,200}; core::ui::DrawRoundedRect(g_BackDC,g_FullscreenBtnRect,8,CLR_BG,CLR_BORDER,1); DrawTextA(g_BackDC,g_IsFullscreen?"Exit Fullscreen":"Fullscreen",-1,&g_FullscreenBtnRect,DT_CENTER|DT_VCENTER|DT_SINGLELINE); RECT cr={g_SidebarX+20,220,vw-20,270}; core::ui::DrawRoundedRect(g_BackDC,cr,8,g_ClipboardSyncEnabled?RGB(50,180,50):CLR_BG,CLR_BORDER,1); DrawTextA(g_BackDC,g_ClipboardSyncEnabled?"Sync Clipboard: ON":"Sync Clipboard: OFF",-1,&cr,DT_CENTER|DT_VCENTER|DT_SINGLELINE); DrawRecordingPanel(); }
        g_TabRect={g_SidebarX-30,g_WinH/2-40,g_SidebarX,g_WinH/2+40}; core::ui::DrawRoundedRect(g_BackDC,g_TabRect,8,CLR_CARD,CLR_BORDER,1); SetTextColor(g_BackDC,CLR_SUBTEXT); DrawTextA(g_BackDC,g_SidebarOpen?">":"<",-1,&g_TabRect,DT_CENTER|DT_VCENTER|DT_SINGLELINE);
        if (g_EnableAiPanel) {
            RECT splitRect = {vw, 0, vw + kSplitterWidth, g_WinH};
            HBRUSH sb = CreateSolidBrush(RGB(30, 35, 48));
            FillRect(g_BackDC, &splitRect, sb);
            DeleteObject(sb);
            g_AiToggleBtnRect = {vw + 1, 18, vw + kSplitterWidth - 1, 82};
            core::ui::DrawRoundedRect(g_BackDC, g_AiToggleBtnRect, 4, CLR_CARD, CLR_BORDER, 1);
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
        if(g_IsConnected){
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
        const bool isLeft = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP);
        const bool isDown = (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN);

        if (!isDown) {
            const bool wasActive = isLeft ? g_RemoteLeftDown : g_RemoteRightDown;
            if (!wasActive) return 0;
            if (isLeft) g_RemoteLeftDown = false; else g_RemoteRightDown = false;
            if (!g_RemoteLeftDown && !g_RemoteRightDown && !g_SplitterDragging && GetCapture() == hWnd) {
                ReleaseCapture();
            }
            RECT dest = GetPaintedRemoteRect();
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
        if (IsSidebarPoint(pt)) {
            ClearViewerFocus(hWnd);
            if (g_SidebarOpen && msg == WM_LBUTTONDOWN) {
                if (PtInRect(&g_CloseBtnRect, pt)) PostQuitMessage(0);
                if (PtInRect(&g_FullscreenBtnRect, pt)) {
                    // F11 is a local viewer shortcut; restore focus to invoke it.
                    FocusViewerWindow(hWnd);
                    SendMessage(hWnd, WM_KEYDOWN, VK_F11, 0);
                    return 0;
                }
                RECT cr = {g_SidebarX + 20, 220, vw - 20, 270};
                if (PtInRect(&cr, pt)) {
                    g_ClipboardSyncEnabled = !g_ClipboardSyncEnabled;
                    InvalidateRect(hWnd, 0, FALSE);
                }
                HandleRecordingClick(hWnd, pt);
                InvalidateRect(hWnd, 0, FALSE);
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
        if (IsPointInAiChildWindow(hWnd, pt)) break;
        if (g_RemoteLeftDown || g_RemoteRightDown) {
            // While dragging inside viewer, clamp move within rendered remote image if pointer stays on viewer side
            RECT dest{};
            if (IsViewerPointTarget(hWnd, pt, &dest)) {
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
    case WM_CLIPBOARDUPDATE: { if(g_IsConnected && OpenClipboard(hWnd)){ HANDLE h=GetClipboardData(CF_UNICODETEXT); if(h){ wchar_t* w=(wchar_t*)GlobalLock(h); if(w){ int n=WideCharToMultiByte(CP_UTF8,0,w,-1,0,0,0,0); if(n>1){ std::string s(n,'\0'); WideCharToMultiByte(CP_UTF8,0,w,-1,&s[0],n,0,0); s.pop_back(); if(g_ClipboardSyncEnabled && s!=g_clientLastFromHost && s!=g_clientLastSent){ g_clientLastSent=s; PushEv(gupt::shared::SerializeClipboardText(s)); } } GlobalUnlock(h); } } CloseClipboard(); } break; }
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
    g_RecQuit = false;
    g_RecThread = std::thread(RecordingLoop);
    std::thread leaseThread(RecordingLeaseLoop);
    g_Client.SetMessageCallback([hWnd](gupt::shared::MessageType t,const std::vector<uint8_t>& p){
        if(t==gupt::shared::MessageType::ConnectResponse && p.size() == sizeof(gupt::shared::ConnectResponse) && p[0] <= 1){
            auto res = reinterpret_cast<const gupt::shared::ConnectResponse*>(p.data());
            g_IsConnected = res->accepted;
            PostWindowTitle(hWnd, res->accepted ? "Gupt - Connected (LAN)" : "Gupt - Connection denied");
        } else if(t==gupt::shared::MessageType::Disconnect) {
            g_IsConnected = false; g_RecEnabled = false; ResetClientRecordingPermission();
            PostWindowTitle(hWnd, "Gupt - Disconnected");
        } else if(g_IsConnected && (t==shared::MessageType::AudioData || t==shared::MessageType::RecordingPermission)) ReceiveRecordingPacket(t,p);
        else if(g_IsConnected && t==gupt::shared::MessageType::FrameData)ProcessFrame(p,hWnd); else if(g_IsConnected && t==gupt::shared::MessageType::ClipboardText && p.size() <= 1024*1024){ std::string s((char*)p.data(),p.size()); g_clientLastFromHost=s; int wn=MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,0,0); if(wn>0){ HGLOBAL m=GlobalAlloc(GMEM_MOVEABLE,wn*sizeof(wchar_t)); wchar_t* d=(wchar_t*)GlobalLock(m); MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,d,wn); GlobalUnlock(m); if(OpenClipboard(NULL)){EmptyClipboard();SetClipboardData(CF_UNICODETEXT,m);CloseClipboard();} } } });
    
    // Independent Sovereign Heartbeat Thread (use 5-byte MessageHeader on LAN TCP to preserve framing)
    std::thread([](){ while(true){ if(g_IsConnected){ PushEv(shared::SerializeRawMessage(shared::MessageType::Heartbeat, nullptr, 0)); } Sleep(2000); } }).detach();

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

    SetTimer(hWnd,2,100,0); MSG m; while(GetMessage(&m,0,0,0)){TranslateMessage(&m);DispatchMessage(&m);}
    g_RecQuit = true;
    g_RecEnabled = false;
    if (leaseThread.joinable()) leaseThread.join();
    if (g_RecThread.joinable()) g_RecThread.join();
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
    char signalingHost[512] = {};
    DWORD hostLen = GetEnvironmentVariableA("GUPT_SIGNALING_HOST", signalingHost, static_cast<DWORD>(sizeof(signalingHost)));
    if (hostLen > 0 && hostLen < sizeof(signalingHost)) g_SignalingHost = signalingHost;
    char signalingPort[16] = {};
    DWORD portLen = GetEnvironmentVariableA("GUPT_SIGNALING_PORT", signalingPort, static_cast<DWORD>(sizeof(signalingPort)));
    if (portLen > 0 && portLen < sizeof(signalingPort)) {
        char* end = nullptr;
        long parsedPort = strtol(signalingPort, &end, 10);
        if (end != signalingPort && *end == 0 && parsedPort > 0 && parsedPort <= 65535) g_SignalingPort = static_cast<int>(parsedPort);
    }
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
            std::thread(EvSenderLoop).detach();
            RunClientMode(h);
            return 0;
        }
    }
    std::thread(EvSenderLoop).detach();
    WNDCLASSEXA wc={sizeof(WNDCLASSEXA)}; wc.lpfnWndProc=LauncherWndProc; wc.hInstance=h; wc.hIcon=(HICON)LoadImageA(h,MAKEINTRESOURCEA(101),IMAGE_ICON,32,32,0); wc.lpszClassName="GuptL"; wc.hbrBackground=CreateSolidBrush(CLR_BG); wc.hCursor=LoadCursor(0,IDC_ARROW); RegisterClassExA(&wc);
    DWORD style = WS_SYSMENU|WS_CAPTION|WS_MINIMIZEBOX|WS_VISIBLE; RECT wr = {0, 0, 380, 380}; AdjustWindowRectEx(&wr, style, FALSE, 0);
    HWND hW=CreateWindowExA(WS_EX_APPWINDOW,"GuptL","Gupt Remote Desktop",style,CW_USEDEFAULT,CW_USEDEFAULT,wr.right-wr.left,wr.bottom-wr.top,0,0,h,0);
    MSG m; while(GetMessage(&m,0,0,0)){TranslateMessage(&m);DispatchMessage(&m);}
    const LauncherSelection selection = GetLauncherSelection();
    if (!selection.launched) return 0;
    g_LaunchAsHost = selection.asHost;
    if (!g_LaunchAsHost) g_HostIp = selection.hostIp;
    if(g_LaunchAsHost) RunHostMode(); else RunClientMode(h);
    return 0;
}
