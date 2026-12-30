/*
 * Gupt Remote Desktop - Professional Master Build
 * ===============================================
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <wincrypt.h>
#include <commctrl.h>
#include <string>
#include <mutex>
#include <thread>
#include <atomic>
#include <vector>
#include <shlwapi.h>
#include <wincodec.h>
#include <objidl.h>
#include <gdiplus.h>
#include <condition_variable>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <shellapi.h>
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
#pragma comment(lib, "gdiplus.lib")

using namespace gupt;

// ── Global State & Configurations ───────────────────────────────────────────

static std::string g_SignalingHost = "gupt-signal-server-v2-560359652969.us-central1.run.app";

static int g_SignalingPort = 443;
static std::string g_CurrentSessionId = "";
static std::string g_HostIp = "";
static bool g_LaunchAsHost = false;
static std::atomic<bool> g_ForceFullScan{true}, g_SessionActive{false};
static std::mutex g_HostConsent;
static int g_HostLink = 0; // 0 = none, 1 = LAN, 2 = relay
static bool g_IsConnected = false, g_UsingRelay = false, g_SidebarOpen = false, g_IsFullscreen = false, g_ClipboardSyncEnabled = true;

static std::mutex g_FrameMutex, g_hostClipMtx, g_EvMtx, g_SendMtx, g_EncMtx;
static std::vector<uint8_t> g_PendingFrame, g_RawQueue;
static uint32_t g_RawW=0, g_RawH=0;
static uint32_t g_DirtyX=0, g_DirtyY=0, g_DirtyW=0, g_DirtyH=0;
static bool g_HasDirtyBounds=false;
static std::vector<std::vector<uint8_t>> g_SendQueue;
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

static DWORD ComputeRelayBackoffMs(int attempt) {
    int exp = (attempt > 1) ? (std::min)(attempt - 1, 5) : 0;
    DWORD base = (std::min)(static_cast<DWORD>(1000u << exp), static_cast<DWORD>(30000u));
    DWORD jitter = static_cast<DWORD>((static_cast<uint64_t>(base) * (((GetTickCount64() + static_cast<uint64_t>(attempt) * 997ull) % 26))) / 100);
    return base + jitter;
}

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
        {
            std::unique_lock<std::mutex> lk(g_SendMtx);
            g_SendCv.wait(lk, []{ return !g_SendQueue.empty() || !g_PendingFrame.empty(); });
            cmds = std::move(g_SendQueue); g_SendQueue.clear();
            frame = std::move(g_PendingFrame); g_PendingFrame.clear();
        }
        std::lock_guard<std::mutex> consent(g_HostConsent);
        auto send = [&](const std::vector<uint8_t>& bytes) {
            if (g_HostLink == 1 && srv->IsClientConnected()) srv->SendRaw(bytes);
            else if (g_HostLink == 2 && g_Relay.connected) g_Relay.Send(bytes.data(), static_cast<uint32_t>(bytes.size()));
        };
        for (auto& c : cmds) send(c);
        if (!frame.empty()) send(frame);
    }
}

static std::vector<uint8_t> g_LatestFrame, g_DrawingFrame;
static uint32_t g_FrameW = 0, g_FrameH = 0, g_DrawW = 0, g_DrawH = 0;
static int g_DestX = 0, g_DestY = 0, g_DestW = 800, g_DestH = 600, g_WinW = 0, g_WinH = 0, g_SidebarX = 0;
static HDC g_BackDC = NULL; static HBITMAP g_BackBmp = NULL;
static RECT g_SavedRect={0,0,800,600}, g_TabRect, g_CloseBtnRect, g_FullscreenBtnRect;
static RECT g_SbPinRect{}, g_SbCloseRect{}, g_SbCaptureHdrRect{}, g_SbPrefHdrRect{};
static RECT g_SbClipboardRect{};
static RECT g_SbMenuRects[4] = {};
static bool g_SbPinned = false, g_SbCaptureOpen = true, g_SbPrefOpen = true;
static int g_SbActiveMenu = -1;
enum SbHoverId {
    SB_HOVER_NONE = 0, SB_HOVER_TAB, SB_HOVER_PIN, SB_HOVER_CLOSE,
    SB_HOVER_DISCONNECT, SB_HOVER_FULLSCREEN, SB_HOVER_CAPTURE_HDR,
    SB_HOVER_STOP, SB_HOVER_AUDIO,
    SB_HOVER_MENU0, SB_HOVER_MENU1, SB_HOVER_MENU2, SB_HOVER_MENU3,
    SB_HOVER_PREF_HDR, SB_HOVER_CLIPBOARD
};
static int g_SbHover = SB_HOVER_NONE;
static std::string g_lastFromClient, g_clientLastFromHost, g_clientLastSent;

// ── Client-side recording state (PR #10) ────────────────────────────────────
static std::atomic<bool> g_RecEnabled{false}, g_RecActive{false}, g_RecQuit{false};
static std::atomic<uint64_t> g_FrameSeq{0}, g_RecStartTick{0};
static std::mutex g_RecMtx;                       // guards g_RecError & g_RecAudioNote
static std::string g_RecError;
static std::thread g_RecThread;
static RECT g_RecToggleRect = {0,0,0,0}, g_RecAudioRect = {0,0,0,0};
static std::atomic<int> g_RecAudioMode{3};        // bit 0 = microphone, bit 1 = system audio (0 = off, 3 = both)
static std::atomic<bool> g_RecHasAudio{false};
static std::string g_RecAudioNote;                // guarded by g_RecMtx

// Unified AI Assistant Panel & Embedded Child State (Phase 2 & 3)
static const UINT WM_APP_AI_PANEL_READY = WM_APP + 101;
static const UINT WM_APP_BACKEND_READY = WM_APP + 102;
static const UINT WM_APP_BACKEND_STATUS = WM_APP + 103;
static const UINT WM_APP_SET_TITLE = WM_APP + 104;
static const UINT WM_APP_AI_FOCUSED = WM_APP + 105;
static const UINT WM_APP_AI_RESPONSE = WM_APP + 106;
static const UINT WM_APP_AI_TRANSCRIPT = WM_APP + 107;
static const UINT WM_APP_AI_SESSION_READY = WM_APP + 108;
static const UINT WM_APP_AI_PROVIDER_READY = WM_APP + 109;
static const UINT WM_APP_CHILD_BACKEND_RECONNECTED = WM_APP + 102; // Sent to g_AiChildHwnd
static const UINT WM_APP_CHILD_CLEAR_FOCUS = WM_APP + 103;         // Sent to g_AiChildHwnd
static const int kSplitterWidth = 12;
static const int kMinViewerWidth = 320;
static const int kMinAiPanelWidth = 300;
static int g_AiPanelWidth = 440;
static bool g_AiPanelVisible = false;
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
static RECT g_AiCollapseBtnRect = {0,0,0,0};
static RECT g_AiTabRects[3] = {};
static int g_AiFallbackTab = 1; // 0=Transcript, 1=AI Agent, 2=Chat (visual fallback UI)
static HWND g_hAiPromptEdit = NULL;
static WNDPROC g_OrigAiPromptEditProc = NULL;
static HFONT g_AiPromptFont = NULL;
static HBRUSH g_AiPromptBgBrush = NULL;
static float g_LastAiPromptScale = 0.0f;
static RECT g_AiPromptBoxRect = {0,0,0,0};
static RECT g_AiCardRect = {0,0,0,0};
static RECT g_AiThumbRect = {0,0,0,0};
static RECT g_AiNewBtnRect = {0,0,0,0};
static RECT g_AiApiKeyBtnRect = {0,0,0,0};
static RECT g_AiDropRects[3] = {};
static RECT g_AiMicBtnRect = {0,0,0,0};
static RECT g_AiShotBtnRect = {0,0,0,0};
static RECT g_AiSendBtnRect = {0,0,0,0};
static RECT g_AiShotChipClearRect = {0,0,0,0};
static RECT g_AiTranscriptCopyRect = {0,0,0,0};
static std::vector<RECT> g_AiCopyBtnRects;
static int g_AiCopiedIdx = -1; // >=0 message index, -2 transcript
static uint64_t g_AiCopiedTick = 0;
static float g_AiScrollY = 0.0f;
static float g_AiMaxScrollY = 0.0f;
static bool g_AiScrollPendingBottom = false;
static bool g_AiScrollDragging = false;
static int g_AiScrollDragStartMouseY = 0;
static float g_AiScrollDragStartScrollY = 0.0f;
static const int IDC_AI_PROMPT_EDIT = 2001;

struct AiChatTurn {
    std::string role;
    std::string text;
    bool hasScreenshot = false;
};

struct AiAsyncResult {
    bool hasTranscript = false;
    std::string transcript;
    bool ok = false;
    std::string text;
    std::string error;
};

struct AiSessionResult {
    bool ok = false;
    std::string sessionId;
    std::string error;
};

static int g_AiProviderIdx = 0;      // 0 = openai, 1 = gemini
static int g_AiModelIdx = 0;         // index into active provider model list
static int g_AiAudioSourceIdx = 0;   // 0 = Microphone, 1 = System Audio, 2 = Mic + System
static std::string g_AiOpenAiKey;
static std::string g_AiServiceToken;
static std::string g_AiSessionId;
static std::atomic<bool> g_AiSessionReady{false};
static std::atomic<bool> g_AiProviderReady{false};
static std::string g_AiGeminiKey;
static std::vector<AiChatTurn> g_AiMessages;
static std::string g_AiTranscriptText;
static std::vector<uint8_t> g_AiAttachedJpeg;
static uint32_t g_AiAttachedW = 0, g_AiAttachedH = 0;
static std::atomic<bool> g_AiBusy{false};
static std::string g_AiLastStatus;
static bool g_AiStatusIsError = false;
static std::atomic<bool> g_AiMicRecording{false};
static std::atomic<bool> g_AiMicStop{false};
static std::thread g_AiMicThread;
static RECT g_ShotToastViewRect = {0,0,0,0};
static std::wstring g_LastShotPath, g_ShotToastTitle, g_ShotToastSub;
static uint64_t g_ShotToastTick = 0;
static bool g_ShotToastOk = true;
static std::atomic<bool> g_FrameDirty{true};
static int g_LastChildX = -1, g_LastChildW = -1, g_LastChildH = -1;
static bool g_LastChildVisible = false;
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
    if (!g_EnableAiPanel || !g_AiPanelVisible) return g_WinW;
    int maxPanelW = (std::max)(kMinAiPanelWidth, g_WinW - kMinViewerWidth - kSplitterWidth);
    int panelW = (std::min)(maxPanelW, (std::max)(kMinAiPanelWidth, g_AiPanelWidth));
    int viewerW = g_WinW - panelW - kSplitterWidth;
    if (viewerW < 160) {
        viewerW = (std::max)(160, g_WinW / 2);
    }
    return viewerW;
}

static int GetSidebarWidth(HWND hWnd, int winW, int winH);
static float GetSidebarScale(HDC hdc, int winH);
static void ClearViewerFocus(HWND hWnd);
static void SendAiPrompt(HWND hWnd);
static std::wstring RecordingsDir();

static std::string AiTrim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

static std::wstring AiUtf8ToWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), NULL, 0);
    if (n <= 0) return std::wstring(s.begin(), s.end());
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

static std::string AiWideToUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), NULL, 0, NULL, NULL);
    if (n <= 0) return std::string();
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, NULL, NULL);
    return s;
}

static const char* GetAiProviderName(int idx) {
    return (idx == 1) ? "gemini" : "openai";
}

static const char* const* GetAiModelList(int providerIdx, int& outCount) {
    static const char* const kOpenAiModels[] = { "gpt-4o", "gpt-4o-mini", "gpt-4.1", "gpt-4.1-mini" };
    static const char* const kGeminiModels[] = { "gemini-2.5-flash", "gemini-2.5-pro", "gemini-2.0-flash" };
    if (providerIdx == 1) {
        outCount = 3;
        return kGeminiModels;
    }
    outCount = 4;
    return kOpenAiModels;
}

static const char* GetAiCurrentModelName() {
    int cnt = 0;
    const char* const* list = GetAiModelList(g_AiProviderIdx, cnt);
    int idx = (g_AiModelIdx >= 0 && g_AiModelIdx < cnt) ? g_AiModelIdx : 0;
    return list[idx];
}

static const wchar_t* GetAiAudioSourceLabel(int idx) {
    switch (idx) {
    case 1:  return L"System Audio";
    case 2:  return L"Mic + System";
    default: return L"Microphone";
    }
}

static std::wstring GetAiKeysFilePath() {
    wchar_t base[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA | CSIDL_FLAG_CREATE, NULL, SHGFP_TYPE_CURRENT, base))) {
        GetTempPathW(MAX_PATH, base);
    }
    std::wstring dir = std::wstring(base) + L"\\Gupt";
    CreateDirectoryW(dir.c_str(), NULL);
    return dir + L"\\ai_keys.ini";
}

static bool SaveAiApiKeys();

static void LoadAiApiKeys() {
    const std::wstring path = GetAiKeysFilePath();
    HANDLE file = CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL
    );
    bool legacyPlaintext = false;
    if (file != INVALID_HANDLE_VALUE) {
        DWORD size = GetFileSize(file, NULL);
        if (size > 0 && size != INVALID_FILE_SIZE && size < 32768) {
            std::string stored(size, '\0');
            DWORD bytesRead = 0;
            if (ReadFile(file, &stored[0], size, &bytesRead, NULL) && bytesRead > 0) {
                stored.resize(bytesRead);
                std::string clearText;
                static const char kEncryptedHeader[] = "GUPTKEY1";
                if (stored.size() > sizeof(kEncryptedHeader) - 1 &&
                    stored.compare(0, sizeof(kEncryptedHeader) - 1, kEncryptedHeader) == 0) {
                    DATA_BLOB encrypted{};
                    encrypted.pbData = reinterpret_cast<BYTE*>(&stored[sizeof(kEncryptedHeader) - 1]);
                    encrypted.cbData = static_cast<DWORD>(stored.size() - (sizeof(kEncryptedHeader) - 1));
                    DATA_BLOB decrypted{};
                    if (CryptUnprotectData(
                            &encrypted, NULL, NULL, NULL, NULL,
                            CRYPTPROTECT_UI_FORBIDDEN, &decrypted)) {
                        clearText.assign(reinterpret_cast<const char*>(decrypted.pbData), decrypted.cbData);
                        if (decrypted.pbData) {
                            SecureZeroMemory(decrypted.pbData, decrypted.cbData);
                            LocalFree(decrypted.pbData);
                        }
                    }
                } else {
                    clearText = stored;
                    legacyPlaintext = true;
                }

                size_t position = 0;
                while (position < clearText.size()) {
                    size_t newlinePos = clearText.find('\n', position);
                    std::string line = (newlinePos == std::string::npos)
                        ? clearText.substr(position)
                        : clearText.substr(position, newlinePos - position);
                    position = (newlinePos == std::string::npos) ? clearText.size() : newlinePos + 1;
                    line = AiTrim(line);
                    if (line.rfind("openai=", 0) == 0) g_AiOpenAiKey = AiTrim(line.substr(7));
                    else if (line.rfind("gemini=", 0) == 0) g_AiGeminiKey = AiTrim(line.substr(7));
                }
                if (!clearText.empty()) SecureZeroMemory(clearText.data(), clearText.size());
            }
            if (!stored.empty()) SecureZeroMemory(stored.data(), stored.size());
        }
        CloseHandle(file);
    }

    if (g_AiOpenAiKey.empty()) {
        char buffer[512] = {};
        if (GetEnvironmentVariableA("OPENAI_API_KEY", buffer, sizeof(buffer)) > 0) {
            g_AiOpenAiKey = AiTrim(buffer);
            SecureZeroMemory(buffer, sizeof(buffer));
        }
    }
    if (g_AiGeminiKey.empty()) {
        char buffer[512] = {};
        if (GetEnvironmentVariableA("GEMINI_API_KEY", buffer, sizeof(buffer)) > 0) {
            g_AiGeminiKey = AiTrim(buffer);
            SecureZeroMemory(buffer, sizeof(buffer));
        }
    }
    if (legacyPlaintext) SaveAiApiKeys();
}

static bool SaveAiApiKeys() {
    const std::wstring path = GetAiKeysFilePath();
    std::string clearText =
        "openai=" + AiTrim(g_AiOpenAiKey) + "\r\ngemini=" + AiTrim(g_AiGeminiKey) + "\r\n";

    DATA_BLOB input{};
    input.pbData = reinterpret_cast<BYTE*>(clearText.data());
    input.cbData = static_cast<DWORD>(clearText.size());
    DATA_BLOB encrypted{};
    const BOOL protectedOk = CryptProtectData(
        &input, L"GUPT API credentials", NULL, NULL, NULL,
        CRYPTPROTECT_UI_FORBIDDEN, &encrypted
    );
    if (!clearText.empty()) SecureZeroMemory(clearText.data(), clearText.size());
    if (!protectedOk) return false;

    std::string stored("GUPTKEY1", 8);
    stored.append(reinterpret_cast<const char*>(encrypted.pbData), encrypted.cbData);
    if (encrypted.pbData) {
        SecureZeroMemory(encrypted.pbData, encrypted.cbData);
        LocalFree(encrypted.pbData);
    }

    HANDLE file = CreateFileW(
        path.c_str(), GENERIC_WRITE, 0, NULL,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL
    );
    if (file == INVALID_HANDLE_VALUE) {
        if (!stored.empty()) SecureZeroMemory(stored.data(), stored.size());
        return false;
    }
    DWORD bytesWritten = 0;
    const BOOL writeOk = WriteFile(
        file, stored.data(), static_cast<DWORD>(stored.size()), &bytesWritten, NULL
    );
    FlushFileBuffers(file);
    CloseHandle(file);
    const bool success = writeOk && bytesWritten == stored.size();
    if (!stored.empty()) SecureZeroMemory(stored.data(), stored.size());
    return success;
}

static std::string AiBase64Encode(const uint8_t* data, size_t len) {
    static const char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)data[i] << 16;
        if (i + 1 < len) v |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < len) v |= (uint32_t)data[i + 2];
        out.push_back(kTbl[(v >> 18) & 0x3F]);
        out.push_back(kTbl[(v >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kTbl[(v >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? kTbl[v & 0x3F] : '=');
    }
    return out;
}

static std::string AiJsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char hex[8];
                snprintf(hex, sizeof(hex), "\\u%04x", (unsigned)c);
                out += hex;
            } else {
                out.push_back((char)c);
            }
            break;
        }
    }
    return out;
}

static void AppendUtf8Codepoint(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back((char)cp);
    } else if (cp <= 0x7FF) {
        out.push_back((char)(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back((char)(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back((char)(0xF0 | ((cp >> 18) & 0x07)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

static bool ParseHex4(const std::string& s, size_t pos, uint32_t& out) {
    if (pos + 4 > s.size()) return false;
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        char c = s[pos + i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
        else return false;
    }
    out = v;
    return true;
}

static bool ParseJsonStringAt(const std::string& s, size_t openQuote, std::string& out, size_t& outNextPos) {
    if (openQuote >= s.size() || s[openQuote] != '"') return false;
    out.clear();
    size_t i = openQuote + 1;
    while (i < s.size()) {
        char c = s[i++];
        if (c == '"') {
            outNextPos = i;
            return true;
        }
        if (c == '\\' && i < s.size()) {
            char esc = s[i++];
            switch (esc) {
            case '"':  out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/':  out.push_back('/'); break;
            case 'b':  out.push_back('\b'); break;
            case 'f':  out.push_back('\f'); break;
            case 'n':  out.push_back('\n'); break;
            case 'r':  out.push_back('\r'); break;
            case 't':  out.push_back('\t'); break;
            case 'u': {
                uint32_t cp = 0;
                if (ParseHex4(s, i, cp)) {
                    i += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                        uint32_t low = 0;
                        if (ParseHex4(s, i + 2, low) && low >= 0xDC00 && low <= 0xDFFF) {
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                            i += 6;
                        }
                    }
                    AppendUtf8Codepoint(out, cp);
                }
                break;
            }
            default: out.push_back(esc); break;
            }
        } else {
            out.push_back(c);
        }
    }
    return false;
}

static size_t FindJsonKeyPos(const std::string& json, const std::string& targetKey, size_t startFrom) {
    size_t i = startFrom;
    while (i < json.size()) {
        if (json[i] == '"') {
            std::string tok;
            size_t next = i + 1;
            if (!ParseJsonStringAt(json, i, tok, next)) break;
            size_t j = next;
            while (j < json.size() && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) ++j;
            if (j < json.size() && json[j] == ':' && tok == targetKey) {
                return j + 1;
            }
            i = next;
        } else {
            ++i;
        }
    }
    return std::string::npos;
}

static bool ExtractJsonStringAfterKey(const std::string& json, const std::string& key, size_t startFrom, std::string& outVal, size_t* outNextPos = nullptr) {
    size_t colonAfter = FindJsonKeyPos(json, key, startFrom);
    if (colonAfter == std::string::npos) return false;
    size_t j = colonAfter;
    while (j < json.size() && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) ++j;
    if (j >= json.size() || json[j] != '"') return false;
    size_t next = j;
    if (!ParseJsonStringAt(json, j, outVal, next)) return false;
    if (outNextPos) *outNextPos = next;
    return true;
}

static bool WinHttpPostBytes(const wchar_t* host, const wchar_t* path, const wchar_t* extraHeaders,
                             const void* body, DWORD bodyLen, DWORD& outStatus, std::string& outResp, std::string& outErr) {
    outStatus = 0;
    outResp.clear();
    outErr.clear();
    HINTERNET hSess = WinHttpOpen(L"Gupt/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSess) { outErr = "WinHttpOpen failed"; return false; }
    WinHttpSetTimeouts(hSess, 10000, 15000, 60000, 60000);
    HINTERNET hConn = WinHttpConnect(hSess, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConn) { outErr = "HTTPS connection failed"; WinHttpCloseHandle(hSess); return false; }
    HINTERNET hReq = WinHttpOpenRequest(hConn, L"POST", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hReq) { outErr = "OpenRequest failed"; WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess); return false; }

    BOOL ok = WinHttpSendRequest(hReq, extraHeaders, extraHeaders ? (DWORD)-1L : 0, (LPVOID)body, bodyLen, bodyLen, 0);
    if (ok) ok = WinHttpReceiveResponse(hReq, NULL);
    if (!ok) {
        DWORD le = GetLastError();
        char eb[96];
        snprintf(eb, sizeof(eb), "Network error (%lu)", (unsigned long)le);
        outErr = eb;
        WinHttpCloseHandle(hReq); WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess);
        return false;
    }

    DWORD statusSz = sizeof(outStatus);
    WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &outStatus, &statusSz, WINHTTP_NO_HEADER_INDEX);

    DWORD avail = 0;
    while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
        size_t oldSz = outResp.size();
        outResp.resize(oldSz + avail);
        DWORD read = 0;
        if (!WinHttpReadData(hReq, &outResp[oldSz], avail, &read)) {
            outResp.resize(oldSz);
            break;
        }
        outResp.resize(oldSz + read);
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);
    return true;
}

static std::wstring AiLocalAuthHeaders(const wchar_t* contentType = L"application/json") {
    std::wstring headers = L"Authorization: Bearer " + AiUtf8ToWide(g_AiServiceToken) + L"\r\n";
    if (contentType && *contentType) {
        headers += L"Content-Type: ";
        headers += contentType;
        headers += L"\r\n";
    }
    return headers;
}

static bool WinHttpLocalRequest(
    const wchar_t* method,
    const wchar_t* path,
    const wchar_t* headers,
    const void* body,
    DWORD bodyLen,
    DWORD& outStatus,
    std::string& outResponse,
    std::string& outError
) {
    outStatus = 0;
    outResponse.clear();
    outError.clear();

    HINTERNET session = WinHttpOpen(
        L"GuptNativeAI/1.0",
        WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    );
    if (!session) {
        outError = "Could not initialize local AI HTTP client.";
        return false;
    }

    WinHttpSetTimeouts(session, 3000, 5000, 120000, 120000);
    HINTERNET connection = WinHttpConnect(session, L"127.0.0.1", 8765, 0);
    if (!connection) {
        outError = "Could not connect to the local AI backend.";
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET request = WinHttpOpenRequest(
        connection, method, path, NULL, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, 0
    );
    if (!request) {
        outError = "Could not create local AI request.";
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    BOOL ok = WinHttpSendRequest(
        request,
        headers ? headers : WINHTTP_NO_ADDITIONAL_HEADERS,
        headers ? static_cast<DWORD>(-1L) : 0,
        const_cast<void*>(body),
        bodyLen,
        bodyLen,
        0
    );
    if (ok) ok = WinHttpReceiveResponse(request, NULL);
    if (!ok) {
        char message[96] = {};
        snprintf(message, sizeof(message), "Local AI request failed (Windows error %lu).",
                 static_cast<unsigned long>(GetLastError()));
        outError = message;
        WinHttpCloseHandle(request);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    DWORD statusSize = sizeof(outStatus);
    WinHttpQueryHeaders(
        request,
        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX,
        &outStatus,
        &statusSize,
        WINHTTP_NO_HEADER_INDEX
    );

    DWORD available = 0;
    while (WinHttpQueryDataAvailable(request, &available) && available > 0) {
        if (outResponse.size() + available > 4 * 1024 * 1024) {
            outError = "Local AI response exceeded the 4 MiB limit.";
            break;
        }
        const size_t oldSize = outResponse.size();
        outResponse.resize(oldSize + available);
        DWORD bytesRead = 0;
        if (!WinHttpReadData(request, &outResponse[oldSize], available, &bytesRead)) {
            outResponse.resize(oldSize);
            outError = "Could not read the local AI response.";
            break;
        }
        outResponse.resize(oldSize + bytesRead);
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);
    return outError.empty();
}

static std::string AiHttpError(const std::string& response, DWORD status) {
    std::string detail;
    if (ExtractJsonStringAfterKey(response, "detail", 0, detail) && !detail.empty()) {
        return detail;
    }
    if (ExtractJsonStringAfterKey(response, "message", 0, detail) && !detail.empty()) {
        return detail;
    }
    char message[96] = {};
    snprintf(message, sizeof(message), "AI backend returned HTTP %lu.", static_cast<unsigned long>(status));
    return message;
}

static bool WinHttpSubmitLocalAudio(
    const std::string& wav,
    const std::string& sessionId,
    std::string& outTranscript,
    std::string& outAnswer,
    std::string& outError
) {
    outTranscript.clear();
    outAnswer.clear();
    outError.clear();
    if (wav.empty() || wav.size() > 8 * 1024 * 1024 || sessionId.empty()) {
        outError = "Audio submission is empty or exceeds the 8 MiB limit.";
        return false;
    }

    HINTERNET session = WinHttpOpen(
        L"GuptNativeAI/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0
    );
    if (!session) {
        outError = "Could not initialize local AI WebSocket client.";
        return false;
    }
    WinHttpSetTimeouts(session, 3000, 5000, 120000, 120000);

    HINTERNET connection = WinHttpConnect(session, L"127.0.0.1", 8765, 0);
    HINTERNET request = connection ? WinHttpOpenRequest(
        connection, L"GET", L"/audio/ws", NULL, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, 0
    ) : NULL;
    if (!request) {
        outError = "Could not open the local AI audio endpoint.";
        if (connection) WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    if (!WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, NULL, 0)) {
        outError = "Windows WebSocket upgrade is unavailable.";
        WinHttpCloseHandle(request);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    const std::wstring headers = L"Authorization: Bearer " + AiUtf8ToWide(g_AiServiceToken) + L"\r\n";
    BOOL ok = WinHttpSendRequest(
        request, headers.c_str(), static_cast<DWORD>(-1L),
        WINHTTP_NO_REQUEST_DATA, 0, 0, 0
    );
    if (ok) ok = WinHttpReceiveResponse(request, NULL);

    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (ok) {
        WinHttpQueryHeaders(
            request,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &status,
            &statusSize,
            WINHTTP_NO_HEADER_INDEX
        );
    }
    if (!ok || status != 101) {
        outError = "Local AI audio WebSocket handshake failed.";
        WinHttpCloseHandle(request);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET websocket = WinHttpWebSocketCompleteUpgrade(request, 0);
    WinHttpCloseHandle(request);
    if (!websocket) {
        outError = "Could not complete the local AI audio WebSocket upgrade.";
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    DWORD sendResult = WinHttpWebSocketSend(
        websocket,
        WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE,
        const_cast<char*>(wav.data()),
        static_cast<DWORD>(wav.size())
    );
    if (sendResult == NO_ERROR) {
        const std::string endMessage =
            "{\"type\":\"audio.end\",\"protocol_version\":1,\"session_id\":\"" +
            AiJsonEscape(sessionId) + "\",\"content_type\":\"audio/wav\"}";
        sendResult = WinHttpWebSocketSend(
            websocket,
            WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
            const_cast<char*>(endMessage.data()),
            static_cast<DWORD>(endMessage.size())
        );
    }

    std::string response;
    if (sendResult == NO_ERROR) {
        char buffer[8192];
        bool completeMessage = false;
        while (!completeMessage && response.size() < 256 * 1024) {
            DWORD bytesRead = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE bufferType = WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE;
            DWORD receiveResult = WinHttpWebSocketReceive(
                websocket, buffer, sizeof(buffer), &bytesRead, &bufferType
            );
            if (receiveResult != NO_ERROR) {
                outError = "Could not receive the AI audio response.";
                break;
            }
            if (bufferType == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                outError = "AI audio connection closed before returning a result.";
                break;
            }
            response.append(buffer, bytesRead);
            completeMessage = (bufferType == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE);
        }
        if (!completeMessage && outError.empty()) {
            outError = "AI audio response exceeded the 256 KiB limit.";
        }
    } else {
        outError = "Could not send audio to the local AI backend.";
    }

    WinHttpWebSocketClose(websocket, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0);
    WinHttpCloseHandle(websocket);
    WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);

    if (!outError.empty()) return false;

    std::string statusText;
    ExtractJsonStringAfterKey(response, "status", 0, statusText);
    if (statusText != "completed") {
        if (statusText == "ignored") {
            ExtractJsonStringAfterKey(response, "transcript", 0, outTranscript);
            outError = "No actionable question was detected in the transcript.";
        } else {
            ExtractJsonStringAfterKey(response, "message", 0, outError);
            if (outError.empty()) outError = "AI audio processing failed.";
        }
        return false;
    }

    if (!ExtractJsonStringAfterKey(response, "transcript", 0, outTranscript) ||
        !ExtractJsonStringAfterKey(response, "response", 0, outAnswer)) {
        outError = "AI audio response was missing its transcript or answer.";
        return false;
    }
    return true;
}

static void CreateAiSessionAsync(HWND hWnd) {
    g_AiSessionReady = false;
    const std::string oldSession = g_AiSessionId;
    g_AiSessionId.clear();
    std::thread([hWnd, oldSession]() {
        auto* result = new AiSessionResult();
        DWORD status = 0;
        std::string response, error;
        const std::wstring auth = AiLocalAuthHeaders();

        if (!oldSession.empty()) {
            const std::wstring deletePath = L"/sessions/" + AiUtf8ToWide(oldSession);
            DWORD ignoredStatus = 0;
            std::string ignoredResponse, ignoredError;
            WinHttpLocalRequest(L"DELETE", deletePath.c_str(), auth.c_str(), nullptr, 0,
                                ignoredStatus, ignoredResponse, ignoredError);
        }

        const std::string body = "{\"resume\":\"\",\"job_description\":\"\",\"instructions\":\"\"}";
        if (!WinHttpLocalRequest(L"POST", L"/sessions", auth.c_str(), body.data(),
                                 static_cast<DWORD>(body.size()), status, response, error)) {
            result->error = error;
        } else if (status != 201 ||
                   !ExtractJsonStringAfterKey(response, "session_id", 0, result->sessionId) ||
                   result->sessionId.empty()) {
            result->error = AiHttpError(response, status);
        } else {
            result->ok = true;
        }

        if (IsWindow(hWnd)) {
            PostMessageW(hWnd, WM_APP_AI_SESSION_READY, 0, reinterpret_cast<LPARAM>(result));
        } else {
            delete result;
        }
    }).detach();
}

static void ConfigureAiProviderAsync(HWND hWnd) {
    const std::string provider = GetAiProviderName(g_AiProviderIdx);
    const std::string model = GetAiCurrentModelName();
    const std::string apiKey = (g_AiProviderIdx == 1) ? g_AiGeminiKey : g_AiOpenAiKey;
    const std::string sttKey = g_AiOpenAiKey;
    if (apiKey.empty()) {
        g_AiProviderReady = false;
        g_AiStatusIsError = true;
        g_AiLastStatus = (g_AiProviderIdx == 1)
            ? "Add your Gemini API key using API Keys."
            : "Add your OpenAI API key using API Keys.";
        InvalidateRect(hWnd, NULL, FALSE);
        return;
    }

    g_AiProviderReady = false;
    g_AiStatusIsError = false;
    g_AiLastStatus = "Configuring AI provider...";
    InvalidateRect(hWnd, NULL, FALSE);

    std::thread([hWnd, provider, model, apiKey, sttKey]() {
        auto* result = new AiAsyncResult();
        const std::string body =
            "{\"provider\":\"" + AiJsonEscape(provider) +
            "\",\"model\":\"" + AiJsonEscape(model) +
            "\",\"api_key\":\"" + AiJsonEscape(apiKey) +
            "\",\"stt_api_key\":\"" + AiJsonEscape(sttKey) + "\"}";
        const std::wstring headers = AiLocalAuthHeaders();
        DWORD status = 0;
        std::string response, error;
        if (!WinHttpLocalRequest(L"POST", L"/config/provider", headers.c_str(),
                                 body.data(), static_cast<DWORD>(body.size()),
                                 status, response, error)) {
            result->error = error;
        } else if (status != 200) {
            result->error = AiHttpError(response, status);
        } else {
            result->ok = true;
            result->text = "AI provider ready";
        }

        if (IsWindow(hWnd)) {
            PostMessageW(hWnd, WM_APP_AI_PROVIDER_READY, 0, reinterpret_cast<LPARAM>(result));
        } else {
            delete result;
        }
    }).detach();
}

static bool ExtractAiReply(const std::string& resp, int providerIdx, DWORD status, std::string& outText, std::string& outErr) {
    if (status >= 400 || status == 0) {
        std::string errMsg;
        size_t errPos = FindJsonKeyPos(resp, "error", 0);
        if (errPos != std::string::npos && ExtractJsonStringAfterKey(resp, "message", errPos, errMsg) && !errMsg.empty()) {
            outErr = errMsg;
        } else {
            char eb[96];
            snprintf(eb, sizeof(eb), "API returned HTTP %lu", (unsigned long)status);
            outErr = eb;
        }
        return false;
    }
    if (providerIdx == 1) {
        size_t candPos = FindJsonKeyPos(resp, "candidates", 0);
        if (candPos != std::string::npos) {
            std::string combined;
            size_t scan = candPos;
            std::string part;
            size_t next = 0;
            while (ExtractJsonStringAfterKey(resp, "text", scan, part, &next)) {
                if (!part.empty()) {
                    if (!combined.empty()) combined += "\n";
                    combined += part;
                }
                scan = next;
            }
            if (!combined.empty()) {
                outText = combined;
                return true;
            }
        }
    } else {
        size_t chPos = FindJsonKeyPos(resp, "choices", 0);
        if (chPos != std::string::npos) {
            size_t msgPos = FindJsonKeyPos(resp, "message", chPos);
            size_t from = (msgPos != std::string::npos) ? msgPos : chPos;
            if (ExtractJsonStringAfterKey(resp, "content", from, outText) && !outText.empty()) {
                return true;
            }
        }
    }
    outErr = "Empty response from AI API";
    return false;
}

struct AiFallbackMetrics {
    float s;
    float pad;
    float innerW;
    float hdrH;
    float newBtnX, apiBtnX, colBtnX, hdrBtnY, hdrBtnH, newBtnW, apiBtnW, colBtnW;
    float segY, segH, tabW, tabH, tabY, segPad;
    float ddY, ddH, ddGap, ddWs[3];
    float stY, stH;
    float cardY, cardH;
    float chipY, chipH;
    float footH;
    float promptH;
    float footY;
    float promptY;
    RECT boxRect;
    RECT editRect;
    RECT cardRect;
};

static AiFallbackMetrics ComputeAiFallbackMetrics(HDC hdc, int px, int py, int pw, int ph) {
    AiFallbackMetrics m{};
    float s = GetSidebarScale(hdc, ph);
    if (pw < (int)(380.0f * s)) {
        float ws = (float)pw / 380.0f;
        if (ws < 0.72f) ws = 0.72f;
        if (ws < s) s = ws;
    }
    m.s = s;
    m.pad = 14.0f * s;
    m.innerW = (float)pw - m.pad * 2.0f;

    float x0 = (float)px;
    float y0 = (float)py;
    m.hdrH = 50.0f * s;
    m.colBtnW = 28.0f * s; m.apiBtnW = 68.0f * s; m.newBtnW = 82.0f * s; m.hdrBtnH = 28.0f * s;
    m.hdrBtnY = y0 + (m.hdrH - m.hdrBtnH) * 0.5f;
    m.colBtnX = x0 + (float)pw - m.pad - m.colBtnW;
    m.apiBtnX = m.colBtnX - 6.0f * s - m.apiBtnW;
    m.newBtnX = m.apiBtnX - 6.0f * s - m.newBtnW;

    m.segY = y0 + m.hdrH;
    m.segH = 40.0f * s;
    m.segPad = 4.0f * s;
    m.tabW = (m.innerW - m.segPad * 2.0f) / 2.0f;
    m.tabH = m.segH - m.segPad * 2.0f;
    m.tabY = m.segY + m.segPad;

    m.ddY = m.segY + m.segH + 10.0f * s;
    m.ddH = 32.0f * s;
    m.ddGap = 8.0f * s;
    m.ddWs[0] = (m.innerW - m.ddGap * 2.0f) * 0.28f;
    m.ddWs[1] = (m.innerW - m.ddGap * 2.0f) * 0.34f;
    m.ddWs[2] = m.innerW - m.ddGap * 2.0f - m.ddWs[0] - m.ddWs[1];

    m.stY = m.ddY + m.ddH + 8.0f * s;
    m.stH = 20.0f * s;
    m.cardY = m.stY + m.stH + 8.0f * s;

    m.footH = 38.0f * s;
    m.promptH = 64.0f * s;
    float bottomPad = 14.0f * s;
    m.footY = y0 + (float)ph - bottomPad - m.footH;
    m.promptY = m.footY - 10.0f * s - m.promptH;

    bool hasShot = !g_AiAttachedJpeg.empty();
    m.chipH = hasShot ? (24.0f * s) : 0.0f;
    float chipGap = hasShot ? (8.0f * s) : 0.0f;
    m.chipY = m.promptY - chipGap - m.chipH;
    m.cardH = (m.promptY - chipGap - m.chipH - 10.0f * s) - m.cardY;

    float bx = x0 + m.pad;
    float by = m.promptY;
    m.boxRect = { (LONG)bx, (LONG)by, (LONG)(bx + m.innerW), (LONG)(by + m.promptH) };
    float ix = 12.0f * s;
    float iy = 10.0f * s;
    float rightReserve = 44.0f * s; // Leave bottom-right space inside prompt box for the Mic button
    m.editRect = { (LONG)(bx + ix), (LONG)(by + iy), (LONG)(bx + m.innerW - rightReserve), (LONG)(by + m.promptH - iy) };
    m.cardRect = { (LONG)bx, (LONG)m.cardY, (LONG)(bx + m.innerW), (LONG)(m.cardY + (std::max)(0.0f, m.cardH)) };
    return m;
}

static std::string FormatAiDisplayText(const std::string& raw) {
    std::string out;
    out.reserve(raw.size() + 32);
    size_t i = 0;
    bool lineStart = true;
    while (i < raw.size()) {
        if (raw[i] == '\r') { ++i; continue; }
        if (raw[i] == '\n') {
            out.push_back('\n');
            lineStart = true;
            ++i;
            continue;
        }
        if (lineStart) {
            if (raw.compare(i, 3, "```") == 0) {
                size_t nl = raw.find('\n', i);
                std::string lang = AiTrim((nl == std::string::npos) ? raw.substr(i + 3) : raw.substr(i + 3, nl - (i + 3)));
                if (!lang.empty()) {
                    out += "[" + lang + "]\n";
                }
                if (nl == std::string::npos) break;
                i = nl + 1;
                lineStart = true;
                continue;
            }
            size_t h = i;
            while (h < raw.size() && raw[h] == '#') ++h;
            if (h > i && h <= i + 4 && h < raw.size() && raw[h] == ' ') {
                i = h + 1;
                lineStart = false;
                continue;
            }
            if ((raw[i] == '-' || raw[i] == '*') && i + 1 < raw.size() && raw[i + 1] == ' ') {
                out += "\xE2\x80\xA2 "; // UTF-8 bullet
                i += 2;
                lineStart = false;
                continue;
            }
        }
        if (i + 1 < raw.size() && raw[i] == '*' && raw[i + 1] == '*') {
            i += 2;
            lineStart = false;
            continue;
        }
        if (raw[i] == '`' && i + 1 < raw.size() && raw[i + 1] != '`') {
            ++i;
            lineStart = false;
            continue;
        }
        out.push_back(raw[i]);
        lineStart = false;
        ++i;
    }
    return AiTrim(out);
}

static bool CopyUtf8ToClipboard(HWND hWnd, const std::string& utf8) {
    if (utf8.empty()) return false;
    std::wstring w = AiUtf8ToWide(utf8);
    if (w.empty() || !OpenClipboard(hWnd)) return false;
    EmptyClipboard();
    size_t bytes = (w.size() + 1) * sizeof(wchar_t);
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hg) {
        void* dst = GlobalLock(hg);
        if (dst) {
            memcpy(dst, w.c_str(), bytes);
            GlobalUnlock(hg);
            SetClipboardData(CF_UNICODETEXT, hg);
        } else {
            GlobalFree(hg);
        }
    }
    CloseClipboard();
    return hg != NULL;
}

static bool ShouldShowAiChatCards() {
    if (g_AiFallbackTab == 1) return !g_AiMessages.empty() || g_AiBusy.load();
    if (g_AiFallbackTab == 0) return !g_AiTranscriptText.empty();
    if (g_AiFallbackTab == 2) {
        if (g_AiBusy.load()) return true;
        for (const auto& t : g_AiMessages) {
            if (t.role != "user") return true;
        }
    }
    return false;
}

static void LayoutAiPromptEdit(HWND hWnd) {
    bool childActive = (g_AiChildHwnd != NULL && IsWindow(g_AiChildHwnd));
    bool show = (g_EnableAiPanel && g_AiPanelVisible && !childActive);
    int vw = GetViewerWidth();
    int px = vw + kSplitterWidth;
    int pw = g_WinW - px;
    int ph = g_WinH;
    if (!show || pw < 80 || ph < 80) {
        if (g_hAiPromptEdit && IsWindow(g_hAiPromptEdit)) {
            if (GetFocus() == g_hAiPromptEdit) SetFocus(hWnd);
            ShowWindow(g_hAiPromptEdit, SW_HIDE);
        }
        g_AiPromptBoxRect = {0,0,0,0};
        g_AiCardRect = {0,0,0,0};
        return;
    }

    HDC hdc = GetDC(hWnd);
    AiFallbackMetrics m = ComputeAiFallbackMetrics(hdc, px, 0, pw, ph);
    if (hdc) ReleaseDC(hWnd, hdc);
    g_AiCardRect = m.cardRect;

    if (std::abs(m.s - g_LastAiPromptScale) > 0.02f || !g_AiPromptFont) {
        int fh = (std::max)(11, (int)(13.0f * m.s + 0.5f));
        HFONT newFont = CreateFontW(
            -fh, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI"
        );
        if (newFont) {
            if (g_hAiPromptEdit && IsWindow(g_hAiPromptEdit)) SendMessageW(g_hAiPromptEdit, WM_SETFONT, (WPARAM)newFont, TRUE);
            if (g_AiPromptFont) DeleteObject(g_AiPromptFont);
            g_AiPromptFont = newFont;
            g_LastAiPromptScale = m.s;
        }
    }

    if (g_hAiPromptEdit && IsWindow(g_hAiPromptEdit)) {
        int ew = m.editRect.right - m.editRect.left;
        int eh = m.editRect.bottom - m.editRect.top;
        if (ew >= 20 && eh >= 14) {
            g_AiPromptBoxRect = m.boxRect;
            SetWindowPos(g_hAiPromptEdit, HWND_TOP, m.editRect.left, m.editRect.top, ew, eh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        } else {
            ShowWindow(g_hAiPromptEdit, SW_HIDE);
            g_AiPromptBoxRect = {0,0,0,0};
        }
    }
}

static void SyncAiOutputEditText(HWND hWnd, bool scrollToBottom = true) {
    if (scrollToBottom) g_AiScrollPendingBottom = true;
    LayoutAiPromptEdit(hWnd);
    InvalidateRect(hWnd, NULL, FALSE);
}

static void LayoutAiPanel(HWND hWnd, bool force = false) {
    int vw = GetViewerWidth();
    int sbW = GetSidebarWidth(hWnd, vw, g_WinH);
    g_SidebarX = g_SidebarOpen ? (std::max)(0, vw - sbW) : vw;
    LayoutAiPromptEdit(hWnd);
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

static LRESULT CALLBACK AiPromptEditProc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_SETFOCUS) {
        ClearViewerFocus(GetParent(hw));
        LRESULT r = CallWindowProcW(g_OrigAiPromptEditProc, hw, msg, wp, lp);
        InvalidateRect(hw, NULL, FALSE);
        return r;
    }
    if (msg == WM_KILLFOCUS) {
        LRESULT r = CallWindowProcW(g_OrigAiPromptEditProc, hw, msg, wp, lp);
        InvalidateRect(hw, NULL, FALSE);
        return r;
    }
    if (msg == WM_KEYDOWN) {
        if ((GetKeyState(VK_CONTROL) & 0x8000) && wp == 'A') {
            SendMessageW(hw, EM_SETSEL, 0, -1);
            return 0;
        }
        if (wp == VK_RETURN && !(GetKeyState(VK_SHIFT) & 0x8000) && !(GetKeyState(VK_CONTROL) & 0x8000)) {
            SendAiPrompt(GetParent(hw));
            return 0;
        }
    }
    if (msg == WM_CHAR) {
        if (wp == 1) return 0; // Suppress bell on Ctrl+A
        if (wp == '\r' && !(GetKeyState(VK_SHIFT) & 0x8000) && !(GetKeyState(VK_CONTROL) & 0x8000)) {
            return 0;
        }
    }
    if (msg == WM_PAINT) {
        LRESULT r = CallWindowProcW(g_OrigAiPromptEditProc, hw, msg, wp, lp);
        if (GetWindowTextLengthW(hw) == 0) {
            bool focused = (GetFocus() == hw);
            if (focused) HideCaret(hw);
            HDC dc = GetDC(hw);
            if (dc) {
                RECT rc{};
                GetClientRect(hw, &rc);
                HFONT oldF = g_AiPromptFont ? (HFONT)SelectObject(dc, g_AiPromptFont) : NULL;
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, RGB(100, 116, 139));
                RECT txtRc = { rc.left + 2, rc.top, rc.right, rc.bottom };
                DrawTextW(dc, L"Live transcript appears here \u2014 edit or type a prompt before sending...", -1, &txtRc, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX);
                if (oldF) SelectObject(dc, oldF);
                ReleaseDC(hw, dc);
            }
            if (focused) ShowCaret(hw);
        }
        return r;
    }
    return CallWindowProcW(g_OrigAiPromptEditProc, hw, msg, wp, lp);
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
    if (!g_EnableAiPanel || !g_AiPanelVisible) return false;
    if (g_hAiPromptEdit && IsWindow(g_hAiPromptEdit)) {
        HWND curFocus = GetFocus();
        if (curFocus == g_hAiPromptEdit || IsChild(g_hAiPromptEdit, curFocus) == TRUE) {
            return true;
        }
    }
    if (!g_AiChildHwnd || !IsWindow(g_AiChildHwnd)) return false;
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
    // Use the native AI panel by default. The separately packaged Tkinter
    // companion has a different layout and hides the native provider/model/API UI.
    // Set GUPT_AI_PANEL_MODE=companion to opt into that alternate panel.
    char panelMode[32] = {};
    DWORD panelModeLen = GetEnvironmentVariableA("GUPT_AI_PANEL_MODE", panelMode, sizeof(panelMode));
    if (panelModeLen == 0 || panelModeLen >= sizeof(panelMode) ||
        strcmp(panelMode, "companion") != 0) {
        return NULL;
    }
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
        if (!g_IsConnected) return;
        if (!m.empty() && m[0] == static_cast<uint8_t>(shared::MessageType::FrameAck)) {
            for (auto& old : g_EvQueue)
                if (!old.empty() && old[0] == m[0]) { old = std::move(m); return; }
        }
        if (g_EvQueue.size() < 64) g_EvQueue.push_back(std::move(m));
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

// ── Host: small red dot shown while the client is recording ──────────────────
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
    core::input::InputInjector injector;
    core::capture::ScreenCapturer capturer;
    if (!capturer.Initialize()) {
        const std::string detail = capturer.GetLastError();
        const std::string message = "GUPT could not initialize desktop capture. Remote hosting cannot start.\r\n\r\n" +
            (detail.empty() ? std::string("No additional diagnostic information is available.") : detail);
        MessageBoxA(NULL, message.c_str(), "GUPT Host Error", MB_OK | MB_ICONERROR);
        return;
    }
    RECT capturedMonitorBounds{};
    if (!capturer.GetDesktopBounds(capturedMonitorBounds) || !injector.Initialize(capturedMonitorBounds)) {
        MessageBoxA(NULL, "GUPT could not determine the captured monitor bounds. Remote input cannot be mapped safely.", "GUPT Host Error", MB_OK | MB_ICONERROR);
        return;
    }
    std::thread(PowerKeepAwakeLoop).detach();

    std::thread(RecBannerThread).detach();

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
            ShowRecordingNotice(false);
            std::lock_guard<std::mutex> queue(g_SendMtx);
            g_SendQueue.clear(); g_PendingFrame.clear();
        }
    };
    auto handle = [&](int link, shared::MessageType t, const std::vector<uint8_t>& p, auto send) {
        if(t == shared::MessageType::Disconnect) { clearConsent(link); return; }
        std::lock_guard<std::mutex> lock(g_HostConsent);
        if(t == shared::MessageType::ConnectRequest) {
            if (p.size() != sizeof(shared::ConnectRequest)) return;
            const bool accepted = g_HostLink == 0 &&
                MessageBoxA(NULL, link == 1 ? "Remote client is requesting access on LAN. Allow?" :
                    "Remote client is requesting access via Internet. Allow?", "Gupt Security",
                    MB_YESNO|MB_ICONQUESTION|MB_SETFOREGROUND) == IDYES;
            shared::ConnectResponse res = {accepted, "OK"};
            if (send(shared::SerializeMessage(shared::MessageType::ConnectResponse, res)) && accepted) {
                std::lock_guard<std::mutex> queue(g_SendMtx);
                g_SendQueue.clear(); g_PendingFrame.clear();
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
        } else if (t == shared::MessageType::RecordingState) {
            bool isRecording = false;
            if (shared::ParseRecordingState(p, isRecording)) {
                ShowRecordingNotice(isRecording);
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
    if (g_RemoteFrameDecoder.Process(
        packet,
        g_FrameMutex,
        g_LatestFrame,
        g_FrameW,
        g_FrameH,
        g_FrameDirty
    )) {
        g_FrameSeq.fetch_add(1, std::memory_order_relaxed);
    }
}

LRESULT CALLBACK KbdHookProc(int code, WPARAM wp, LPARAM lp);

// ── Client-side recording (PR #10) ──────────────────────────────────────────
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
    PushEv(gupt::shared::SerializeRecordingState(on));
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
    auto setError = [](const std::string& n) { std::lock_guard<std::mutex> lk(g_RecMtx); g_RecError = n; };

    // Audio is driven by the wall clock (anchored to the recorder's start), so it stays in step with the video.
    auto pumpAudio = [&]() -> bool {
        if(!g_RecHasAudio) return true;
        uint64_t target = (GetTickCount64() - rec.StartTick()) * 48;      // 48 kHz frames that should exist by now
        uint64_t written = rec.AudioFrames();
        if(target <= written + 480) return true;                         // write in chunks of >= 10 ms
        uint32_t n = (uint32_t)std::min<uint64_t>(target - written, 48000);
        abuf.resize((size_t)n * 2);
        audio.Pull(abuf.data(), n);
        if(!rec.WriteAudio(abuf.data(), n)) {
            setError("Audio recording failed: " + rec.LastError());
            return false;
        }
        return true;
    };
    auto finish = [&](bool resetSeq) {
        const bool finalized = rec.Stop();
        if(!finalized && !rec.LastError().empty()) {
            setError("Could not finalize recording: " + rec.LastError());
        }
        audio.Stop(); g_RecActive = false; g_RecHasAudio = false;
        if(resetSeq) seqAtStop = g_FrameSeq;
        NotifyHostRecording(false);
    };

    while(!g_RecQuit) {
        bool want = g_RecEnabled && g_IsConnected;
        if(rec.IsActive()) {
            if(!want) {
                finish(true);
            } else if(!pumpAudio()) {
                g_RecEnabled = false;
                finish(true);
            } else {
                grabFrame();
                if(snap.size() < (size_t)sw * sh * 4 || (sw & ~1u) != rec.Width() || (sh & ~1u) != rec.Height()) {
                    finish(false);
                } else if(!rec.WriteFrame(snap.data(), sw, sh)) {
                    setError("Video recording failed: " + rec.LastError());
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
                    if(!rec.WriteFrame(snap.data(), sw, sh)) {
                        setError("Initial video frame failed: " + rec.LastError());
                        g_RecEnabled = false;
                        finish(true);
                    }
                } else {
                    audio.Stop();
                    setError("Could not start: " + rec.LastError());
                    g_RecEnabled = false; NotifyHostRecording(false);
                }
            } else audio.Stop();
        }
        Sleep(1000 / kFps);
    }
    if(rec.IsActive()) finish(true);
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

// ── Modern Sidebar & Launcher GDI+ Helpers ──────────────────────────────────
static void AddRoundRectPath(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r, bool leftOnly = false) {
    float d = r * 2.0f;
    if (d > w) d = w;
    if (d > h) d = h;
    if (leftOnly) {
        path.AddArc(x, y, d, d, 180.0f, 90.0f);
        path.AddLine(x + r, y, x + w, y);
        path.AddLine(x + w, y, x + w, y + h);
        path.AddLine(x + w, y + h, x + r, y + h);
        path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
        path.CloseFigure();
        return;
    }
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

static void FillRoundRectGdip(Gdiplus::Graphics& g, float x, float y, float w, float h, float r,
                              Gdiplus::Color fill, Gdiplus::Color border, float borderW = 1.0f, bool leftOnly = false) {
    Gdiplus::GraphicsPath path;
    AddRoundRectPath(path, x, y, w, h, r, leftOnly);
    if (fill.GetAlpha() > 0) {
        Gdiplus::SolidBrush br(fill);
        g.FillPath(&br, &path);
    }
    if (borderW > 0.0f && border.GetAlpha() > 0) {
        Gdiplus::Pen pen(border, borderW);
        pen.SetAlignment(Gdiplus::PenAlignmentInset);
        g.DrawPath(&pen, &path);
    }
}

static RECT ToRect(float x, float y, float w, float h) {
    return { (LONG)x, (LONG)y, (LONG)(x + w), (LONG)(y + h) };
}

static float GetSidebarScale(HDC hdc, int winH) {
    float s = hdc ? ((float)GetDeviceCaps(hdc, LOGPIXELSX) / 96.0f) : 1.0f;
    if (s < 1.0f) s = 1.0f;
    if (s > 1.75f) s = 1.75f;
    if (winH > 0 && 540.0f * s > (float)winH) {
        s = (float)winH / 540.0f;
        if (s < 0.80f) s = 0.80f;
    }
    return s;
}

static int GetSidebarWidth(HWND hWnd, int winW, int winH) {
    HDC hdc = GetDC(hWnd);
    float dpi = hdc ? ((float)GetDeviceCaps(hdc, LOGPIXELSX) / 96.0f) : 1.0f;
    if (dpi < 1.0f) dpi = 1.0f;
    if (dpi > 1.75f) dpi = 1.75f;
    if (hdc) ReleaseDC(hWnd, hdc);
    (void)winH;
    int w = (int)(310.0f * dpi);
    if (winW > 60 && w > winW - 60) w = winW - 60;
    return w;
}

static void DrawSidebarVectorIcon(Gdiplus::Graphics& g, int kind, float cx, float cy, Gdiplus::Color col, float scale = 1.0f) {
    Gdiplus::GraphicsState st = g.Save();
    g.TranslateTransform(cx, cy);
    g.ScaleTransform(scale, scale);

    Gdiplus::Pen pen(col, 1.75f);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    pen.SetLineJoin(Gdiplus::LineJoinRound);

    switch (kind) {
    case 0:
        g.DrawArc(&pen, -6.0f, -5.5f, 12.0f, 12.0f, -55.0f, 290.0f);
        g.DrawLine(&pen, 0.0f, -7.5f, 0.0f, -1.0f);
        break;
    case 1: {
        float s = 6.0f, b = 3.5f;
        g.DrawLine(&pen, -s, -s + b, -s, -s); g.DrawLine(&pen, -s, -s, -s + b, -s);
        g.DrawLine(&pen, s - b, -s, s, -s); g.DrawLine(&pen, s, -s, s, -s + b);
        g.DrawLine(&pen, -s, s - b, -s, s); g.DrawLine(&pen, -s, s, -s + b, s);
        g.DrawLine(&pen, s - b, s, s, s); g.DrawLine(&pen, s, s, s, s - b);
        break;
    }
    case 2:
        g.DrawLine(&pen, -3.0f, -5.5f, 3.0f, -5.5f);
        g.DrawLine(&pen, -2.2f, -5.5f, -3.0f, -0.5f);
        g.DrawLine(&pen, 2.2f, -5.5f, 3.0f, -0.5f);
        g.DrawLine(&pen, -4.8f, -0.5f, 4.8f, -0.5f);
        g.DrawLine(&pen, 0.0f, -0.5f, 0.0f, 5.8f);
        break;
    case 3:
        g.DrawLine(&pen, -4.5f, -4.5f, 4.5f, 4.5f);
        g.DrawLine(&pen, 4.5f, -4.5f, -4.5f, 4.5f);
        break;
    case 4:
        FillRoundRectGdip(g, -7.0f, -4.5f, 14.0f, 10.0f, 2.2f, Gdiplus::Color(0,0,0,0), col, 1.6f);
        g.DrawLine(&pen, -3.0f, -4.5f, -1.8f, -6.5f);
        g.DrawLine(&pen, -1.8f, -6.5f, 1.8f, -6.5f);
        g.DrawLine(&pen, 1.8f, -6.5f, 3.0f, -4.5f);
        g.DrawEllipse(&pen, -2.4f, -1.9f, 4.8f, 4.8f);
        break;
    case 5:
        FillRoundRectGdip(g, -2.4f, -6.5f, 4.8f, 8.2f, 2.4f, Gdiplus::Color(0,0,0,0), col, 1.6f);
        g.DrawArc(&pen, -4.8f, -3.2f, 9.6f, 8.2f, 0.0f, 180.0f);
        g.DrawLine(&pen, 0.0f, 5.0f, 0.0f, 7.2f);
        g.DrawLine(&pen, -2.6f, 7.2f, 2.6f, 7.2f);
        break;
    case 6:
        FillRoundRectGdip(g, -6.0f, -3.0f, 12.0f, 8.5f, 2.5f, Gdiplus::Color(0,0,0,0), col, 1.6f);
        g.DrawLine(&pen, 0.0f, -3.0f, 0.0f, -6.2f);
        g.DrawEllipse(&pen, -1.2f, -7.6f, 2.4f, 2.4f);
        g.DrawEllipse(&pen, -3.0f, 0.2f, 1.4f, 1.4f);
        g.DrawEllipse(&pen, 1.6f, 0.2f, 1.4f, 1.4f);
        break;
    case 7: {
        Gdiplus::PointF pts[7] = {
            {-6.5f, -5.2f}, {6.5f, -5.2f}, {6.5f, 3.2f},
            {-1.5f, 3.2f}, {-4.8f, 6.2f}, {-4.2f, 3.2f}, {-6.5f, 3.2f}
        };
        g.DrawPolygon(&pen, pts, 7);
        break;
    }
    case 8:
        g.DrawLine(&pen, -4.0f, 2.0f, 0.0f, -2.0f);
        g.DrawLine(&pen, 0.0f, -2.0f, 4.0f, 2.0f);
        break;
    case 9:
        g.DrawLine(&pen, -4.0f, -2.0f, 0.0f, 2.0f);
        g.DrawLine(&pen, 0.0f, 2.0f, 4.0f, -2.0f);
        break;
    case 10:
        g.DrawLine(&pen, 2.5f, -4.5f, -2.5f, 0.0f);
        g.DrawLine(&pen, -2.5f, 0.0f, 2.5f, 4.5f);
        break;
    case 11:
        g.DrawLine(&pen, -2.5f, -4.5f, 2.5f, 0.0f);
        g.DrawLine(&pen, 2.5f, 0.0f, -2.5f, 4.5f);
        break;
    case 12: // Hamburger (≡)
        g.DrawLine(&pen, -5.5f, -4.0f, 5.5f, -4.0f);
        g.DrawLine(&pen, -5.5f,  0.0f, 5.5f,  0.0f);
        g.DrawLine(&pen, -5.5f,  4.0f, 5.5f,  4.0f);
        break;
    case 13: { // 4-point AI Sparkle
        Gdiplus::PointF pts[8] = {
            {0.0f, -7.0f}, {2.0f, -2.0f}, {7.0f, 0.0f}, {2.0f, 2.0f},
            {0.0f, 7.0f},  {-2.0f, 2.0f}, {-7.0f, 0.0f}, {-2.0f, -2.0f}
        };
        g.DrawPolygon(&pen, pts, 8);
        break;
    }
    case 14: { // Paper plane (Send)
        Gdiplus::PointF pts[3] = { {-5.5f, -4.5f}, {6.5f, 0.0f}, {-5.5f, 4.5f} };
        g.DrawPolygon(&pen, pts, 3);
        g.DrawLine(&pen, -5.5f, 0.0f, 1.0f, 0.0f);
        break;
    }
    }
    g.Restore(st);
}

static void DrawTextGdipWrap(Gdiplus::Graphics& g, const wchar_t* text, float x, float y, float w, float h,
                             const Gdiplus::Font& font, Gdiplus::Color col, Gdiplus::StringAlignment hAlign, Gdiplus::StringAlignment vAlign = Gdiplus::StringAlignmentCenter) {
    Gdiplus::SolidBrush br(col);
    Gdiplus::StringFormat fmt;
    fmt.SetAlignment(hAlign);
    fmt.SetLineAlignment(vAlign);
    fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisWord);
    Gdiplus::RectF rc(x, y, w, h);
    g.DrawString(text, -1, &font, rc, &fmt, &br);
}

static void DrawTextGdip(Gdiplus::Graphics& g, const wchar_t* text, float x, float y, float w, float h,
                         const Gdiplus::Font& font, Gdiplus::Color col, Gdiplus::StringAlignment hAlign, Gdiplus::StringAlignment vAlign = Gdiplus::StringAlignmentCenter) {
    Gdiplus::SolidBrush br(col);
    Gdiplus::StringFormat fmt;
    fmt.SetAlignment(hAlign);
    fmt.SetLineAlignment(vAlign);
    fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    Gdiplus::RectF rc(x, y, w, h);
    g.DrawString(text, -1, &font, rc, &fmt, &br);
}

static void DrawSidebarUI(HDC hdc, int winW, int winH) {
    if (winW <= 0 || winH <= 0) return;
    const float s = GetSidebarScale(hdc, winH);

    Gdiplus::Graphics g(hdc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

    const float sx = (float)g_SidebarX;
    const float sw = (float)(winW - g_SidebarX);
    const float tabW = 24.0f * s, tabH = 64.0f * s;
    const float tabX = sx - tabW;
    const float tabY = (winH - tabH) * 0.5f;
    g_TabRect = ToRect(tabX, tabY, tabW, tabH);

    Gdiplus::Color tabBg = (g_SbHover == SB_HOVER_TAB) ? Gdiplus::Color(255, 241, 245, 249) : Gdiplus::Color(248, 255, 255, 255);
    FillRoundRectGdip(g, tabX, tabY, tabW + 1.0f, tabH, 8.0f * s, tabBg, Gdiplus::Color(255, 203, 213, 225), 1.0f, true);
    DrawSidebarVectorIcon(g, g_SidebarOpen ? 11 : 12, tabX + tabW * 0.5f, tabY + tabH * 0.5f, Gdiplus::Color(255, 51, 65, 85), 1.0f * s);

    if (g_SidebarX >= winW) return;

    for (int i = 0; i < 6; ++i) {
        Gdiplus::Pen sp(Gdiplus::Color((BYTE)(20 - i * 3), 15, 23, 42), 1.0f);
        g.DrawLine(&sp, sx - (float)(i + 1), 0.0f, sx - (float)(i + 1), (float)winH);
    }

    Gdiplus::SolidBrush whiteBr(Gdiplus::Color(255, 255, 255, 255));
    g.FillRectangle(&whiteBr, sx, 0.0f, sw, (float)winH);
    Gdiplus::Pen borderPen(Gdiplus::Color(255, 229, 231, 235), 1.0f);
    g.DrawLine(&borderPen, sx, 0.0f, sx, (float)winH);

    Gdiplus::FontFamily ff(L"Segoe UI");
    Gdiplus::FontFamily ffSemi(L"Segoe UI Semibold");
    const Gdiplus::FontFamily& ffMed = ffSemi.IsAvailable() ? ffSemi : ff;
    const int medFallbackStyle = ffSemi.IsAvailable() ? Gdiplus::FontStyleRegular : Gdiplus::FontStyleBold;

    Gdiplus::Font fHeader(&ff, 15.5f * s, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font fSection(&ffMed, 13.0f * s, medFallbackStyle, Gdiplus::UnitPixel);
    Gdiplus::Font fBtn(&ffMed, 13.5f * s, medFallbackStyle, Gdiplus::UnitPixel);
    Gdiplus::Font fRow(&ffMed, 14.0f * s, medFallbackStyle, Gdiplus::UnitPixel);
    Gdiplus::Font fBadge(&ffMed, 12.0f * s, medFallbackStyle, Gdiplus::UnitPixel);
    Gdiplus::Font fSub(&ff, 12.0f * s, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

    const float pad = 16.0f * s;

    const float hdrH = 48.0f * s;
    g.DrawLine(&borderPen, sx, hdrH, sx + sw, hdrH);

    Gdiplus::Color dotCol = g_IsConnected ? Gdiplus::Color(255, 16, 185, 129) : Gdiplus::Color(255, 245, 158, 11);
    Gdiplus::SolidBrush dotBr(dotCol);
    float dotSz = 8.0f * s;
    g.FillEllipse(&dotBr, sx + pad, (hdrH - dotSz) * 0.5f, dotSz, dotSz);
    DrawTextGdip(g, g_IsConnected ? L"Connected" : L"Connecting...", sx + pad + 14.0f * s, 0.0f, sw - 102.0f * s, hdrH,
                 fHeader, Gdiplus::Color(255, 15, 23, 42), Gdiplus::StringAlignmentNear);

    float iconBtnSz = 28.0f * s;
    float iconBtnY = (hdrH - iconBtnSz) * 0.5f;
    g_SbPinRect = ToRect(sx + sw - 72.0f * s, iconBtnY, iconBtnSz, iconBtnSz);
    g_SbCloseRect = ToRect(sx + sw - 38.0f * s, iconBtnY, iconBtnSz, iconBtnSz);

    if (g_SbPinned || g_SbHover == SB_HOVER_PIN) {
        FillRoundRectGdip(g, (float)g_SbPinRect.left, (float)g_SbPinRect.top, iconBtnSz, iconBtnSz, 6.0f * s,
                          g_SbPinned ? Gdiplus::Color(255, 238, 242, 255) : Gdiplus::Color(255, 241, 245, 249),
                          Gdiplus::Color(0,0,0,0), 0.0f);
    }
    DrawSidebarVectorIcon(g, 2, (float)g_SbPinRect.left + iconBtnSz * 0.5f, hdrH * 0.5f,
                          g_SbPinned ? Gdiplus::Color(255, 79, 70, 229) : Gdiplus::Color(255, 71, 85, 105), 1.0f * s);

    if (g_SbHover == SB_HOVER_CLOSE) {
        FillRoundRectGdip(g, (float)g_SbCloseRect.left, (float)g_SbCloseRect.top, iconBtnSz, iconBtnSz, 6.0f * s,
                          Gdiplus::Color(255, 241, 245, 249), Gdiplus::Color(0,0,0,0), 0.0f);
    }
    DrawSidebarVectorIcon(g, 3, (float)g_SbCloseRect.left + iconBtnSz * 0.5f, hdrH * 0.5f,
                          Gdiplus::Color(255, 71, 85, 105), 1.0f * s);

    const float gap = 10.0f * s;
    const float cardW = (sw - pad * 2.0f - gap) * 0.5f;
    const float cardY = hdrH + 12.0f * s;
    const float cardH = 62.0f * s;

    g_CloseBtnRect = ToRect(sx + pad, cardY, cardW, cardH);
    g_FullscreenBtnRect = ToRect(sx + pad + cardW + gap, cardY, cardW, cardH);

    FillRoundRectGdip(g, (float)g_CloseBtnRect.left, cardY, cardW, cardH, 10.0f * s,
                      (g_SbHover == SB_HOVER_DISCONNECT) ? Gdiplus::Color(255, 254, 226, 226) : Gdiplus::Color(255, 254, 242, 242),
                      Gdiplus::Color(255, 254, 202, 202), 1.0f);
    DrawSidebarVectorIcon(g, 0, sx + pad + cardW * 0.5f, cardY + 20.0f * s, Gdiplus::Color(255, 220, 38, 38), 1.08f * s);
    DrawTextGdip(g, L"Disconnect", sx + pad + 4.0f, cardY + 34.0f * s, cardW - 8.0f, 22.0f * s,
                 fBtn, Gdiplus::Color(255, 220, 38, 38), Gdiplus::StringAlignmentCenter);

    FillRoundRectGdip(g, (float)g_FullscreenBtnRect.left, cardY, cardW, cardH, 10.0f * s,
                      (g_SbHover == SB_HOVER_FULLSCREEN) ? Gdiplus::Color(255, 248, 250, 252) : Gdiplus::Color(255, 255, 255, 255),
                      Gdiplus::Color(255, 203, 213, 225), 1.0f);
    DrawSidebarVectorIcon(g, 1, (float)g_FullscreenBtnRect.left + cardW * 0.5f, cardY + 20.0f * s, Gdiplus::Color(255, 30, 41, 59), 1.08f * s);
    DrawTextGdip(g, g_IsFullscreen ? L"Exit Full-screen" : L"Full-screen",
                 (float)g_FullscreenBtnRect.left + 4.0f, cardY + 34.0f * s, cardW - 8.0f, 22.0f * s,
                 fBtn, Gdiplus::Color(255, 15, 23, 42), Gdiplus::StringAlignmentCenter);

    float y = cardY + cardH + 12.0f * s;
    g.DrawLine(&borderPen, sx, y, sx + sw, y);
    y += 8.0f * s;

    const float secHdrH = 26.0f * s;
    g_SbCaptureHdrRect = ToRect(sx + 8.0f * s, y, sw - 16.0f * s, secHdrH);
    if (g_SbHover == SB_HOVER_CAPTURE_HDR) {
        FillRoundRectGdip(g, sx + 8.0f * s, y, sw - 16.0f * s, secHdrH, 6.0f * s, Gdiplus::Color(255, 248, 250, 252), Gdiplus::Color(0,0,0,0), 0.0f);
    }
    DrawTextGdip(g, L"Capture & Assistant", sx + pad, y, sw - 48.0f * s, secHdrH,
                 fSection, Gdiplus::Color(255, 51, 65, 85), Gdiplus::StringAlignmentNear);
    DrawSidebarVectorIcon(g, g_SbCaptureOpen ? 8 : 9, sx + sw - 22.0f * s, y + secHdrH * 0.5f, Gdiplus::Color(255, 71, 85, 105), 0.95f * s);
    y += secHdrH + 4.0f * s;

    if (g_SbCaptureOpen) {
        const float recH = 40.0f * s;
        const float recW = sw - pad * 2.0f;
        bool recOn = g_RecEnabled.load();
        bool recActive = g_RecActive.load();
        int mode = g_RecAudioMode.load();
        std::string recErr, recNote;
        { std::lock_guard<std::mutex> lk(g_RecMtx); recErr = g_RecError; recNote = g_RecAudioNote; }

        Gdiplus::Color recBg = recOn ? Gdiplus::Color(255, 254, 242, 242) : Gdiplus::Color(255, 248, 250, 252);
        Gdiplus::Color recBrd = recOn ? Gdiplus::Color(255, 254, 202, 202) : Gdiplus::Color(255, 226, 232, 240);
        FillRoundRectGdip(g, sx + pad, y, recW, recH, 9.0f * s, recBg, recBrd, 1.0f);

        Gdiplus::Color recDotCol = recActive ? Gdiplus::Color(255, 239, 68, 68)
                                 : recOn     ? Gdiplus::Color(255, 245, 158, 11)
                                             : Gdiplus::Color(255, 148, 163, 184);
        Gdiplus::SolidBrush recDotBr(recDotCol);
        float recDotSz = 7.0f * s;
        g.FillEllipse(&recDotBr, sx + pad + 11.0f * s, y + (recH - recDotSz) * 0.5f, recDotSz, recDotSz);

        wchar_t recTxtBuf[64] = L"REC 00:00";
        if (recActive) {
            uint64_t sec = (GetTickCount64() - g_RecStartTick.load()) / 1000;
            _snwprintf(recTxtBuf, 64, L"REC %02u:%02u%s", (unsigned)(sec / 60), (unsigned)(sec % 60),
                       (mode != 0 && !g_RecHasAudio.load()) ? L" (no audio)" : L"");
            recTxtBuf[63] = 0;
        } else if (recOn) {
            wcsncpy(recTxtBuf, g_IsConnected ? L"Armed (waiting)" : L"Armed (offline)", 63);
        }
        Gdiplus::Color recTxtCol = recOn ? Gdiplus::Color(255, 220, 38, 38) : Gdiplus::Color(255, 71, 85, 105);

        float pillBtnH = 26.0f * s;
        float pillBtnY = y + (recH - pillBtnH) * 0.5f;
        float btnW = (recOn ? 56.0f : 68.0f) * s;
        g_RecToggleRect = ToRect(sx + sw - pad - btnW - 7.0f * s, pillBtnY, btnW, pillBtnH);
        DrawTextGdip(g, recTxtBuf, sx + pad + 23.0f * s, y, recW - btnW - 36.0f * s, recH, fBtn, recTxtCol, Gdiplus::StringAlignmentNear);

        Gdiplus::Color btnFill = recOn ? ((g_SbHover == SB_HOVER_STOP) ? Gdiplus::Color(255, 220, 38, 38) : Gdiplus::Color(255, 239, 68, 68))
                                       : ((g_SbHover == SB_HOVER_STOP) ? Gdiplus::Color(255, 67, 56, 202) : Gdiplus::Color(255, 79, 70, 229));
        FillRoundRectGdip(g, (float)g_RecToggleRect.left, pillBtnY, btnW, pillBtnH, 6.0f * s,
                          btnFill, Gdiplus::Color(0,0,0,0), 0.0f);
        DrawTextGdip(g, recOn ? L"Stop" : L"Record", (float)g_RecToggleRect.left, pillBtnY, btnW, pillBtnH,
                     fBadge, Gdiplus::Color(255, 255, 255, 255), Gdiplus::StringAlignmentCenter);
        y += recH + 5.0f * s;

        const float audH = 28.0f * s;
        g_RecAudioRect = ToRect(sx + pad, y, recW, audH);
        FillRoundRectGdip(g, sx + pad, y, recW, audH, 7.0f * s,
                          (!recActive && g_SbHover == SB_HOVER_AUDIO) ? Gdiplus::Color(255, 241, 245, 249) : Gdiplus::Color(255, 248, 250, 252),
                          Gdiplus::Color(255, 226, 232, 240), 1.0f);
        DrawTextGdip(g, AudioModeLabel(mode), sx + pad + 10.0f * s, y, recW - 76.0f * s, audH,
                     fSub, recActive ? Gdiplus::Color(255, 148, 163, 184) : Gdiplus::Color(255, 51, 65, 85), Gdiplus::StringAlignmentNear);
        DrawTextGdip(g, recActive ? L"Locked" : L"Change", sx + sw - pad - 64.0f * s, y, 54.0f * s, audH,
                     fBadge, recActive ? Gdiplus::Color(255, 148, 163, 184) : Gdiplus::Color(255, 79, 70, 229), Gdiplus::StringAlignmentFar);
        y += audH + 4.0f * s;

        std::string msgNote = !recErr.empty() ? recErr : recNote;
        if (!msgNote.empty()) {
            std::wstring wNote(msgNote.begin(), msgNote.end());
            DrawTextGdip(g, wNote.c_str(), sx + pad + 2.0f * s, y, recW - 4.0f * s, 18.0f * s,
                         fSub, !recErr.empty() ? Gdiplus::Color(255, 220, 38, 38) : Gdiplus::Color(255, 180, 83, 9), Gdiplus::StringAlignmentNear);
            y += 18.0f * s;
        }
        y += 3.0f * s;

        struct MenuSpec { int icon; const wchar_t* label; const wchar_t* badge; float badgeW; bool neutral; };
        const MenuSpec items[3] = {
            { 4, L"Screenshot",      L"Ctrl+Shift+S", 86.0f * s, true  },
            { 5, L"Live Transcript", L"",             0.0f,      false },
            { 6, L"AI Agent",        L"",             0.0f,      false },
        };
        const float rowH = 37.0f * s;
        for (int i = 0; i < 3; ++i) {
            g_SbMenuRects[i] = ToRect(sx + 8.0f * s, y, sw - 16.0f * s, rowH);
            bool hov = (g_SbHover == SB_HOVER_MENU0 + i);
            bool act = (g_SbActiveMenu == i);
            if (hov || act) {
                FillRoundRectGdip(g, sx + 8.0f * s, y, sw - 16.0f * s, rowH, 8.0f * s,
                                  act ? Gdiplus::Color(255, 238, 242, 255) : Gdiplus::Color(255, 241, 245, 249),
                                  Gdiplus::Color(0,0,0,0), 0.0f);
            }
            DrawSidebarVectorIcon(g, items[i].icon, sx + 26.0f * s, y + rowH * 0.5f,
                                  act ? Gdiplus::Color(255, 79, 70, 229) : Gdiplus::Color(255, 51, 65, 85), 1.05f * s);
            DrawTextGdip(g, items[i].label, sx + 45.0f * s, y, sw - 62.0f * s - items[i].badgeW, rowH,
                         fRow, Gdiplus::Color(255, 15, 23, 42), Gdiplus::StringAlignmentNear);

            if (items[i].badge && items[i].badge[0] != L'\0' && items[i].badgeW > 0.0f) {
                float badgeH = 23.0f * s;
                float bx = sx + sw - pad - items[i].badgeW;
                float by = y + (rowH - badgeH) * 0.5f;
                float br = items[i].neutral ? (6.0f * s) : (badgeH * 0.5f);
                Gdiplus::Color bFill = items[i].neutral ? Gdiplus::Color(255, 248, 250, 252) : Gdiplus::Color(255, 238, 242, 255);
                Gdiplus::Color bBrd  = items[i].neutral ? Gdiplus::Color(255, 203, 213, 225) : Gdiplus::Color(255, 199, 210, 254);
                Gdiplus::Color bTxt  = items[i].neutral ? Gdiplus::Color(255, 51, 65, 85)    : Gdiplus::Color(255, 79, 70, 229);
                FillRoundRectGdip(g, bx, by, items[i].badgeW, badgeH, br, bFill, bBrd, 1.0f);
                DrawTextGdip(g, items[i].badge, bx, by, items[i].badgeW, badgeH,
                             items[i].neutral ? fSub : fBadge, bTxt, Gdiplus::StringAlignmentCenter);
            }
            y += rowH;
        }
        g_SbMenuRects[3] = {0,0,0,0};
        y += 6.0f * s;
    } else {
        g_RecToggleRect = g_RecAudioRect = {0,0,0,0};
        for (int i = 0; i < 4; ++i) g_SbMenuRects[i] = {0,0,0,0};
    }

    g.DrawLine(&borderPen, sx, y, sx + sw, y);
    y += 8.0f * s;

    g_SbPrefHdrRect = ToRect(sx + 8.0f * s, y, sw - 16.0f * s, secHdrH);
    if (g_SbHover == SB_HOVER_PREF_HDR) {
        FillRoundRectGdip(g, sx + 8.0f * s, y, sw - 16.0f * s, secHdrH, 6.0f * s, Gdiplus::Color(255, 248, 250, 252), Gdiplus::Color(0,0,0,0), 0.0f);
    }
    DrawTextGdip(g, L"Preferences", sx + pad, y, sw - 48.0f * s, secHdrH,
                 fSection, Gdiplus::Color(255, 51, 65, 85), Gdiplus::StringAlignmentNear);
    DrawSidebarVectorIcon(g, g_SbPrefOpen ? 8 : 9, sx + sw - 22.0f * s, y + secHdrH * 0.5f, Gdiplus::Color(255, 71, 85, 105), 0.95f * s);
    y += secHdrH + 4.0f * s;

    if (g_SbPrefOpen) {
        const float cbRowH = 48.0f * s;
        g_SbClipboardRect = ToRect(sx + 8.0f * s, y, sw - 16.0f * s, cbRowH);
        if (g_SbHover == SB_HOVER_CLIPBOARD) {
            FillRoundRectGdip(g, sx + 8.0f * s, y, sw - 16.0f * s, cbRowH, 8.0f * s, Gdiplus::Color(255, 241, 245, 249), Gdiplus::Color(0,0,0,0), 0.0f);
        }
        float cbSz = 19.0f * s;
        float cbx = sx + pad, cby = y + 7.0f * s;
        if (g_ClipboardSyncEnabled) {
            FillRoundRectGdip(g, cbx, cby, cbSz, cbSz, 5.0f * s, Gdiplus::Color(255, 79, 70, 229), Gdiplus::Color(0,0,0,0), 0.0f);
            Gdiplus::Pen chkPen(Gdiplus::Color(255, 255, 255, 255), 2.1f * s);
            chkPen.SetStartCap(Gdiplus::LineCapRound); chkPen.SetEndCap(Gdiplus::LineCapRound); chkPen.SetLineJoin(Gdiplus::LineJoinRound);
            Gdiplus::PointF chk[3] = { {cbx + 4.8f * s, cby + 9.8f * s}, {cbx + 8.2f * s, cby + 13.4f * s}, {cbx + 14.4f * s, cby + 6.2f * s} };
            g.DrawLines(&chkPen, chk, 3);
        } else {
            FillRoundRectGdip(g, cbx, cby, cbSz, cbSz, 5.0f * s, Gdiplus::Color(255, 255, 255, 255), Gdiplus::Color(255, 148, 163, 184), 1.5f);
        }
        DrawTextGdip(g, L"Clipboard sync", sx + pad + 28.0f * s, y + 3.0f * s, sw - pad * 2.0f - 28.0f * s, 20.0f * s,
                     fBtn, Gdiplus::Color(255, 15, 23, 42), Gdiplus::StringAlignmentNear);
        DrawTextGdip(g, L"Share copied text between devices", sx + pad + 28.0f * s, y + 23.0f * s, sw - pad * 2.0f - 28.0f * s, 18.0f * s,
                     fSub, Gdiplus::Color(255, 71, 85, 105), Gdiplus::StringAlignmentNear);
    } else {
        g_SbClipboardRect = {0,0,0,0};
    }
}

static int HitTestSidebar(POINT pt) {
    if (PtInRect(&g_TabRect, pt)) return SB_HOVER_TAB;
    int vw = GetViewerWidth();
    if (!g_SidebarOpen || pt.x < g_SidebarX || pt.x >= vw) return SB_HOVER_NONE;
    if (PtInRect(&g_SbPinRect, pt)) return SB_HOVER_PIN;
    if (PtInRect(&g_SbCloseRect, pt)) return SB_HOVER_CLOSE;
    if (PtInRect(&g_CloseBtnRect, pt)) return SB_HOVER_DISCONNECT;
    if (PtInRect(&g_FullscreenBtnRect, pt)) return SB_HOVER_FULLSCREEN;
    if (PtInRect(&g_SbCaptureHdrRect, pt)) return SB_HOVER_CAPTURE_HDR;
    if (PtInRect(&g_RecToggleRect, pt)) return SB_HOVER_STOP;
    if (PtInRect(&g_RecAudioRect, pt)) return SB_HOVER_AUDIO;
    for (int i = 0; i < 4; ++i) if (PtInRect(&g_SbMenuRects[i], pt)) return SB_HOVER_MENU0 + i;
    if (PtInRect(&g_SbPrefHdrRect, pt)) return SB_HOVER_PREF_HDR;
    if (PtInRect(&g_SbClipboardRect, pt)) return SB_HOVER_CLIPBOARD;
    return SB_HOVER_NONE;
}

static void TakeRemoteScreenshot(HWND hWnd) {
    std::vector<uint8_t> pixels;
    uint32_t w = 0, h = 0;
    {
        std::lock_guard<std::mutex> lk(g_FrameMutex);
        if (g_IsConnected && !g_LatestFrame.empty() && g_FrameW > 0 && g_FrameH > 0) {
            w = g_FrameW;
            h = g_FrameH;
            pixels = g_LatestFrame;
        }
    }
    if (pixels.empty() || pixels.size() < static_cast<size_t>(w) * h * 4) {
        g_ShotToastOk = false;
        g_LastShotPath.clear();
        g_ShotToastTitle = L"Screenshot unavailable";
        g_ShotToastSub = L"Waiting for remote screen";
        g_ShotToastTick = GetTickCount64();
        InvalidateRect(hWnd, NULL, FALSE);
        return;
    }

    std::vector<uint8_t> png;
    std::string encodeErr;
    if (!gupt::core::capture::ScreenshotService::EncodeBgra32(pixels, w, h, "png", 100, png, encodeErr) || png.empty()) {
        g_ShotToastOk = false;
        g_LastShotPath.clear();
        g_ShotToastTitle = L"Screenshot failed";
        g_ShotToastSub = L"Could not encode PNG";
        g_ShotToastTick = GetTickCount64();
        InvalidateRect(hWnd, NULL, FALSE);
        return;
    }

    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t fileName[64];
    _snwprintf(fileName, 64, L"Gupt-%04d%02d%02d-%02d%02d%02d.png",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    fileName[63] = 0;
    std::wstring fullPath = RecordingsDir() + L"\\" + fileName;

    bool saved = false;
    HANDLE hf = CreateFileW(fullPath.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        saved = (WriteFile(hf, png.data(), static_cast<DWORD>(png.size()), &written, NULL) && written == png.size());
        CloseHandle(hf);
    }

    // Copy to clipboard as CF_DIB (bottom-up) for quick pasting alongside the saved PNG
    size_t stride = static_cast<size_t>(w) * 4;
    size_t imgBytes = stride * h;
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + imgBytes);
    if (hMem) {
        void* dst = GlobalLock(hMem);
        if (dst) {
            BITMAPINFOHEADER bih = {};
            bih.biSize = sizeof(BITMAPINFOHEADER);
            bih.biWidth = static_cast<LONG>(w);
            bih.biHeight = static_cast<LONG>(h);
            bih.biPlanes = 1;
            bih.biBitCount = 32;
            bih.biCompression = BI_RGB;
            bih.biSizeImage = static_cast<DWORD>(imgBytes);
            std::memcpy(dst, &bih, sizeof(bih));
            uint8_t* dstPix = static_cast<uint8_t*>(dst) + sizeof(bih);
            for (uint32_t row = 0; row < h; ++row) {
                std::memcpy(dstPix + row * stride, pixels.data() + (h - 1 - row) * stride, stride);
            }
            GlobalUnlock(hMem);
            if (OpenClipboard(hWnd)) {
                EmptyClipboard();
                if (!SetClipboardData(CF_DIB, hMem)) GlobalFree(hMem);
                CloseClipboard();
            } else {
                GlobalFree(hMem);
            }
        } else {
            GlobalFree(hMem);
        }
    }

    // Also attach the captured screenshot to the AI prompt box immediately so users don't need to copy/paste it.
    std::vector<uint8_t> aiJpeg;
    std::string aiJpegErr;
    if (gupt::core::capture::ScreenshotService::EncodeBgra32(pixels, w, h, "jpeg", 82, aiJpeg, aiJpegErr) && !aiJpeg.empty()) {
        g_AiAttachedJpeg = std::move(aiJpeg);
        g_AiAttachedW = w;
        g_AiAttachedH = h;
        g_AiStatusIsError = false;
        g_AiLastStatus = "Screenshot attached — type question or press Send";
    }

    g_ShotToastOk = saved;
    g_LastShotPath = saved ? fullPath : L"";
    g_ShotToastTitle = saved ? L"Screenshot saved" : L"Copied to clipboard";
    g_ShotToastSub = saved ? std::wstring(fileName) : L"Could not write PNG file";
    g_ShotToastTick = GetTickCount64();
    InvalidateRect(hWnd, NULL, FALSE);
}

static void DrawScreenshotToast(HDC hdc, int vw, int winH) {
    if (g_ShotToastTick == 0 || (GetTickCount64() - g_ShotToastTick) >= 5000) {
        g_ShotToastViewRect = {0,0,0,0};
        return;
    }
    int rightEdge = g_SidebarOpen ? g_SidebarX : vw;
    if (rightEdge < 260 || winH < 100) {
        g_ShotToastViewRect = {0,0,0,0};
        return;
    }

    float s = GetSidebarScale(hdc, winH);
    float toastW = 296.0f * s;
    float toastH = 56.0f * s;
    if (toastW > (float)rightEdge - 28.0f * s) toastW = (float)rightEdge - 28.0f * s;
    float x = (float)rightEdge - toastW - 18.0f * s;
    float y = (float)winH - toastH - 18.0f * s;

    Gdiplus::Graphics g(hdc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

    FillRoundRectGdip(g, x + 2.0f * s, y + 4.0f * s, toastW, toastH, 11.0f * s,
                      Gdiplus::Color(35, 15, 23, 42), Gdiplus::Color(0,0,0,0), 0.0f);
    FillRoundRectGdip(g, x, y, toastW, toastH, 11.0f * s,
                      Gdiplus::Color(250, 255, 255, 255), Gdiplus::Color(255, 226, 232, 240), 1.0f);

    float badgeSz = 34.0f * s;
    float bx = x + 11.0f * s, by = y + (toastH - badgeSz) * 0.5f;
    Gdiplus::Color badgeBg = g_ShotToastOk ? Gdiplus::Color(255, 238, 242, 255) : Gdiplus::Color(255, 254, 243, 199);
    Gdiplus::Color badgeFg = g_ShotToastOk ? Gdiplus::Color(255, 79, 70, 229) : Gdiplus::Color(255, 180, 83, 9);
    FillRoundRectGdip(g, bx, by, badgeSz, badgeSz, 8.0f * s, badgeBg, Gdiplus::Color(0,0,0,0), 0.0f);
    DrawSidebarVectorIcon(g, 4, bx + badgeSz * 0.5f, by + badgeSz * 0.5f, badgeFg, 1.05f * s);

    Gdiplus::FontFamily ff(L"Segoe UI");
    Gdiplus::FontFamily ffSemi(L"Segoe UI Semibold");
    const Gdiplus::FontFamily& ffMed = ffSemi.IsAvailable() ? ffSemi : ff;
    const int medStyle = ffSemi.IsAvailable() ? Gdiplus::FontStyleRegular : Gdiplus::FontStyleBold;
    Gdiplus::Font fTitle(&ffMed, 13.0f * s, medStyle, Gdiplus::UnitPixel);
    Gdiplus::Font fSub(&ff, 11.5f * s, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

    float btnW = !g_LastShotPath.empty() ? 52.0f * s : 0.0f;
    float textX = bx + badgeSz + 10.0f * s;
    float textW = toastW - (textX - x) - (btnW > 0 ? btnW + 20.0f * s : 12.0f * s);
    DrawTextGdip(g, g_ShotToastTitle.c_str(), textX, y + 9.0f * s, textW, 19.0f * s,
                 fTitle, Gdiplus::Color(255, 15, 23, 42), Gdiplus::StringAlignmentNear);
    DrawTextGdip(g, g_ShotToastSub.c_str(), textX, y + 29.0f * s, textW, 18.0f * s,
                 fSub, Gdiplus::Color(255, 100, 116, 139), Gdiplus::StringAlignmentNear);

    if (btnW > 0.0f) {
        float btnH = 28.0f * s;
        float vbx = x + toastW - btnW - 11.0f * s;
        float vby = y + (toastH - btnH) * 0.5f;
        g_ShotToastViewRect = ToRect(vbx, vby, btnW, btnH);
        FillRoundRectGdip(g, vbx, vby, btnW, btnH, 7.0f * s,
                          Gdiplus::Color(255, 15, 23, 42), Gdiplus::Color(0,0,0,0), 0.0f);
        DrawTextGdip(g, L"View", vbx, vby, btnW, btnH, fTitle, Gdiplus::Color(255, 255, 255, 255), Gdiplus::StringAlignmentCenter);
    } else {
        g_ShotToastViewRect = {0,0,0,0};
    }
}

struct AiKeyDlgState {
    HWND hParent = NULL;
    HWND hOpenAiEdit = NULL;
    HWND hGeminiEdit = NULL;
    HWND hShowChk = NULL;
    HFONT hFont = NULL;
    bool accepted = false;
    bool done = false;
};

static LRESULT CALLBACK AiKeyDlgProc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
    AiKeyDlgState* st = reinterpret_cast<AiKeyDlgState*>(GetWindowLongPtrW(hw, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        CREATESTRUCTW* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        st = reinterpret_cast<AiKeyDlgState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hw, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        st->hFont = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        auto setF = [&](HWND c) { if (c && st->hFont) SendMessageW(c, WM_SETFONT, (WPARAM)st->hFont, TRUE); };

        HWND lbl1 = CreateWindowExW(0, L"STATIC", L"OpenAI API Key (for GPT + Mic Whisper):",
                                    WS_CHILD | WS_VISIBLE, 20, 16, 400, 20, hw, NULL, NULL, NULL);
        setF(lbl1);
        st->hOpenAiEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", AiUtf8ToWide(g_AiOpenAiKey).c_str(),
                                          WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | ES_PASSWORD,
                                          20, 40, 404, 28, hw, (HMENU)(INT_PTR)301, NULL, NULL);
        setF(st->hOpenAiEdit);
        SendMessageW(st->hOpenAiEdit, EM_SETPASSWORDCHAR, (WPARAM)L'*', 0);
        SendMessageW(st->hOpenAiEdit, EM_SETCUEBANNER, TRUE, (LPARAM)L"sk-...");

        HWND lbl2 = CreateWindowExW(0, L"STATIC", L"Gemini API Key (optional, if using Gemini provider):",
                                    WS_CHILD | WS_VISIBLE, 20, 82, 400, 20, hw, NULL, NULL, NULL);
        setF(lbl2);
        st->hGeminiEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", AiUtf8ToWide(g_AiGeminiKey).c_str(),
                                          WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | ES_PASSWORD,
                                          20, 106, 404, 28, hw, (HMENU)(INT_PTR)302, NULL, NULL);
        setF(st->hGeminiEdit);
        SendMessageW(st->hGeminiEdit, EM_SETPASSWORDCHAR, (WPARAM)L'*', 0);
        SendMessageW(st->hGeminiEdit, EM_SETCUEBANNER, TRUE, (LPARAM)L"AIza...");

        st->hShowChk = CreateWindowExW(0, L"BUTTON", L"Show keys",
                                       WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                                       20, 146, 130, 22, hw, (HMENU)(INT_PTR)303, NULL, NULL);
        setF(st->hShowChk);

        HWND btnOk = CreateWindowExW(0, L"BUTTON", L"Save",
                                     WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                     246, 182, 84, 30, hw, (HMENU)(INT_PTR)IDOK, NULL, NULL);
        setF(btnOk);
        HWND btnCancel = CreateWindowExW(0, L"BUTTON", L"Cancel",
                                         WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                         340, 182, 84, 30, hw, (HMENU)(INT_PTR)IDCANCEL, NULL, NULL);
        setF(btnCancel);
        SetFocus(st->hOpenAiEdit);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
        SetBkColor((HDC)wp, RGB(255, 255, 255));
        SetTextColor((HDC)wp, RGB(30, 41, 59));
        return (LRESULT)GetStockObject(WHITE_BRUSH);
    case WM_COMMAND:
        if (!st) break;
        if (LOWORD(wp) == 303 && HIWORD(wp) == BN_CLICKED) {
            bool show = (SendMessageW(st->hShowChk, BM_GETCHECK, 0, 0) == BST_CHECKED);
            WPARAM ch = show ? 0 : (WPARAM)L'*';
            SendMessageW(st->hOpenAiEdit, EM_SETPASSWORDCHAR, ch, 0);
            SendMessageW(st->hGeminiEdit, EM_SETPASSWORDCHAR, ch, 0);
            InvalidateRect(st->hOpenAiEdit, NULL, TRUE);
            InvalidateRect(st->hGeminiEdit, NULL, TRUE);
            return 0;
        }
        if (LOWORD(wp) == IDOK) {
            wchar_t b1[1024] = {}, b2[1024] = {};
            GetWindowTextW(st->hOpenAiEdit, b1, 1024);
            GetWindowTextW(st->hGeminiEdit, b2, 1024);
            g_AiOpenAiKey = AiTrim(AiWideToUtf8(b1));
            g_AiGeminiKey = AiTrim(AiWideToUtf8(b2));
            SaveAiApiKeys();
            st->accepted = true;
            st->done = true;
            return 0;
        }
        if (LOWORD(wp) == IDCANCEL) {
            st->done = true;
            return 0;
        }
        break;
    case WM_CLOSE:
        if (st) st->done = true;
        return 0;
    case WM_DESTROY:
        if (st && st->hFont) { DeleteObject(st->hFont); st->hFont = NULL; }
        return 0;
    }
    return DefWindowProcW(hw, msg, wp, lp);
}

static bool ShowAiApiKeysDialog(HWND hParent) {
    static bool s_Reg = false;
    if (!s_Reg) {
        WNDCLASSEXW wc{sizeof(WNDCLASSEXW)};
        wc.lpfnWndProc = AiKeyDlgProc;
        wc.hInstance = g_ClientHInst;
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
        wc.lpszClassName = L"GuptAiKeyDlg";
        RegisterClassExW(&wc);
        s_Reg = true;
    }
    RECT pr{};
    GetWindowRect(hParent, &pr);
    const int dw = 460, dh = 264;
    int dx = pr.left + ((pr.right - pr.left) - dw) / 2;
    int dy = pr.top + ((pr.bottom - pr.top) - dh) / 2;

    AiKeyDlgState st{};
    st.hParent = hParent;
    HWND hDlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME, L"GuptAiKeyDlg", L"Gupt Assistant - API Keys",
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        dx, dy, dw, dh, hParent, NULL, g_ClientHInst, &st
    );
    if (!hDlg) return false;

    EnableWindow(hParent, FALSE);
    MSG msg{};
    while (!st.done && GetMessageW(&msg, NULL, 0, 0)) {
        if (!IsDialogMessageW(hDlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    EnableWindow(hParent, TRUE);
    DestroyWindow(hDlg);
    SetForegroundWindow(hParent);
    if (st.accepted) {
        g_AiStatusIsError = false;
        g_AiLastStatus = "API key saved";
        if (g_AiSessionReady.load()) ConfigureAiProviderAsync(hParent);
        InvalidateRect(hParent, NULL, FALSE);
    }
    return st.accepted;
}

static void AttachAiScreenshot(HWND hWnd) {
    std::vector<uint8_t> pixels;
    uint32_t w = 0, h = 0;
    {
        std::lock_guard<std::mutex> lk(g_FrameMutex);
        if (g_IsConnected && !g_LatestFrame.empty() && g_FrameW > 0 && g_FrameH > 0) {
            w = g_FrameW;
            h = g_FrameH;
            pixels = g_LatestFrame;
        }
    }
    if (pixels.empty() || pixels.size() < static_cast<size_t>(w) * h * 4) {
        g_AiStatusIsError = true;
        g_AiLastStatus = "No remote screen frame available";
        InvalidateRect(hWnd, NULL, FALSE);
        return;
    }
    std::vector<uint8_t> jpeg;
    std::string err;
    if (!gupt::core::capture::ScreenshotService::EncodeBgra32(pixels, w, h, "jpeg", 82, jpeg, err) || jpeg.empty()) {
        g_AiStatusIsError = true;
        g_AiLastStatus = err.empty() ? "Screenshot encode failed" : err;
        InvalidateRect(hWnd, NULL, FALSE);
        return;
    }
    g_AiAttachedJpeg = std::move(jpeg);
    g_AiAttachedW = w;
    g_AiAttachedH = h;
    g_AiStatusIsError = false;
    g_AiLastStatus = "Screenshot attached — type question or press Send";
    LayoutAiPromptEdit(hWnd);
    InvalidateRect(hWnd, NULL, FALSE);
}

static std::string AiUrlEncode(const std::string& value) {
    static const char hex[] = "0123456789ABCDEF";
    std::string encoded;
    for (unsigned char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            encoded.push_back(static_cast<char>(c));
        } else {
            encoded.push_back('%');
            encoded.push_back(hex[(c >> 4) & 0x0F]);
            encoded.push_back(hex[c & 0x0F]);
        }
    }
    return encoded;
}

static void SendAiPrompt(HWND hWnd) {
    if (!hWnd || !IsWindow(hWnd) || g_AiBusy.load()) return;

    std::string prompt;
    if (g_hAiPromptEdit && IsWindow(g_hAiPromptEdit)) {
        int len = GetWindowTextLengthW(g_hAiPromptEdit);
        if (len > 0) {
            std::wstring wbuf(static_cast<size_t>(len) + 1, L'\0');
            int copied = GetWindowTextW(g_hAiPromptEdit, &wbuf[0], len + 1);
            wbuf.resize(static_cast<size_t>(copied > 0 ? copied : 0));
            prompt = AiTrim(AiWideToUtf8(wbuf));
        }
    }

    if (prompt.empty() && g_AiAttachedJpeg.empty()) {
        g_AiStatusIsError = true;
        g_AiLastStatus = "Type a prompt or attach a Screenshot first";
        InvalidateRect(hWnd, NULL, FALSE);
        return;
    }
    if (!g_AiSessionReady.load() || g_AiSessionId.empty()) {
        g_AiStatusIsError = true;
        g_AiLastStatus = "AI backend is starting. Please try again when it is connected.";
        InvalidateRect(hWnd, NULL, FALSE);
        return;
    }

    const std::string apiKey = (g_AiProviderIdx == 1) ? g_AiGeminiKey : g_AiOpenAiKey;
    if (apiKey.empty()) {
        ShowAiApiKeysDialog(hWnd);
        const std::string savedKey = (g_AiProviderIdx == 1) ? g_AiGeminiKey : g_AiOpenAiKey;
        if (savedKey.empty()) return;
        ConfigureAiProviderAsync(hWnd);
        g_AiLastStatus = "Configuring provider. Press Send again when ready.";
        InvalidateRect(hWnd, NULL, FALSE);
        return;
    }
    if (!g_AiProviderReady.load()) {
        ConfigureAiProviderAsync(hWnd);
        g_AiLastStatus = "Configuring AI provider. Press Send again when ready.";
        InvalidateRect(hWnd, NULL, FALSE);
        return;
    }

    if (prompt.empty()) {
        prompt = "Analyze this screenshot and identify the visible problem or content.";
    }

    std::vector<uint8_t> screenshot = std::move(g_AiAttachedJpeg);
    const std::string sessionId = g_AiSessionId;
    const bool hasScreenshot = !screenshot.empty();
    g_AiAttachedW = 0;
    g_AiAttachedH = 0;
    g_AiMessages.push_back(AiChatTurn{"user", prompt, hasScreenshot});
    if (g_hAiPromptEdit && IsWindow(g_hAiPromptEdit)) {
        SetWindowTextW(g_hAiPromptEdit, L"");
        InvalidateRect(g_hAiPromptEdit, NULL, TRUE);
    }

    g_AiFallbackTab = 1;
    g_AiBusy = true;
    g_AiStatusIsError = false;
    g_AiLastStatus = hasScreenshot ? "Analyzing remote screenshot..." : "Thinking...";
    SyncAiOutputEditText(hWnd);

    std::thread([hWnd, prompt, sessionId, screenshot = std::move(screenshot)]() mutable {
        auto* result = new AiAsyncResult();
        DWORD status = 0;
        std::string response, error;
        const std::wstring headers = AiLocalAuthHeaders(
            screenshot.empty() ? L"application/json" : L"image/jpeg"
        );

        if (screenshot.empty()) {
            const std::string body =
                "{\"session_id\":\"" + AiJsonEscape(sessionId) +
                "\",\"source\":\"chat\",\"text\":\"" + AiJsonEscape(prompt) +
                "\",\"final\":true}";
            if (!WinHttpLocalRequest(L"POST", L"/orchestrate", headers.c_str(),
                                     body.data(), static_cast<DWORD>(body.size()),
                                     status, response, error)) {
                result->error = error;
            } else if (status != 200) {
                result->error = AiHttpError(response, status);
            } else if (!ExtractJsonStringAfterKey(response, "response", 0, result->text)) {
                result->error = "The AI backend returned an empty response.";
            } else {
                result->ok = true;
            }
        } else {
            const std::string path =
                "/screenshots/analyze?session_id=" + AiUrlEncode(sessionId) +
                "&question=" + AiUrlEncode(prompt);
            const std::wstring widePath = AiUtf8ToWide(path);
            if (!WinHttpLocalRequest(L"POST", widePath.c_str(), headers.c_str(),
                                     screenshot.data(), static_cast<DWORD>(screenshot.size()),
                                     status, response, error)) {
                result->error = error;
            } else if (status != 200) {
                result->error = AiHttpError(response, status);
            } else if (!ExtractJsonStringAfterKey(response, "response", 0, result->text)) {
                result->error = "The vision agent returned an empty response.";
            } else {
                result->ok = true;
            }
        }

        if (!response.empty()) SecureZeroMemory(response.data(), response.size());
        if (IsWindow(hWnd)) {
            PostMessageW(hWnd, WM_APP_AI_RESPONSE, 0, reinterpret_cast<LPARAM>(result));
        } else {
            delete result;
        }
    }).detach();
}

static void ToggleAiMicCapture(HWND hWnd) {
    if (g_AiMicRecording.load()) {
        g_AiMicStop = true;
        g_AiStatusIsError = false;
        g_AiLastStatus = "Transcribing and generating an answer...";
        InvalidateRect(hWnd, NULL, FALSE);
        return;
    }

    if (!g_AiSessionReady.load() || g_AiSessionId.empty()) {
        g_AiStatusIsError = true;
        g_AiLastStatus = "AI backend is not ready yet.";
        InvalidateRect(hWnd, NULL, FALSE);
        return;
    }

    const std::string selectedKey = (g_AiProviderIdx == 1) ? g_AiGeminiKey : g_AiOpenAiKey;
    if (selectedKey.empty()) {
        ShowAiApiKeysDialog(hWnd);
        const std::string savedKey = (g_AiProviderIdx == 1) ? g_AiGeminiKey : g_AiOpenAiKey;
        if (savedKey.empty()) return;
        ConfigureAiProviderAsync(hWnd);
        g_AiLastStatus = "Configuring provider. Start the microphone again when ready.";
        InvalidateRect(hWnd, NULL, FALSE);
        return;
    }
    if (!g_AiProviderReady.load()) {
        ConfigureAiProviderAsync(hWnd);
        g_AiLastStatus = "Configuring AI provider. Start the microphone again when ready.";
        InvalidateRect(hWnd, NULL, FALSE);
        return;
    }

    if (g_AiMicThread.joinable()) g_AiMicThread.join();

    const int sourceIndex = g_AiAudioSourceIdx;
    const bool useMic = (sourceIndex != 1);
    const bool useSystemAudio = (sourceIndex != 0);
    const std::string sessionId = g_AiSessionId;
    g_AiMicStop = false;
    g_AiMicRecording = true;
    g_AiBusy = true;
    g_AiStatusIsError = false;
    g_AiLastStatus = "Listening... click Mic again to stop and send";
    InvalidateRect(hWnd, NULL, FALSE);

    g_AiMicThread = std::thread([hWnd, useMic, useSystemAudio, sessionId]() {
        gupt::core::recording::AudioCapture capture;
        auto* result = new AiAsyncResult();

        auto postResult = [&]() {
            if (IsWindow(hWnd)) {
                PostMessageW(hWnd, WM_APP_AI_TRANSCRIPT, 0, reinterpret_cast<LPARAM>(result));
            } else {
                delete result;
            }
        };

        if (!capture.Start(useMic, useSystemAudio)) {
            g_AiMicRecording = false;
            result->ok = false;
            result->error = capture.Notes().empty() ? "Microphone unavailable" : capture.Notes();
            postResult();
            return;
        }

        // Capture 48 kHz stereo in 20 ms chunks and downsample to 16 kHz mono PCM.
        const uint32_t chunkFrames = 960;
        std::vector<int16_t> stereo(chunkFrames * 2);
        std::vector<int16_t> mono16k;
        const size_t maxSamples = 16000 * 90;
        capture.Flush();
        while (!g_AiMicStop.load() && mono16k.size() < maxSamples) {
            Sleep(20);
            capture.Pull(stereo.data(), chunkFrames);
            for (uint32_t i = 0; i + 2 < chunkFrames; i += 3) {
                int32_t sum = 0;
                for (int k = 0; k < 3; ++k) {
                    sum += (static_cast<int32_t>(stereo[(i + k) * 2]) +
                            static_cast<int32_t>(stereo[(i + k) * 2 + 1])) / 2;
                }
                mono16k.push_back(static_cast<int16_t>(sum / 3));
            }
        }
        capture.Stop();
        g_AiMicRecording = false;
        g_AiMicStop = false;


        if (mono16k.size() < 3200) {
            result->ok = false;
            result->error = "Audio too short. Please record a longer question.";
            postResult();
            return;

        }

        // Build 16 kHz mono 16-bit WAV for the Common v1 batch-audio contract.
        const uint32_t pcmBytes = static_cast<uint32_t>(mono16k.size() * sizeof(int16_t));
        const uint32_t riffSize = 36 + pcmBytes;
        const uint32_t sampleRate = 16000;
        const uint32_t byteRate = 32000;
        const uint16_t format = 1, channels = 1, blockAlign = 2, bitsPerSample = 16;
        const uint32_t formatLength = 16;
        std::string wav;
        wav.reserve(44 + pcmBytes);
        auto append = [&](const void* data, size_t size) {
            wav.append(reinterpret_cast<const char*>(data), size);
        };
        append("RIFF", 4);
        append(&riffSize, 4);
        append("WAVE", 4);
        append("fmt ", 4);
        append(&formatLength, 4);
        append(&format, 2);
        append(&channels, 2);
        append(&sampleRate, 4);
        append(&byteRate, 4);
        append(&blockAlign, 2);
        append(&bitsPerSample, 2);
        append("data", 4);
        append(&pcmBytes, 4);
        append(mono16k.data(), pcmBytes);

        std::string transcript, answer, error;
        if (WinHttpSubmitLocalAudio(wav, sessionId, transcript, answer, error)) {
            result->ok = true;
            result->hasTranscript = true;
            result->transcript = std::move(transcript);
            result->text = std::move(answer);
        } else {
            result->ok = false;
            result->hasTranscript = !transcript.empty();
            result->transcript = std::move(transcript);
            result->error = error.empty() ? "Audio processing failed." : error;
        }
        if (!wav.empty()) SecureZeroMemory(wav.data(), wav.size());
        postResult();
    });
}

static void HandleAiDropdownPopup(HWND hWnd, int idx) {
    RECT rc = g_AiDropRects[idx];
    POINT pt = { rc.left, rc.bottom };
    ClientToScreen(hWnd, &pt);
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    if (idx == 0) {
        AppendMenuW(menu, MF_STRING | (g_AiProviderIdx == 0 ? MF_CHECKED : 0), 1001, L"openai");
        AppendMenuW(menu, MF_STRING | (g_AiProviderIdx == 1 ? MF_CHECKED : 0), 1002, L"gemini");
    } else if (idx == 1) {
        int cnt = 0;
        const char* const* list = GetAiModelList(g_AiProviderIdx, cnt);
        for (int i = 0; i < cnt; ++i) {
            std::wstring wl = AiUtf8ToWide(list[i]);
            AppendMenuW(menu, MF_STRING | (g_AiModelIdx == i ? MF_CHECKED : 0), 1100 + i, wl.c_str());
        }
    } else if (idx == 2) {
        AppendMenuW(menu, MF_STRING | (g_AiAudioSourceIdx == 0 ? MF_CHECKED : 0), 1200, L"Microphone");
        AppendMenuW(menu, MF_STRING | (g_AiAudioSourceIdx == 1 ? MF_CHECKED : 0), 1201, L"System Audio");
        AppendMenuW(menu, MF_STRING | (g_AiAudioSourceIdx == 2 ? MF_CHECKED : 0), 1202, L"Mic + System");
    }

    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, pt.x, pt.y, 0, hWnd, NULL);
    DestroyMenu(menu);
    if (cmd == 1001 || cmd == 1002) {
        g_AiProviderIdx = (cmd == 1002) ? 1 : 0;
        g_AiModelIdx = 0;
        g_AiStatusIsError = false;
        g_AiLastStatus.clear();
        if (g_AiSessionReady.load()) ConfigureAiProviderAsync(hWnd);
        InvalidateRect(hWnd, NULL, FALSE);
    } else if (cmd >= 1100 && cmd < 1120) {
        g_AiModelIdx = cmd - 1100;
        if (g_AiSessionReady.load()) ConfigureAiProviderAsync(hWnd);
        InvalidateRect(hWnd, NULL, FALSE);
    } else if (cmd >= 1200 && cmd <= 1202) {
        g_AiAudioSourceIdx = cmd - 1200;
        InvalidateRect(hWnd, NULL, FALSE);
    }
}

static void DrawAiAssistantFallbackUI(HDC hdc, int px, int py, int pw, int ph,
                                      gupt::core::lifecycle::BackendState bState, const std::string& statusMsg) {
    if (pw < 80 || ph < 80) return;
    AiFallbackMetrics m = ComputeAiFallbackMetrics(hdc, px, py, pw, ph);
    float s = m.s;

    Gdiplus::Graphics g(hdc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

    const float x0 = (float)px;
    const float y0 = (float)py;
    const float w = (float)pw;
    const float h = (float)ph;
    const float pad = m.pad;
    const float innerW = m.innerW;

    Gdiplus::SolidBrush whiteBr(Gdiplus::Color(255, 255, 255, 255));
    g.FillRectangle(&whiteBr, x0, y0, w, h);
    Gdiplus::Pen borderPen(Gdiplus::Color(255, 226, 232, 240), 1.0f);

    Gdiplus::FontFamily ff(L"Segoe UI");
    Gdiplus::FontFamily ffSemi(L"Segoe UI Semibold");
    const Gdiplus::FontFamily& ffMed = ffSemi.IsAvailable() ? ffSemi : ff;
    const int medStyle = ffSemi.IsAvailable() ? Gdiplus::FontStyleRegular : Gdiplus::FontStyleBold;

    Gdiplus::Font fTitle(&ff, 15.5f * s, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font fHero(&ff, 18.5f * s, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font fMed(&ffMed, 13.5f * s, medStyle, Gdiplus::UnitPixel);
    Gdiplus::Font fPill(&ffMed, 12.5f * s, medStyle, Gdiplus::UnitPixel);
    Gdiplus::Font fSmall(&ff, 13.0f * s, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font fBadge(&ffMed, 11.5f * s, medStyle, Gdiplus::UnitPixel);

    // ── Header Bar ──────────────────────────────────────────────────────────
    const float hdrH = m.hdrH;
    float iconBox = 28.0f * s;
    FillRoundRectGdip(g, x0 + pad, y0 + (hdrH - iconBox) * 0.5f, iconBox, iconBox, 8.0f * s,
                      Gdiplus::Color(255, 238, 242, 255), Gdiplus::Color(255, 224, 231, 255), 1.0f);
    DrawSidebarVectorIcon(g, 6, x0 + pad + iconBox * 0.5f, y0 + hdrH * 0.5f, Gdiplus::Color(255, 79, 70, 229), 0.92f * s);

    float btnColW = m.colBtnW, btnApiW = m.apiBtnW, btnNewW = m.newBtnW, btnH = m.hdrBtnH;
    float btnY = m.hdrBtnY;
    float colX = m.colBtnX;
    float apiX = m.apiBtnX;
    float newX = m.newBtnX;

    g_AiNewBtnRect = ToRect(newX, btnY, btnNewW, btnH);
    g_AiApiKeyBtnRect = ToRect(apiX, btnY, btnApiW, btnH);
    g_AiCollapseBtnRect = ToRect(colX, btnY, btnColW, btnH);
    DrawTextGdip(g, L"Gupt Assistant", x0 + pad + iconBox + 8.0f * s, y0, newX - (x0 + pad + iconBox + 12.0f * s), hdrH,
                 fTitle, Gdiplus::Color(255, 15, 23, 42), Gdiplus::StringAlignmentNear);

    FillRoundRectGdip(g, newX, btnY, btnNewW, btnH, 7.0f * s,
                      Gdiplus::Color(255, 248, 250, 252), Gdiplus::Color(255, 226, 232, 240), 1.0f);
    DrawTextGdip(g, L"New / Clear", newX, btnY, btnNewW, btnH, fPill, Gdiplus::Color(255, 30, 41, 59), Gdiplus::StringAlignmentCenter);

    bool hasActiveKey = (g_AiProviderIdx == 1) ? !g_AiGeminiKey.empty() : !g_AiOpenAiKey.empty();
    FillRoundRectGdip(g, apiX, btnY, btnApiW, btnH, 7.0f * s,
                      hasActiveKey ? Gdiplus::Color(255, 236, 253, 245) : Gdiplus::Color(255, 248, 250, 252),
                      hasActiveKey ? Gdiplus::Color(255, 167, 243, 208) : Gdiplus::Color(255, 226, 232, 240), 1.0f);
    DrawTextGdip(g, L"API Keys", apiX, btnY, btnApiW, btnH, fPill,
                 hasActiveKey ? Gdiplus::Color(255, 5, 150, 105) : Gdiplus::Color(255, 30, 41, 59), Gdiplus::StringAlignmentCenter);

    FillRoundRectGdip(g, colX, btnY, btnColW, btnH, 7.0f * s,
                      Gdiplus::Color(255, 248, 250, 252), Gdiplus::Color(255, 226, 232, 240), 1.0f);
    DrawSidebarVectorIcon(g, 11, colX + btnColW * 0.5f, y0 + hdrH * 0.5f, Gdiplus::Color(255, 71, 85, 105), 0.92f * s);

    // ── Segmented Tabs (Transcript | AI Agent) ──────────────────────────────
    if (g_AiFallbackTab == 2) g_AiFallbackTab = 1;
    float y = m.segY;
    const float segH = m.segH;
    const float segPad = m.segPad;
    FillRoundRectGdip(g, x0 + pad, y, innerW, segH, 10.0f * s,
                      Gdiplus::Color(255, 241, 245, 249), Gdiplus::Color(255, 226, 232, 240), 1.0f);
    const float tabW = m.tabW;
    const float tabH = m.tabH;
    const float tabY = m.tabY;
    const wchar_t* tabLabels[2] = { L"Transcript", L"AI Agent" };
    for (int i = 0; i < 2; ++i) {
        float tx = x0 + pad + segPad + i * tabW;
        g_AiTabRects[i] = ToRect(tx, tabY, tabW, tabH);
        bool active = (g_AiFallbackTab == i);
        if (active) {
            FillRoundRectGdip(g, tx, tabY, tabW, tabH, 7.0f * s,
                              Gdiplus::Color(255, 255, 255, 255), Gdiplus::Color(255, 226, 232, 240), 1.0f);
        }
        DrawTextGdip(g, tabLabels[i], tx, tabY, tabW, tabH,
                     fMed, active ? Gdiplus::Color(255, 15, 23, 42) : Gdiplus::Color(255, 71, 85, 105),
                     Gdiplus::StringAlignmentCenter);
    }
    g_AiTabRects[2] = {0,0,0,0};

    // ── Dropdown Selector Row (openai | gpt-4o | Microphone) ────────────────
    y = m.ddY;
    const float ddH = m.ddH;
    const float ddGap = m.ddGap;
    std::wstring wProv = AiUtf8ToWide(GetAiProviderName(g_AiProviderIdx));
    std::wstring wMod = AiUtf8ToWide(GetAiCurrentModelName());
    const wchar_t* ddTxt[3] = { wProv.c_str(), wMod.c_str(), GetAiAudioSourceLabel(g_AiAudioSourceIdx) };
    float dx = x0 + pad;
    for (int i = 0; i < 3; ++i) {
        g_AiDropRects[i] = ToRect(dx, y, m.ddWs[i], ddH);
        FillRoundRectGdip(g, dx, y, m.ddWs[i], ddH, 8.0f * s,
                          Gdiplus::Color(255, 255, 255, 255), Gdiplus::Color(255, 226, 232, 240), 1.0f);
        DrawTextGdip(g, ddTxt[i], dx + 10.0f * s, y, m.ddWs[i] - 26.0f * s, ddH,
                     fPill, Gdiplus::Color(255, 30, 41, 59), Gdiplus::StringAlignmentNear);
        DrawSidebarVectorIcon(g, 9, dx + m.ddWs[i] - 14.0f * s, y + ddH * 0.5f, Gdiplus::Color(255, 100, 116, 139), 0.72f * s);
        dx += m.ddWs[i] + ddGap;
    }

    // ── Status Row ──────────────────────────────────────────────────────────
    y = m.stY;
    const float stH = m.stH;
    bool bReady = (bState == gupt::core::lifecycle::BackendState::ReadyManaged ||
                   bState == gupt::core::lifecycle::BackendState::ReadyExternal);
    bool aiKeyOk = hasActiveKey;
    Gdiplus::Color stDot = g_AiStatusIsError ? Gdiplus::Color(255, 239, 68, 68)
                         : (g_AiBusy.load() || g_AiMicRecording.load()) ? Gdiplus::Color(255, 79, 70, 229)
                         : (aiKeyOk || g_IsConnected || bReady) ? Gdiplus::Color(255, 16, 185, 129)
                                                                : Gdiplus::Color(255, 245, 158, 11);
    Gdiplus::SolidBrush stBr(stDot);
    float stDotSz = 7.5f * s;
    g.FillEllipse(&stBr, x0 + pad + 2.0f * s, y + (stH - stDotSz) * 0.5f, stDotSz, stDotSz);
    const wchar_t* leftSt = aiKeyOk ? L"AI Ready" : (g_IsConnected ? L"Connected" : L"Set API Key");
    Gdiplus::Color leftStCol = aiKeyOk ? Gdiplus::Color(255, 5, 150, 105)
                             : (g_IsConnected ? Gdiplus::Color(255, 5, 150, 105) : Gdiplus::Color(255, 217, 119, 6));
    float leftStW = innerW * 0.25f;
    DrawTextGdip(g, leftSt, x0 + pad + 13.0f * s, y, leftStW, stH, fPill, leftStCol, Gdiplus::StringAlignmentNear);

    Gdiplus::Color rightDotCol = g_AiStatusIsError ? Gdiplus::Color(255, 220, 38, 38) : Gdiplus::Color(255, 100, 116, 139);
    Gdiplus::SolidBrush rightDotBr(rightDotCol);
    float rDotX = x0 + pad + leftStW + 14.0f * s;
    g.FillEllipse(&rightDotBr, rDotX, y + (stH - stDotSz) * 0.5f, stDotSz, stDotSz);
    std::wstring rightSt = g_AiLastStatus.empty()
        ? (aiKeyOk ? L"Ask a question or attach screen" : L"Click API Keys to add your key")
        : AiUtf8ToWide(g_AiLastStatus);
    DrawTextGdip(g, rightSt.c_str(),
                 rDotX + 12.0f * s, y, (x0 + pad + innerW) - (rDotX + 12.0f * s), stH,
                 fSmall, rightDotCol, Gdiplus::StringAlignmentNear);

    // ── Bottom Prompt + Footer Geometry ─────────────────────────────────────
    y = m.cardY;
    const float footH = m.footH;
    const float promptH = m.promptH;
    const float footY = m.footY;
    const float promptY = m.promptY;
    const float cardH = m.cardH;
    g_AiCardRect = m.cardRect;
    g_AiCopyBtnRects.assign(g_AiMessages.size(), RECT{0,0,0,0});
    g_AiTranscriptCopyRect = {0,0,0,0};
    g_AiThumbRect = {0,0,0,0};

    // ── Main Content Card ───────────────────────────────────────────────────
    if (cardH > 90.0f * s) {
        FillRoundRectGdip(g, x0 + pad, y, innerW, cardH, 12.0f * s,
                          Gdiplus::Color(255, 248, 250, 252), Gdiplus::Color(255, 226, 232, 240), 1.0f);

        if (!ShouldShowAiChatCards()) {
            g_AiScrollY = 0.0f;
            g_AiMaxScrollY = 0.0f;
            float cy = y + cardH * 0.42f;
            float badgeBox = 44.0f * s;
            FillRoundRectGdip(g, x0 + pad + (innerW - badgeBox) * 0.5f, cy - 42.0f * s, badgeBox, badgeBox, 11.0f * s,
                              Gdiplus::Color(255, 238, 242, 255), Gdiplus::Color(255, 224, 231, 255), 1.0f);
            DrawSidebarVectorIcon(g, (g_AiFallbackTab == 0) ? 5 : (g_AiFallbackTab == 2) ? 7 : 13,
                                  x0 + pad + innerW * 0.5f, cy - 42.0f * s + badgeBox * 0.5f,
                                  Gdiplus::Color(255, 79, 70, 229), 1.3f * s);

            const wchar_t* heroTitle = (g_AiFallbackTab == 0) ? L"Live Transcript"
                                     : (g_AiFallbackTab == 2) ? L"Concise Answers"
                                                              : L"How can I help you?";
            const wchar_t* heroSub   = (g_AiFallbackTab == 0) ? L"Click Mic below to record audio and transcribe speech into this panel."
                                     : (g_AiFallbackTab == 2) ? L"Shows clean AI answer cards without prompt clutter. Ask a question in AI Agent or below."
                                                              : L"Click API Keys to add your OpenAI/Gemini key, type below or attach Screenshot, and press Send.";
            DrawTextGdip(g, heroTitle, x0 + pad + 16.0f * s, cy + 10.0f * s, innerW - 32.0f * s, 28.0f * s,
                         fHero, Gdiplus::Color(255, 15, 23, 42), Gdiplus::StringAlignmentCenter);
            DrawTextGdipWrap(g, heroSub, x0 + pad + 26.0f * s, cy + 40.0f * s, innerW - 52.0f * s, 48.0f * s,
                             fSmall, Gdiplus::Color(255, 100, 116, 139), Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentNear);
        } else {
            Gdiplus::StringFormat wrapFmt;
            wrapFmt.SetAlignment(Gdiplus::StringAlignmentNear);
            wrapFmt.SetLineAlignment(Gdiplus::StringAlignmentNear);
            wrapFmt.SetTrimming(Gdiplus::StringTrimmingWord);

            const float cardPadX = 12.0f * s;
            const float cardPadY = 12.0f * s;
            const float gapY = 10.0f * s;
            const float scrollLane = 10.0f * s;
            const float availW = innerW - cardPadX * 2.0f - scrollLane;
            const float viewH = cardH - cardPadY * 2.0f;

            struct BubbleLayout {
                bool isUser = false;
                bool isThinking = false;
                bool hasShot = false;
                int msgIdx = -1;
                std::wstring text;
                float x = 0, w = 0, h = 0, textH = 0, shotBarH = 0, hdrBarH = 0;
            };
            std::vector<BubbleLayout> items;
            float totalH = 0.0f;

            if (g_AiFallbackTab == 0) {
                BubbleLayout bl{};
                bl.msgIdx = -2;
                bl.text = AiUtf8ToWide(FormatAiDisplayText(g_AiTranscriptText));
                bl.w = availW;
                bl.x = x0 + pad + cardPadX;
                bl.hdrBarH = 26.0f * s;
                float textW = (std::max)(40.0f, bl.w - 24.0f * s);
                Gdiplus::RectF br{};
                g.MeasureString(bl.text.c_str(), -1, &fSmall, Gdiplus::RectF(0, 0, textW, 20000.0f), &wrapFmt, &br);
                bl.textH = br.Height + 4.0f * s;
                bl.h = 10.0f * s + bl.hdrBarH + bl.textH + 12.0f * s;
                totalH = bl.h;
                items.push_back(std::move(bl));
            } else {
                for (size_t i = 0; i < g_AiMessages.size(); ++i) {
                    const auto& t = g_AiMessages[i];
                    if (g_AiFallbackTab == 2 && t.role == "user") continue;
                    BubbleLayout bl{};
                    bl.isUser = (t.role == "user");
                    bl.hasShot = t.hasScreenshot;
                    bl.msgIdx = (int)i;
                    bl.text = AiUtf8ToWide(bl.isUser ? t.text : FormatAiDisplayText(t.text));
                    if (bl.isUser) {
                        float maxW = availW * 0.82f;
                        float innerMax = (std::max)(40.0f, maxW - 24.0f * s);
                        Gdiplus::RectF br{};
                        g.MeasureString(bl.text.c_str(), -1, &fSmall, Gdiplus::RectF(0, 0, innerMax, 20000.0f), &wrapFmt, &br);
                        float contentW = br.Width + 4.0f * s;
                        bl.shotBarH = bl.hasShot ? (22.0f * s) : 0.0f;
                        if (bl.hasShot && contentW < 140.0f * s) contentW = 140.0f * s;
                        bl.w = (std::min)(maxW, (std::max)(72.0f * s, contentW + 24.0f * s));
                        bl.x = x0 + pad + cardPadX + availW - bl.w;
                        bl.textH = br.Height + 4.0f * s;
                        bl.h = 9.0f * s + bl.shotBarH + bl.textH + 10.0f * s;
                    } else {
                        bl.w = availW;
                        bl.x = x0 + pad + cardPadX;
                        bl.hdrBarH = 24.0f * s;
                        float textW = (std::max)(40.0f, bl.w - 24.0f * s);
                        Gdiplus::RectF br{};
                        g.MeasureString(bl.text.c_str(), -1, &fSmall, Gdiplus::RectF(0, 0, textW, 20000.0f), &wrapFmt, &br);
                        bl.textH = br.Height + 4.0f * s;
                        bl.h = 9.0f * s + bl.hdrBarH + bl.textH + 12.0f * s;
                    }
                    if (!items.empty()) totalH += gapY;
                    totalH += bl.h;
                    items.push_back(std::move(bl));
                }
                if (g_AiBusy.load()) {
                    BubbleLayout bl{};
                    bl.isThinking = true;
                    bl.w = (std::min)(availW, 190.0f * s);
                    bl.x = x0 + pad + cardPadX;
                    bl.h = 38.0f * s;
                    if (!items.empty()) totalH += gapY;
                    totalH += bl.h;
                    items.push_back(std::move(bl));
                }
            }

            g_AiMaxScrollY = (std::max)(0.0f, totalH - viewH);
            if (g_AiScrollPendingBottom) {
                g_AiScrollY = g_AiMaxScrollY;
                g_AiScrollPendingBottom = false;
            }
            if (g_AiScrollY < 0.0f) g_AiScrollY = 0.0f;
            if (g_AiScrollY > g_AiMaxScrollY) g_AiScrollY = g_AiMaxScrollY;

            g.SetClip(Gdiplus::RectF(x0 + pad + 1.0f, y + 1.0f, innerW - 2.0f, cardH - 2.0f));
            float curY = y + cardPadY - g_AiScrollY;
            for (const auto& bl : items) {
                if (curY + bl.h >= y && curY <= y + cardH) {
                    if (bl.isThinking) {
                        FillRoundRectGdip(g, bl.x, curY, bl.w, bl.h, 11.0f * s,
                                          Gdiplus::Color(255, 255, 255, 255), Gdiplus::Color(255, 226, 232, 240), 1.0f);
                        Gdiplus::SolidBrush dotB(Gdiplus::Color(255, 79, 70, 229));
                        float dsz = 7.0f * s;
                        g.FillEllipse(&dotB, bl.x + 12.0f * s, curY + (bl.h - dsz) * 0.5f, dsz, dsz);
                        DrawTextGdip(g, L"Gupt AI is thinking...", bl.x + 26.0f * s, curY, bl.w - 36.0f * s, bl.h,
                                     fPill, Gdiplus::Color(255, 79, 70, 229), Gdiplus::StringAlignmentNear);
                    } else if (bl.isUser) {
                        FillRoundRectGdip(g, bl.x, curY, bl.w, bl.h, 12.0f * s,
                                          Gdiplus::Color(255, 79, 70, 229), Gdiplus::Color(0,0,0,0), 0.0f);
                        float ty = curY + 9.0f * s;
                        if (bl.hasShot) {
                            float sw = (std::min)(bl.w - 20.0f * s, 134.0f * s);
                            FillRoundRectGdip(g, bl.x + 12.0f * s, ty, sw, 18.0f * s, 5.0f * s,
                                              Gdiplus::Color(255, 99, 102, 241), Gdiplus::Color(0,0,0,0), 0.0f);
                            DrawTextGdip(g, L"Screenshot attached", bl.x + 12.0f * s, ty, sw, 18.0f * s,
                                         fBadge, Gdiplus::Color(255, 238, 242, 255), Gdiplus::StringAlignmentCenter);
                            ty += bl.shotBarH;
                        }
                        Gdiplus::SolidBrush uBr(Gdiplus::Color(255, 255, 255, 255));
                        g.DrawString(bl.text.c_str(), -1, &fSmall,
                                     Gdiplus::RectF(bl.x + 12.0f * s, ty, bl.w - 24.0f * s, bl.textH), &wrapFmt, &uBr);
                    } else {
                        FillRoundRectGdip(g, bl.x, curY, bl.w, bl.h, 12.0f * s,
                                          Gdiplus::Color(255, 255, 255, 255), Gdiplus::Color(255, 226, 232, 240), 1.0f);
                        float hy = curY + 9.0f * s;
                        float dotSz = 7.0f * s;
                        Gdiplus::SolidBrush aiDot(Gdiplus::Color(255, 79, 70, 229));
                        g.FillEllipse(&aiDot, bl.x + 12.0f * s, hy + (18.0f * s - dotSz) * 0.5f, dotSz, dotSz);
                        const wchar_t* who = (bl.msgIdx == -2) ? L"Mic Transcript" : L"Gupt AI";
                        DrawTextGdip(g, who, bl.x + 24.0f * s, hy, bl.w - 92.0f * s, 18.0f * s,
                                     fBadge, Gdiplus::Color(255, 79, 70, 229), Gdiplus::StringAlignmentNear);

                        bool copied = (g_AiCopiedIdx == bl.msgIdx && bl.msgIdx != -1);
                        float cpW = (copied ? 56.0f : 48.0f) * s;
                        float cpH = 19.0f * s;
                        float cpX = bl.x + bl.w - 12.0f * s - cpW;
                        FillRoundRectGdip(g, cpX, hy - 1.0f * s, cpW, cpH, 5.0f * s,
                                          copied ? Gdiplus::Color(255, 236, 253, 245) : Gdiplus::Color(255, 248, 250, 252),
                                          copied ? Gdiplus::Color(255, 167, 243, 208) : Gdiplus::Color(255, 226, 232, 240), 1.0f);
                        DrawTextGdip(g, copied ? L"Copied" : L"Copy", cpX, hy - 1.0f * s, cpW, cpH,
                                     fBadge, copied ? Gdiplus::Color(255, 5, 150, 105) : Gdiplus::Color(255, 71, 85, 105),
                                     Gdiplus::StringAlignmentCenter);
                        if (hy >= y && hy + cpH <= y + cardH) {
                            RECT cpRc = ToRect(cpX, hy - 1.0f * s, cpW, cpH);
                            if (bl.msgIdx == -2) g_AiTranscriptCopyRect = cpRc;
                            else if (bl.msgIdx >= 0 && bl.msgIdx < (int)g_AiCopyBtnRects.size()) g_AiCopyBtnRects[bl.msgIdx] = cpRc;
                        }

                        Gdiplus::SolidBrush aBr(Gdiplus::Color(255, 30, 41, 59));
                        g.DrawString(bl.text.c_str(), -1, &fSmall,
                                     Gdiplus::RectF(bl.x + 12.0f * s, hy + bl.hdrBarH, bl.w - 24.0f * s, bl.textH), &wrapFmt, &aBr);
                    }
                }
                curY += bl.h + gapY;
            }

            if (g_AiMaxScrollY > 0.5f) {
                float trackX = x0 + pad + innerW - 8.0f * s;
                float trackY = y + 8.0f * s;
                float trackH = cardH - 16.0f * s;
                float thumbH = (std::max)(28.0f * s, trackH * (viewH / totalH));
                float thumbY = trackY + (trackH - thumbH) * (g_AiScrollY / g_AiMaxScrollY);
                g_AiThumbRect = ToRect(trackX - 6.0f * s, thumbY, 14.0f * s, thumbH);
                FillRoundRectGdip(g, trackX, thumbY, 4.5f * s, thumbH, 2.2f * s,
                                  g_AiScrollDragging ? Gdiplus::Color(255, 100, 116, 139) : Gdiplus::Color(255, 148, 163, 184),
                                  Gdiplus::Color(0,0,0,0), 0.0f);
            }
            g.ResetClip();
        }
    }

    // ── Attached Screenshot Chip ────────────────────────────────────────────
    if (!g_AiAttachedJpeg.empty() && m.chipH > 0.0f) {
        wchar_t chipBuf[96];
        _snwprintf(chipBuf, 96, L"Screenshot attached (%ux%u)", (unsigned)g_AiAttachedW, (unsigned)g_AiAttachedH);
        chipBuf[95] = 0;
        FillRoundRectGdip(g, x0 + pad, m.chipY, innerW, m.chipH, 7.0f * s,
                          Gdiplus::Color(255, 236, 253, 245), Gdiplus::Color(255, 167, 243, 208), 1.0f);
        DrawTextGdip(g, chipBuf, x0 + pad + 10.0f * s, m.chipY, innerW - 44.0f * s, m.chipH,
                     fBadge, Gdiplus::Color(255, 5, 150, 105), Gdiplus::StringAlignmentNear);
        float clrW = 28.0f * s;
        float clrX = x0 + pad + innerW - clrW;
        g_AiShotChipClearRect = ToRect(clrX, m.chipY, clrW, m.chipH);
        DrawTextGdip(g, L"\u00D7", clrX, m.chipY, clrW, m.chipH,
                     fMed, Gdiplus::Color(255, 5, 150, 105), Gdiplus::StringAlignmentCenter);
    } else {
        g_AiShotChipClearRect = {0,0,0,0};
    }

    // ── Prompt / Transcript Box (with Mic icon inside bottom-right) ────────
    FillRoundRectGdip(g, x0 + pad, promptY, innerW, promptH, 11.0f * s,
                      Gdiplus::Color(255, 255, 255, 255), Gdiplus::Color(255, 203, 213, 225), 1.0f);
    if (!g_hAiPromptEdit || !IsWindow(g_hAiPromptEdit) || !IsWindowVisible(g_hAiPromptEdit)) {
        DrawTextGdipWrap(g, L"Live transcript appears here \u2014 edit or type a prompt before sending...",
                         x0 + pad + 14.0f * s, promptY + 12.0f * s, innerW - 56.0f * s, promptH - 24.0f * s,
                         fSmall, Gdiplus::Color(255, 100, 116, 139), Gdiplus::StringAlignmentNear, Gdiplus::StringAlignmentNear);
    }
    float micSz = 30.0f * s;
    float micX = x0 + pad + innerW - micSz - 8.0f * s;
    float micY = promptY + promptH - micSz - 8.0f * s;
    bool micOn = g_AiMicRecording.load();
    g_AiMicBtnRect = ToRect(micX, micY, micSz, micSz);
    FillRoundRectGdip(g, micX, micY, micSz, micSz, micSz * 0.5f,
                      micOn ? Gdiplus::Color(255, 254, 226, 226) : Gdiplus::Color(255, 241, 245, 249),
                      micOn ? Gdiplus::Color(255, 248, 113, 113) : Gdiplus::Color(255, 226, 232, 240), 1.0f);
    DrawSidebarVectorIcon(g, 5, micX + micSz * 0.5f, micY + micSz * 0.5f,
                          micOn ? Gdiplus::Color(255, 220, 38, 38) : Gdiplus::Color(255, 51, 65, 85), 0.92f * s);

    // ── Bottom Action Bar (Screenshot on AI Agent / Chat | Send) ────────────
    float sendW = 92.0f * s;
    if (g_AiFallbackTab != 0) {
        float shotW = 124.0f * s;
        float shotX = x0 + pad;
        g_AiShotBtnRect = ToRect(shotX, footY, shotW, footH);
        FillRoundRectGdip(g, shotX, footY, shotW, footH, 9.0f * s,
                          Gdiplus::Color(255, 248, 250, 252), Gdiplus::Color(255, 226, 232, 240), 1.0f);
        DrawSidebarVectorIcon(g, 4, shotX + 20.0f * s, footY + footH * 0.5f, Gdiplus::Color(255, 51, 65, 85), 0.92f * s);
        DrawTextGdip(g, L"Screenshot", shotX + 34.0f * s, footY, shotW - 40.0f * s, footH, fMed, Gdiplus::Color(255, 30, 41, 59), Gdiplus::StringAlignmentNear);
    } else {
        g_AiShotBtnRect = {0,0,0,0};
    }

    float sendX = x0 + w - pad - sendW;
    g_AiSendBtnRect = ToRect(sendX, footY, sendW, footH);
    bool busy = g_AiBusy.load();
    FillRoundRectGdip(g, sendX, footY, sendW, footH, 9.0f * s,
                      busy ? Gdiplus::Color(255, 165, 180, 252) : Gdiplus::Color(255, 79, 70, 229), Gdiplus::Color(0,0,0,0), 0.0f);
    DrawTextGdip(g, busy ? L"..." : L"Send", sendX + 14.0f * s, footY, sendW - 40.0f * s, footH, fMed, Gdiplus::Color(255, 255, 255, 255), Gdiplus::StringAlignmentNear);
    DrawSidebarVectorIcon(g, 14, sendX + sendW - 20.0f * s, footY + footH * 0.5f, Gdiplus::Color(255, 255, 255, 255), 0.92f * s);
}

LRESULT CALLBACK KbdHookProc(int code, WPARAM wp, LPARAM lp);

static void ToggleFullscreen(HWND hWnd) {
    g_IsFullscreen = !g_IsFullscreen;
    if (g_IsFullscreen) {
        GetWindowRect(hWnd, &g_SavedRect);
        HMONITOR hMon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{sizeof(MONITORINFO)};
        RECT mr = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        if (hMon && GetMonitorInfoA(hMon, &mi)) mr = mi.rcMonitor;
        SetWindowLongPtrA(hWnd, GWL_STYLE, WS_POPUP | WS_CLIPCHILDREN | WS_VISIBLE);
        SetWindowPos(hWnd, HWND_TOPMOST, mr.left, mr.top, mr.right - mr.left, mr.bottom - mr.top, SWP_FRAMECHANGED);
        if (!g_hKbdHook && g_ClientHInst) {
            g_hKbdHook = SetWindowsHookEx(WH_KEYBOARD_LL, KbdHookProc, g_ClientHInst, 0);
        }
    } else {
        if (g_hKbdHook) { UnhookWindowsHookEx(g_hKbdHook); g_hKbdHook = NULL; }
        SetWindowLongPtrA(hWnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN | WS_VISIBLE);
        SetWindowPos(hWnd, HWND_NOTOPMOST, g_SavedRect.left, g_SavedRect.top,
                     g_SavedRect.right - g_SavedRect.left, g_SavedRect.bottom - g_SavedRect.top, SWP_FRAMECHANGED);
    }
    InvalidateRect(hWnd, NULL, TRUE);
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
            g_AiScrollDragging = false;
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
        g_AiProviderReady = false;
        g_AiSessionReady = false;
        g_AiSessionId.clear();
        g_AiMessages.clear();
        g_AiTranscriptText.clear();
        CreateAiSessionAsync(hWnd);
        return 0;
    }
    case WM_APP_AI_SESSION_READY: {
        AiSessionResult* result = reinterpret_cast<AiSessionResult*>(lp);
        if (result) {
            if (result->ok && !result->sessionId.empty()) {
                g_AiSessionId = result->sessionId;
                g_AiSessionReady = true;
                g_AiStatusIsError = false;
                g_AiLastStatus = "AI session ready";
                const std::string key = (g_AiProviderIdx == 1) ? g_AiGeminiKey : g_AiOpenAiKey;
                if (!key.empty()) ConfigureAiProviderAsync(hWnd);
                else g_AiLastStatus = "AI session ready · add an API key";
            } else {
                g_AiSessionReady = false;
                g_AiStatusIsError = true;
                g_AiLastStatus = result->error.empty() ? "Could not create AI session." : result->error;
            }
            delete result;
        }
        InvalidateRect(hWnd, NULL, FALSE);
        return 0;
    }
    case WM_APP_AI_PROVIDER_READY: {
        AiAsyncResult* result = reinterpret_cast<AiAsyncResult*>(lp);
        if (result) {
            g_AiProviderReady = result->ok;
            g_AiStatusIsError = !result->ok;
            g_AiLastStatus = result->ok ? "AI backend ready" :
                (result->error.empty() ? "Could not configure AI provider." : result->error);
            delete result;
        }
        InvalidateRect(hWnd, NULL, FALSE);
        return 0;
    }
    case WM_APP_AI_RESPONSE: {
        AiAsyncResult* res = reinterpret_cast<AiAsyncResult*>(lp);
        g_AiBusy = false;
        if (res) {
            if (res->ok) {
                g_AiMessages.push_back(AiChatTurn{"assistant", res->text, false});
                g_AiStatusIsError = false;
                g_AiLastStatus = "Ready";
                g_AiFallbackTab = 1;
            } else {
                g_AiMessages.push_back(AiChatTurn{"assistant", "[Error] " + res->error, false});
                g_AiStatusIsError = true;
                g_AiLastStatus = res->error;
            }
            delete res;
        }
        SyncAiOutputEditText(hWnd);
        return 0;
    }
    case WM_APP_AI_TRANSCRIPT: {
        AiAsyncResult* result = reinterpret_cast<AiAsyncResult*>(lp);
        g_AiBusy = false;
        if (result) {
            if (result->hasTranscript && !result->transcript.empty()) {
                if (!g_AiTranscriptText.empty()) g_AiTranscriptText += "\n\n";
                g_AiTranscriptText += result->transcript;
                g_AiMessages.push_back(AiChatTurn{"user", result->transcript, false});
                if (result->ok && !result->text.empty()) {
                    g_AiMessages.push_back(AiChatTurn{"assistant", result->text, false});
                    g_AiStatusIsError = false;
                    g_AiLastStatus = "Ready";
                } else {
                    const std::string message = result->error.empty()
                        ? "The transcript did not contain an actionable question."
                        : result->error;
                    g_AiMessages.push_back(AiChatTurn{"assistant", "[Notice] " + message, false});
                    g_AiStatusIsError = !result->error.empty();
                    g_AiLastStatus = message;
                }
            } else if (result->ok && !result->text.empty()) {
                g_AiMessages.push_back(AiChatTurn{"assistant", result->text, false});
                g_AiStatusIsError = false;
                g_AiLastStatus = "Ready";
            } else {
                const std::string message = result->error.empty() ? "Transcription failed" : result->error;
                g_AiMessages.push_back(AiChatTurn{"assistant", "[Error] " + message, false});
                g_AiStatusIsError = true;
                g_AiLastStatus = message;
            }
            delete result;
        }
        g_AiFallbackTab = 1;
        SyncAiOutputEditText(hWnd);
        InvalidateRect(hWnd, NULL, FALSE);
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        if ((HWND)lp == g_hAiPromptEdit) {
            SetTextColor((HDC)wp, RGB(15, 23, 42));
            SetBkColor((HDC)wp, RGB(255, 255, 255));
            if (!g_AiPromptBgBrush) g_AiPromptBgBrush = CreateSolidBrush(RGB(255, 255, 255));
            return (LRESULT)g_AiPromptBgBrush;
        }
        return DefWindowProcA(hWnd, msg, wp, lp);
    }
    case WM_COMMAND: {
        if (LOWORD(wp) == IDC_AI_PROMPT_EDIT && HIWORD(wp) == EN_CHANGE && g_hAiPromptEdit && IsWindow(g_hAiPromptEdit)) {
            static bool s_PromptWasEmpty = true;
            bool isEmpty = (GetWindowTextLengthW(g_hAiPromptEdit) == 0);
            if (isEmpty != s_PromptWasEmpty || isEmpty) {
                s_PromptWasEmpty = isEmpty;
                InvalidateRect(g_hAiPromptEdit, NULL, TRUE);
            }
            return 0;
        }
        return DefWindowProcA(hWnd, msg, wp, lp);
    }
    case WM_SETCURSOR: {
        if (LOWORD(lp) == HTCLIENT) {
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hWnd, &pt);
            if (g_EnableAiPanel) {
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
            if (PtInRect(&g_ShotToastViewRect, pt)) {
                SetCursor(LoadCursor(NULL, IDC_HAND));
                return TRUE;
            }
            int hit = HitTestSidebar(pt);
            if (hit != SB_HOVER_NONE) {
                SetCursor(LoadCursor(NULL, IDC_HAND));
                return TRUE;
            }
            if (g_EnableAiPanel && g_AiPanelVisible && !(g_AiChildHwnd && IsWindow(g_AiChildHwnd))) {
                if (PtInRect(&g_AiMicBtnRect, pt)) {
                    SetCursor(LoadCursor(NULL, IDC_HAND));
                    return TRUE;
                }
                if (PtInRect(&g_AiPromptBoxRect, pt)) {
                    SetCursor(LoadCursor(NULL, IDC_IBEAM));
                    return TRUE;
                }
                bool copyHover = PtInRect(&g_AiTranscriptCopyRect, pt);
                for (const auto& crc : g_AiCopyBtnRects) {
                    if (PtInRect(&crc, pt)) { copyHover = true; break; }
                }
                if (copyHover || PtInRect(&g_AiCollapseBtnRect, pt) || PtInRect(&g_AiNewBtnRect, pt) || PtInRect(&g_AiApiKeyBtnRect, pt) ||
                    PtInRect(&g_AiTabRects[0], pt) || PtInRect(&g_AiTabRects[1], pt) ||
                    PtInRect(&g_AiDropRects[0], pt) || PtInRect(&g_AiDropRects[1], pt) || PtInRect(&g_AiDropRects[2], pt) ||
                    PtInRect(&g_AiMicBtnRect, pt) || PtInRect(&g_AiShotBtnRect, pt) || PtInRect(&g_AiSendBtnRect, pt) ||
                    PtInRect(&g_AiShotChipClearRect, pt) || PtInRect(&g_AiThumbRect, pt)) {
                    SetCursor(LoadCursor(NULL, IDC_HAND));
                    return TRUE;
                }
            }
            int vw = GetViewerWidth();
            if (g_SidebarOpen && pt.x >= g_SidebarX && pt.x < vw) {
                SetCursor(LoadCursor(NULL, IDC_ARROW));
                return TRUE;
            }
        }
        return DefWindowProcA(hWnd, msg, wp, lp);
    }
    case WM_TIMER: {
        static uint64_t lastRecUiTick = 0;
        if(wp==4) {
            uint64_t now = GetTickCount64();
            bool toastExpired = (g_ShotToastTick != 0 && (now - g_ShotToastTick) >= 5000);
            if (toastExpired) { g_ShotToastTick = 0; g_ShotToastViewRect = {0,0,0,0}; }
            bool copyExpired = (g_AiCopiedIdx != -1 && g_AiCopiedTick != 0 && (now - g_AiCopiedTick) >= 1500);
            if (copyExpired) { g_AiCopiedIdx = -1; g_AiCopiedTick = 0; }
            if (g_FrameDirty.exchange(false) || toastExpired || copyExpired || (g_SidebarOpen && g_RecActive.load() && now - lastRecUiTick >= 500)) {
                lastRecUiTick = now;
                InvalidateRect(hWnd, 0, FALSE);
            }
        } 
        if(wp==1){ int vw=GetViewerWidth(); int sbW=GetSidebarWidth(hWnd,vw,g_WinH); int target=g_SidebarOpen?(std::max)(0, vw-sbW):vw; if(g_SidebarX!=target){ g_SidebarX+=(target>g_SidebarX?75:-75); if(abs(g_SidebarX-target)<75)g_SidebarX=target; InvalidateRect(hWnd,0,FALSE); } else KillTimer(hWnd,1); }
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
                int relayReconnectAttempts = 0;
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

                    if(relaySession && g_Relay.Open(g_SignalingHost, g_SignalingPort, "client", session, "", g_SignalingPort==443)){
                        relayReconnectAttempts = 0;
                        g_UsingRelay = true; 
                        auto req = MakeConnectRequest();
                        g_Relay.Send(req.data(), (uint32_t)req.size());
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
                        if (denied) { g_Relay.Close(); PostWindowTitle(hWnd, "Gupt - Connection denied"); break; }
                        if(verified){
                            g_IsConnected = true; PostWindowTitle(hWnd, "Gupt - Connected (Relay)");
                            PushEv(shared::SerializeRawMessage(shared::MessageType::RefreshRequest, nullptr, 0));
                            while(g_IsConnected && g_Relay.connected && IsWindow(hWnd)){
                                auto d = g_Relay.Recv(); if(d.empty()){ Sleep(5); continue; }
                                auto msgs = gupt::shared::DeserializeMessages(d);
                                int lastVid = -1; for(int i=(int)msgs.size()-1; i>=0; --i) if(msgs[i].first == gupt::shared::MessageType::FrameData) { lastVid = i; break; }
                                for(int i=0; i<(int)msgs.size(); ++i){ if(i == lastVid) { ProcessFrame(msgs[i].second, hWnd); if (msgs[i].second.size() >= sizeof(shared::FrameDataHeader)) { shared::FrameDataHeader header{}; memcpy(&header, msgs[i].second.data(), sizeof(header)); PushEv(shared::SerializeMessage(shared::MessageType::FrameAck, shared::FrameAck{header.frameNumber})); } } else if(msgs[i].first == gupt::shared::MessageType::ClipboardText){ auto& p = msgs[i].second; std::string s((char*)p.data(),p.size()); g_clientLastFromHost=s; int wn=MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,0,0); if(wn>0){ HGLOBAL m=GlobalAlloc(GMEM_MOVEABLE,wn*sizeof(wchar_t)); wchar_t* d=(wchar_t*)GlobalLock(m); MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,d,wn); GlobalUnlock(m); if(OpenClipboard(NULL)){EmptyClipboard();SetClipboardData(CF_UNICODETEXT,m);CloseClipboard();} } } }
                            }
                            g_IsConnected = false;
                            { std::lock_guard<std::mutex> lock(g_EvMtx); g_EvQueue.clear(); }
                            { std::lock_guard<std::mutex> lock(g_FrameMutex); g_LatestFrame.clear(); g_FrameW = g_FrameH = 0; }
                            g_FrameDirty = true;
                            g_Relay.Close();
                            if (g_Relay.permanentFailure.load()) {
                                PostWindowTitle(hWnd, "Gupt - Session expired or invalid");
                                break;
                            }
                        } else {
                            g_Relay.Close();
                            if (g_Relay.permanentFailure.load()) {
                                PostWindowTitle(hWnd, "Gupt - Session expired or invalid");
                                break;
                            }
                            relayReconnectAttempts += 1;
                            PostWindowTitle(hWnd, "Gupt - Handshake failed, retrying...");
                            Sleep(ComputeRelayBackoffMs(relayReconnectAttempts));
                        }
                    } else {
                        if (relaySession && g_Relay.permanentFailure.load()) {
                            g_Relay.Close();
                            PostWindowTitle(hWnd, "Gupt - Session expired or invalid");
                            break;
                        }
                        relayReconnectAttempts += 1;
                        PostWindowTitle(hWnd, "Gupt - Connection failed, retrying...");
                        Sleep(ComputeRelayBackoffMs(relayReconnectAttempts));
                    }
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
        if(g_IsConnected && !g_DrawingFrame.empty()){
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
        DrawScreenshotToast(g_BackDC, vw, g_WinH);
        DrawSidebarUI(g_BackDC, vw, g_WinH);
        if (g_EnableAiPanel && g_AiPanelVisible) {
            RECT splitRect = {vw, 0, vw + kSplitterWidth, g_WinH};
            HBRUSH sb = CreateSolidBrush(RGB(241, 245, 249));
            FillRect(g_BackDC, &splitRect, sb);
            DeleteObject(sb);
            HPEN spPen = CreatePen(PS_SOLID, 1, RGB(226, 232, 240));
            HPEN oldSp = (HPEN)SelectObject(g_BackDC, spPen);
            MoveToEx(g_BackDC, vw, 0, NULL); LineTo(g_BackDC, vw, g_WinH);
            MoveToEx(g_BackDC, vw + kSplitterWidth - 1, 0, NULL); LineTo(g_BackDC, vw + kSplitterWidth - 1, g_WinH);
            SelectObject(g_BackDC, oldSp); DeleteObject(spPen);
            g_AiToggleBtnRect = {vw + 1, 18, vw + kSplitterWidth - 1, 82};
            core::ui::DrawRoundedRect(g_BackDC, g_AiToggleBtnRect, 4, RGB(255, 255, 255), RGB(203, 213, 225), 1);
            SetTextColor(g_BackDC, RGB(71, 85, 105));
            SetBkMode(g_BackDC, TRANSPARENT);
            DrawTextA(g_BackDC, ">", -1, &g_AiToggleBtnRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            RECT grip = {vw + 4, g_WinH / 2 - 22, vw + kSplitterWidth - 4, g_WinH / 2 + 22};
            HBRUSH gb = CreateSolidBrush(RGB(203, 213, 225));
            FillRect(g_BackDC, &grip, gb);
            DeleteObject(gb);
            if (!hasChildWindow && paintW > vw + kSplitterWidth) {
                std::string statusMsg;
                gupt::core::lifecycle::BackendState bState;
                {
                    std::lock_guard<std::mutex> lk(g_BackendUiMtx);
                    statusMsg = g_BackendUiText;
                    bState = g_BackendUiState;
                }
                DrawAiAssistantFallbackUI(g_BackDC, vw + kSplitterWidth, 0, paintW - (vw + kSplitterWidth), g_WinH, bState, statusMsg);
            }
        } else {
            g_AiToggleBtnRect = {0,0,0,0};
        }
        BitBlt(hdc,0,0,paintW,g_WinH,g_BackDC,0,0,SRCCOPY); EndPaint(hWnd,&ps); break;
    }
    case WM_ERASEBKGND: return 1;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: {
        if (wp == VK_F11 && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && !IsAiPanelFocused(hWnd) && GetForegroundWindow() == hWnd) {
            ToggleFullscreen(hWnd);
            return 0;
        }
        if (wp == 'S' && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) &&
            (GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_SHIFT) & 0x8000) &&
            !IsAiPanelFocused(hWnd) && GetForegroundWindow() == hWnd) {
            TakeRemoteScreenshot(hWnd);
            return 0;
        }
        if (IsAiPanelFocused(hWnd) || !g_ViewerFocused || GetForegroundWindow() != hWnd) {
            return DefWindowProcA(hWnd, msg, wp, lp);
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
        if (g_EnableAiPanel && g_AiPanelVisible && !(g_AiChildHwnd && IsWindow(g_AiChildHwnd)) &&
            PtInRect(&g_AiCardRect, pt) && g_AiMaxScrollY > 0.5f) {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            g_AiScrollY -= (float)delta * 48.0f / (float)WHEEL_DELTA;
            if (g_AiScrollY < 0.0f) g_AiScrollY = 0.0f;
            if (g_AiScrollY > g_AiMaxScrollY) g_AiScrollY = g_AiMaxScrollY;
            InvalidateRect(hWnd, NULL, FALSE);
            return 0;
        }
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
        if (msg == WM_LBUTTONUP && (g_SplitterDragging || g_AiScrollDragging)) {
            g_SplitterDragging = false;
            g_AiScrollDragging = false;
            ReleaseCapture();
            return 0;
        }
        if (g_EnableAiPanel && msg == WM_LBUTTONDOWN) {
            if (PtInRect(&g_AiToggleBtnRect, pt) || (g_AiPanelVisible && !(g_AiChildHwnd && IsWindow(g_AiChildHwnd)) && PtInRect(&g_AiCollapseBtnRect, pt))) {
                ClearViewerFocus(hWnd);
                g_AiPanelVisible = !g_AiPanelVisible;
                if (g_BackDC) { DeleteDC(g_BackDC); g_BackDC = NULL; }
                if (g_BackBmp) { DeleteObject(g_BackBmp); g_BackBmp = NULL; }
                LayoutAiPanel(hWnd);
                InvalidateRect(hWnd, NULL, TRUE);
                return 0;
            }
            if (g_AiPanelVisible && !(g_AiChildHwnd && IsWindow(g_AiChildHwnd))) {
                if (PtInRect(&g_AiNewBtnRect, pt)) {
                    ClearViewerFocus(hWnd);
                    g_AiMessages.clear();
                    g_AiTranscriptText.clear();
                    g_AiAttachedJpeg.clear();
                    g_AiAttachedW = 0; g_AiAttachedH = 0;
                    g_AiStatusIsError = false;
                    g_AiLastStatus = "Starting a new AI conversation...";
                    g_AiSessionReady = false;
                    g_AiProviderReady = false;
                    if (g_hAiPromptEdit && IsWindow(g_hAiPromptEdit)) {
                        SetWindowTextW(g_hAiPromptEdit, L"");
                        InvalidateRect(g_hAiPromptEdit, NULL, TRUE);
                    }
                    SyncAiOutputEditText(hWnd);
                    CreateAiSessionAsync(hWnd);
                    return 0;
                }
                if (PtInRect(&g_AiApiKeyBtnRect, pt)) {
                    ClearViewerFocus(hWnd);
                    ShowAiApiKeysDialog(hWnd);
                    return 0;
                }
                for (int di = 0; di < 3; ++di) {
                    if (PtInRect(&g_AiDropRects[di], pt)) {
                        ClearViewerFocus(hWnd);
                        HandleAiDropdownPopup(hWnd, di);
                        return 0;
                    }
                }
                for (int ti = 0; ti < 2; ++ti) {
                    if (PtInRect(&g_AiTabRects[ti], pt)) {
                        ClearViewerFocus(hWnd);
                        g_AiFallbackTab = ti;
                        SyncAiOutputEditText(hWnd);
                        return 0;
                    }
                }
                if (PtInRect(&g_AiShotChipClearRect, pt)) {
                    ClearViewerFocus(hWnd);
                    g_AiAttachedJpeg.clear();
                    g_AiAttachedW = 0; g_AiAttachedH = 0;
                    LayoutAiPromptEdit(hWnd);
                    InvalidateRect(hWnd, NULL, FALSE);
                    return 0;
                }
                if (PtInRect(&g_AiMicBtnRect, pt)) {
                    ClearViewerFocus(hWnd);
                    ToggleAiMicCapture(hWnd);
                    return 0;
                }
                if (PtInRect(&g_AiShotBtnRect, pt)) {
                    ClearViewerFocus(hWnd);
                    AttachAiScreenshot(hWnd);
                    return 0;
                }
                if (PtInRect(&g_AiSendBtnRect, pt)) {
                    ClearViewerFocus(hWnd);
                    SendAiPrompt(hWnd);
                    return 0;
                }
                if (g_AiFallbackTab == 0 && PtInRect(&g_AiTranscriptCopyRect, pt) && !g_AiTranscriptText.empty()) {
                    ClearViewerFocus(hWnd);
                    if (CopyUtf8ToClipboard(hWnd, g_AiTranscriptText)) {
                        g_AiCopiedIdx = -2;
                        g_AiCopiedTick = GetTickCount64();
                        InvalidateRect(hWnd, NULL, FALSE);
                    }
                    return 0;
                }
                if (g_AiFallbackTab == 1 || g_AiFallbackTab == 2) {
                    for (size_t ci = 0; ci < g_AiCopyBtnRects.size() && ci < g_AiMessages.size(); ++ci) {
                        if (PtInRect(&g_AiCopyBtnRects[ci], pt)) {
                            ClearViewerFocus(hWnd);
                            if (CopyUtf8ToClipboard(hWnd, g_AiMessages[ci].text)) {
                                g_AiCopiedIdx = (int)ci;
                                g_AiCopiedTick = GetTickCount64();
                                InvalidateRect(hWnd, NULL, FALSE);
                            }
                            return 0;
                        }
                    }
                }
                if (PtInRect(&g_AiThumbRect, pt) && g_AiMaxScrollY > 0.5f) {
                    ClearViewerFocus(hWnd);
                    g_AiScrollDragging = true;
                    g_AiScrollDragStartMouseY = pt.y;
                    g_AiScrollDragStartScrollY = g_AiScrollY;
                    SetCapture(hWnd);
                    return 0;
                }
                if (PtInRect(&g_AiPromptBoxRect, pt)) {
                    ClearViewerFocus(hWnd);
                    if (g_hAiPromptEdit && IsWindow(g_hAiPromptEdit)) {
                        SetFocus(g_hAiPromptEdit);
                    }
                    return 0;
                }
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
        if (msg == WM_LBUTTONDOWN && PtInRect(&g_ShotToastViewRect, pt) && !g_LastShotPath.empty()) {
            ClearViewerFocus(hWnd);
            ShellExecuteW(NULL, L"open", g_LastShotPath.c_str(), NULL, NULL, SW_SHOWNORMAL);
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
        if (g_SidebarOpen && pt.x >= g_SidebarX && pt.x < vw) {
            ClearViewerFocus(hWnd);
            if (msg == WM_LBUTTONDOWN) {
                int hit = HitTestSidebar(pt);
                switch (hit) {
                case SB_HOVER_PIN:         g_SbPinned = !g_SbPinned; InvalidateRect(hWnd, 0, FALSE); break;
                case SB_HOVER_CLOSE:       g_SidebarOpen = false; SetTimer(hWnd, 1, 10, 0); break;
                case SB_HOVER_DISCONNECT:  PostQuitMessage(0); break;
                case SB_HOVER_FULLSCREEN:  ToggleFullscreen(hWnd); break;
                case SB_HOVER_CAPTURE_HDR: g_SbCaptureOpen = !g_SbCaptureOpen; InvalidateRect(hWnd, 0, FALSE); break;
                case SB_HOVER_STOP: case SB_HOVER_AUDIO: HandleRecordingClick(hWnd, pt); InvalidateRect(hWnd, 0, FALSE); break;
                case SB_HOVER_MENU0: case SB_HOVER_MENU1: case SB_HOVER_MENU2: case SB_HOVER_MENU3: {
                    int idx = hit - SB_HOVER_MENU0;
                    if (idx == 0) {
                        TakeRemoteScreenshot(hWnd);
                        break;
                    }
                    g_SbActiveMenu = (g_SbActiveMenu == idx) ? -1 : idx;
                    if (g_EnableAiPanel && idx >= 1 && idx <= 3) {
                        g_AiFallbackTab = idx - 1; // 1->Transcript, 2->AI Agent, 3->Chat
                        if (!g_AiPanelVisible) {
                            g_AiPanelVisible = true;
                            if (g_BackDC) { DeleteDC(g_BackDC); g_BackDC = NULL; }
                            if (g_BackBmp) { DeleteObject(g_BackBmp); g_BackBmp = NULL; }
                        }
                        if (!g_SbPinned) {
                            g_SidebarOpen = false;
                            KillTimer(hWnd, 1);
                            g_SidebarX = GetViewerWidth();
                        }
                        LayoutAiPanel(hWnd, true);
                        SyncAiOutputEditText(hWnd);
                    }
                    InvalidateRect(hWnd, 0, FALSE);
                    break;
                }
                case SB_HOVER_PREF_HDR:    g_SbPrefOpen = !g_SbPrefOpen; InvalidateRect(hWnd, 0, FALSE); break;
                case SB_HOVER_CLIPBOARD:   g_ClipboardSyncEnabled = !g_ClipboardSyncEnabled; InvalidateRect(hWnd, 0, FALSE); break;
                default: break;
                }
            }
            return 0;
        }
        if (g_SidebarOpen && !g_SbPinned && (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN)) {
            g_SidebarOpen = false;
            SetTimer(hWnd, 1, 10, 0);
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
        if (g_AiScrollDragging && g_AiMaxScrollY > 0.5f) {
            float cardH = (float)(std::max)(1L, g_AiCardRect.bottom - g_AiCardRect.top);
            float thumbH = (float)(std::max)(1L, g_AiThumbRect.bottom - g_AiThumbRect.top);
            float travel = (std::max)(1.0f, cardH - 16.0f - thumbH);
            float dy = (float)(y - g_AiScrollDragStartMouseY);
            g_AiScrollY = g_AiScrollDragStartScrollY + dy * (g_AiMaxScrollY / travel);
            if (g_AiScrollY < 0.0f) g_AiScrollY = 0.0f;
            if (g_AiScrollY > g_AiMaxScrollY) g_AiScrollY = g_AiMaxScrollY;
            InvalidateRect(hWnd, NULL, FALSE);
            return 0;
        }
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
        POINT pt{x, y};
        int newHover = HitTestSidebar(pt);
        if (newHover != g_SbHover) { g_SbHover = newHover; InvalidateRect(hWnd, 0, FALSE); }
        int vw = GetViewerWidth();
        if (g_SidebarOpen && x >= g_SidebarX && x < vw) break;
        static uint64_t lastMove = 0; uint64_t now = GetTickCount64(); if(now - lastMove < 4) break; lastMove = now;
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
    LoadAiApiKeys();
    g_hAiPromptEdit = CreateWindowExW(
        0, L"EDIT", L"",
        WS_CHILD | ES_LEFT | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN,
        0, 0, 100, 40,
        hWnd, (HMENU)(INT_PTR)IDC_AI_PROMPT_EDIT, hInst, NULL
    );
    if (g_hAiPromptEdit) {
        g_OrigAiPromptEditProc = (WNDPROC)SetWindowLongPtrW(g_hAiPromptEdit, GWLP_WNDPROC, (LONG_PTR)AiPromptEditProc);
    }
    LayoutAiPanel(hWnd, true);
    AddClipboardFormatListener(hWnd); SetTimer(hWnd,4,33,0);
    g_RecQuit = false;
    g_RecThread = std::thread(RecordingLoop);
    g_Client.SetMessageCallback([hWnd](gupt::shared::MessageType t,const std::vector<uint8_t>& p){
        if(t==gupt::shared::MessageType::ConnectResponse && p.size() == sizeof(gupt::shared::ConnectResponse) && p[0] <= 1){
            auto res = reinterpret_cast<const gupt::shared::ConnectResponse*>(p.data());
            g_IsConnected = res->accepted;
            PostWindowTitle(hWnd, res->accepted ? "Gupt - Connected (LAN)" : "Gupt - Connection denied");
        } else if(t==gupt::shared::MessageType::Disconnect) {
            g_IsConnected = false;
            PostWindowTitle(hWnd, "Gupt - Disconnected");
        } else if(g_IsConnected && t==gupt::shared::MessageType::FrameData)ProcessFrame(p,hWnd); else if(g_IsConnected && t==gupt::shared::MessageType::ClipboardText && p.size() <= 1024*1024){ std::string s((char*)p.data(),p.size()); g_clientLastFromHost=s; int wn=MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,0,0); if(wn>0){ HGLOBAL m=GlobalAlloc(GMEM_MOVEABLE,wn*sizeof(wchar_t)); wchar_t* d=(wchar_t*)GlobalLock(m); MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,d,wn); GlobalUnlock(m); if(OpenClipboard(NULL)){EmptyClipboard();SetClipboardData(CF_UNICODETEXT,m);CloseClipboard();} } } });
    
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
        g_AiServiceToken = gupt::core::lifecycle::BackendProcessManager::GenerateRandomHexToken(32);
        SetEnvironmentVariableA("GUPT_SERVICE_TOKEN", g_AiServiceToken.c_str());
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
    if (g_RecThread.joinable()) g_RecThread.join();
    g_AiMicStop = true;
    if (g_AiMicThread.joinable()) g_AiMicThread.join();
    if (g_hKbdHook) { UnhookWindowsHookEx(g_hKbdHook); g_hKbdHook = NULL; }
    if (g_AiChildHwnd && IsWindow(g_AiChildHwnd)) {
        PostMessageW(g_AiChildHwnd, WM_CLOSE, 0, 0);
    }
    if (IsWindow(hWnd)) {
        DestroyWindow(hWnd);
    }
    g_hAiPromptEdit = NULL;
    if (g_AiPromptFont) { DeleteObject(g_AiPromptFont); g_AiPromptFont = NULL; }
    if (g_AiPromptBgBrush) { DeleteObject(g_AiPromptBgBrush); g_AiPromptBgBrush = NULL; }
    if (g_AiChildProcess) {
        if (WaitForSingleObject(g_AiChildProcess, 2500) != WAIT_OBJECT_0) {
            TerminateProcess(g_AiChildProcess, 0);
        }
        CloseHandle(g_AiChildProcess);
        g_AiChildProcess = NULL;
    }
    backendMgr.Stop();
    SetEnvironmentVariableA("GUPT_SERVICE_TOKEN", NULL);
    if (!g_AiServiceToken.empty()) SecureZeroMemory(g_AiServiceToken.data(), g_AiServiceToken.size());
    g_AiServiceToken.clear();
    g_AiSessionId.clear();
    g_AiSessionReady = false;
    g_AiProviderReady = false;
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
    ULONG_PTR gdipToken = 0; Gdiplus::GdiplusStartupInput gdipInput;
    Gdiplus::GdiplusStartup(&gdipToken, &gdipInput, NULL);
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
            Gdiplus::GdiplusShutdown(gdipToken);
            return 0;
        }
    }
    std::thread(EvSenderLoop).detach();
    WNDCLASSEXA wc={sizeof(WNDCLASSEXA)}; wc.lpfnWndProc=LauncherWndProc; wc.hInstance=h; wc.hIcon=(HICON)LoadImageA(h,MAKEINTRESOURCEA(101),IMAGE_ICON,32,32,0); wc.lpszClassName="GuptL"; wc.hbrBackground=(HBRUSH)GetStockObject(WHITE_BRUSH); wc.hCursor=LoadCursor(0,IDC_ARROW); RegisterClassExA(&wc);
    HDC sdc = GetDC(NULL); float ls = GetLauncherScale(sdc); if (sdc) ReleaseDC(NULL, sdc);
    DWORD style = WS_SYSMENU|WS_CAPTION|WS_MINIMIZEBOX|WS_CLIPCHILDREN|WS_VISIBLE; RECT wr = {0, 0, (LONG)(460.0f * ls), (LONG)(412.0f * ls)}; AdjustWindowRectEx(&wr, style, FALSE, 0);
    int winW = wr.right - wr.left, winH = wr.bottom - wr.top;
    int posX = (GetSystemMetrics(SM_CXSCREEN) - winW) / 2;
    int posY = (GetSystemMetrics(SM_CYSCREEN) - winH) / 2;
    HWND hW=CreateWindowExA(WS_EX_APPWINDOW,"GuptL","Gupt Remote Desktop",style,posX,posY,winW,winH,0,0,h,0);
    if (LauncherIpEditHandle()) SetFocus(LauncherIpEditHandle());
    MSG m; while(GetMessage(&m,0,0,0)){TranslateMessage(&m);DispatchMessage(&m);}
    const LauncherSelection selection = GetLauncherSelection();
    if (!selection.launched) { Gdiplus::GdiplusShutdown(gdipToken); return 0; }
    g_LaunchAsHost = selection.asHost;
    if (!g_LaunchAsHost) g_HostIp = selection.hostIp;
    if(g_LaunchAsHost) RunHostMode(); else RunClientMode(h);
    Gdiplus::GdiplusShutdown(gdipToken);
    return 0;
}
