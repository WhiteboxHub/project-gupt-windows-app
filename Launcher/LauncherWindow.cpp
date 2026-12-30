#include "LauncherWindow.h"
#include "Core/UI/Win32Drawing.h"

#include <commctrl.h>
#include <gdiplus.h>
#include <algorithm>
#include <cmath>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "gdiplus.lib")

#define CLR_BG       RGB(24, 24, 34)
#define CLR_HEADER   RGB(110, 80, 240)
#define CLR_CARD     RGB(34, 34, 50)
#define CLR_BORDER   RGB(45, 45, 70)
#define CLR_ACCENT   RGB(120, 100, 255)
#define CLR_TEXT     RGB(240, 240, 255)

namespace {
HFONT titleFont = nullptr;
HFONT bodyFont = nullptr;
HFONT buttonFont = nullptr;
HWND hostRadio = nullptr;
HWND clientRadio = nullptr;
HWND ipEdit = nullptr;
LauncherSelection selection;

void CreateLauncherControls(HWND window, HINSTANCE instance) {
    titleFont = CreateFontA(24, 0, 0, 0, 900, 0, 0, 0, 0, 0, 0, 0, 0, "Segoe UI");
    bodyFont = CreateFontA(16, 0, 0, 0, 400, 0, 0, 0, 0, 0, 0, 0, 0, "Segoe UI");
    buttonFont = CreateFontA(18, 0, 0, 0, 700, 0, 0, 0, 0, 0, 0, 0, 0, "Segoe UI");

    hostRadio = CreateWindowExA(0, "BUTTON", "Host (Share Screen)",
        WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON, 60, 140, 250, 30,
        window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(101)), instance, nullptr);
    clientRadio = CreateWindowExA(0, "BUTTON", "Client (View Screen)",
        WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON, 60, 180, 250, 30,
        window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(102)), instance, nullptr);
    SendMessage(hostRadio, BM_SETCHECK, BST_CHECKED, 0);

    ipEdit = CreateWindowExA(0, "EDIT", "", WS_CHILD | WS_BORDER,
        60, 225, 300, 32, window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(103)), instance, nullptr);
    CreateWindowExA(0, "BUTTON", "Launch Gupt", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
        60, 290, 140, 42, window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(1)), instance, nullptr);
    CreateWindowExA(0, "BUTTON", "Cancel", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
        220, 290, 140, 42, window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(2)), instance, nullptr);

    SendMessage(hostRadio, WM_SETFONT, reinterpret_cast<WPARAM>(bodyFont), TRUE);
    SendMessage(clientRadio, WM_SETFONT, reinterpret_cast<WPARAM>(bodyFont), TRUE);
    SendMessage(ipEdit, WM_SETFONT, reinterpret_cast<WPARAM>(bodyFont), TRUE);
}
} // namespace

namespace light_ui {
bool g_EnableLightLauncher = true;
HFONT g_FontTitle = nullptr;
HFONT g_FontBody = nullptr;
HFONT g_FontBtn = nullptr;
HWND g_hEditIp = nullptr;
HBRUSH g_LchEditBrush = nullptr;
WNDPROC g_OrigEditProc = nullptr;
bool g_LauncherShareMode = false;
bool g_LauncherEditFocused = false;
bool g_LauncherNeedIdHint = false;
int g_LchHover = 0; // 0=none, 1=tabView, 2=tabShare, 3=input, 4=primaryBtn
RECT g_LchTabViewRect{}, g_LchTabShareRect{}, g_LchInputRect{}, g_LchBtnRect{};
LauncherSelection g_LightSelection;

RECT ToRect(float x, float y, float w, float h) {
    return RECT{ (LONG)std::lround(x), (LONG)std::lround(y), (LONG)std::lround(x + w), (LONG)std::lround(y + h) };
}

void FillRoundRectGdip(Gdiplus::Graphics& g, float x, float y, float w, float h, float r,
                       Gdiplus::Color fill, Gdiplus::Color border, float borderW) {
    if (w <= 1.0f || h <= 1.0f) return;
    float d = (std::min)(r * 2.0f, (std::min)(w, h));
    Gdiplus::GraphicsPath path;
    if (d < 1.0f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
    } else {
        path.AddArc(x, y, d, d, 180.0f, 90.0f);
        path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
        path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
        path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
        path.CloseFigure();
    }
    if (fill.GetA() > 0) {
        Gdiplus::SolidBrush br(fill);
        g.FillPath(&br, &path);
    }
    if (borderW > 0.0f && border.GetA() > 0) {
        Gdiplus::Pen pen(border, borderW);
        pen.SetAlignment(Gdiplus::PenAlignmentInset);
        g.DrawPath(&pen, &path);
    }
}

void DrawTextGdip(Gdiplus::Graphics& g, const wchar_t* text, float x, float y, float w, float h,
                  const Gdiplus::Font& font, Gdiplus::Color col, Gdiplus::StringAlignment hAlign,
                  Gdiplus::StringAlignment vAlign = Gdiplus::StringAlignmentCenter) {
    Gdiplus::SolidBrush br(col);
    Gdiplus::StringFormat fmt;
    fmt.SetAlignment(hAlign);
    fmt.SetLineAlignment(vAlign);
    fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    Gdiplus::RectF rc(x, y, w, h);
    g.DrawString(text, -1, &font, rc, &fmt, &br);
}

void DrawKeyIconGdip(Gdiplus::Graphics& g, float cx, float cy, Gdiplus::Color col, float s) {
    Gdiplus::Pen pen(col, 1.7f * s);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    g.DrawEllipse(&pen, cx - 7.5f * s, cy - 3.6f * s, 7.2f * s, 7.2f * s);
    g.DrawLine(&pen, cx - 0.3f * s, cy, cx + 8.0f * s, cy);
    g.DrawLine(&pen, cx + 4.2f * s, cy, cx + 4.2f * s, cy + 3.2f * s);
    g.DrawLine(&pen, cx + 7.5f * s, cy, cx + 7.5f * s, cy + 3.2f * s);
}

void DrawScreenShareIconGdip(Gdiplus::Graphics& g, float cx, float cy, Gdiplus::Color col, float s) {
    Gdiplus::Pen pen(col, 1.7f * s);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    FillRoundRectGdip(g, cx - 9.0f * s, cy - 7.0f * s, 18.0f * s, 12.0f * s, 2.5f * s, Gdiplus::Color(0,0,0,0), col, 1.7f * s);
    g.DrawLine(&pen, cx - 3.5f * s, cy + 8.0f * s, cx + 3.5f * s, cy + 8.0f * s);
    g.DrawLine(&pen, cx, cy + 5.0f * s, cx, cy + 8.0f * s);
    g.DrawLine(&pen, cx, cy + 1.5f * s, cx, cy - 3.5f * s);
    g.DrawLine(&pen, cx - 2.8f * s, cy - 1.0f * s, cx, cy - 3.5f * s);
    g.DrawLine(&pen, cx + 2.8f * s, cy - 1.0f * s, cx, cy - 3.5f * s);
}

LRESULT CALLBACK LightLauncherEditProc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_KEYDOWN) {
        if (wp == VK_RETURN) { PostMessageA(GetParent(hw), WM_COMMAND, 1, 0); return 0; }
        if (wp == VK_ESCAPE) { PostMessageA(GetParent(hw), WM_CLOSE, 0, 0); return 0; }
    }
    if (msg == WM_CHAR && (wp == VK_RETURN || wp == VK_ESCAPE)) return 0;
    LRESULT res = CallWindowProcW(g_OrigEditProc, hw, msg, wp, lp);
    if (msg == WM_PAINT && GetWindowTextLengthW(hw) == 0) {
        HDC dc = GetDC(hw);
        if (dc) {
            RECT rc{}; GetClientRect(hw, &rc);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(148, 163, 184));
            HFONT oldF = g_FontBody ? (HFONT)SelectObject(dc, g_FontBody) : NULL;
            DrawTextW(dc, L"Enter Session ID (e.g. A1B2C3D4)", -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            if (oldF) SelectObject(dc, oldF);
            ReleaseDC(hw, dc);
        }
    }
    return res;
}

void LayoutLightLauncherEdit(HWND hWnd, int clientW, int clientH) {
    if (!g_hEditIp) return;
    HDC hdc = GetDC(hWnd);
    float s = GetLauncherScale(hdc);
    if (hdc) ReleaseDC(hWnd, hdc);
    (void)clientH;
    const float padX = 36.0f * s;
    const float boxX = padX;
    const float boxW = (float)clientW - padX * 2.0f;
    const float boxY = 216.0f * s;
    const float boxH = 48.0f * s;
    int fontH = (int)(18.0f * s);
    if (fontH < 15) fontH = 15;
    int editX = (int)(boxX + 42.0f * s);
    int editW = (int)(boxW - 56.0f * s);
    int editH = fontH + 6;
    int editY = (int)(boxY + (boxH - (float)editH) * 0.5f);
    if (editW < 80) editW = 80;
    MoveWindow(g_hEditIp, editX, editY, editW, editH, TRUE);
    ShowWindow(g_hEditIp, g_LauncherShareMode ? SW_HIDE : SW_SHOW);
}

int HitTestLightLauncher(POINT pt) {
    if (PtInRect(&g_LchTabViewRect, pt)) return 1;
    if (PtInRect(&g_LchTabShareRect, pt)) return 2;
    if (!g_LauncherShareMode && PtInRect(&g_LchInputRect, pt)) return 3;
    if (PtInRect(&g_LchBtnRect, pt)) return 4;
    return 0;
}

void SubmitLightLauncher(HWND hWnd) {
    g_LightSelection.asHost = g_LauncherShareMode;
    if (!g_LightSelection.asHost) {
        char buf[128] = {};
        GetWindowTextA(g_hEditIp, buf, sizeof(buf));
        std::string s = buf;
        size_t first = s.find_first_not_of(" \t\r\n");
        size_t last = s.find_last_not_of(" \t\r\n");
        if (first == std::string::npos) {
            g_LauncherNeedIdHint = true;
            SetFocus(g_hEditIp);
            InvalidateRect(hWnd, NULL, FALSE);
            return;
        }
        g_LightSelection.hostIp = s.substr(first, last - first + 1);
    } else {
        g_LightSelection.hostIp.clear();
    }
    g_LightSelection.launched = true;
    DestroyWindow(hWnd);
}

LRESULT CALLBACK LightLauncherWndProc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_LightSelection = {};
        HDC hdc = GetDC(hWnd);
        float s = GetLauncherScale(hdc);
        if (hdc) ReleaseDC(hWnd, hdc);
        g_FontTitle = CreateFontW((int)(24.0f * s), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        g_FontBody  = CreateFontW((int)(18.0f * s), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        g_FontBtn   = CreateFontW((int)(18.0f * s), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        g_LchEditBrush = CreateSolidBrush(RGB(255, 255, 255));
        HINSTANCE hi = ((LPCREATESTRUCT)lp)->hInstance;
        g_hEditIp = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0, 0, 100, 24, hWnd, (HMENU)103, hi, NULL);
        SendMessageW(g_hEditIp, WM_SETFONT, (WPARAM)g_FontBody, TRUE);
        g_OrigEditProc = (WNDPROC)SetWindowLongPtrW(g_hEditIp, GWLP_WNDPROC, (LONG_PTR)LightLauncherEditProc);
        RECT cr{}; GetClientRect(hWnd, &cr);
        LayoutLightLauncherEdit(hWnd, cr.right, cr.bottom);
        break;
    }
    case WM_CTLCOLOREDIT: {
        HDC edc = (HDC)wp;
        SetTextColor(edc, RGB(15, 23, 42));
        SetBkColor(edc, RGB(255, 255, 255));
        return (LRESULT)g_LchEditBrush;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE: {
        LayoutLightLauncherEdit(hWnd, LOWORD(lp), HIWORD(lp));
        InvalidateRect(hWnd, NULL, FALSE);
        break;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC hdc = BeginPaint(hWnd, &ps);
        RECT r{}; GetClientRect(hWnd, &r);
        if (r.right > 0 && r.bottom > 0) {
            float s = GetLauncherScale(hdc);
            HDC hdcBack = CreateCompatibleDC(hdc);
            HBITMAP hbmBack = CreateCompatibleBitmap(hdc, r.right, r.bottom);
            HBITMAP hOld = (HBITMAP)SelectObject(hdcBack, hbmBack);

            Gdiplus::Graphics g(hdcBack);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

            const float w = (float)r.right;
            const float h = (float)r.bottom;
            const float padX = 36.0f * s;
            const float innerW = w - padX * 2.0f;

            Gdiplus::SolidBrush bgBr(Gdiplus::Color(255, 255, 255, 255));
            g.FillRectangle(&bgBr, 0.0f, 0.0f, w, h);

            Gdiplus::FontFamily ff(L"Segoe UI");
            Gdiplus::FontFamily ffSemi(L"Segoe UI Semibold");
            const Gdiplus::FontFamily& ffMed = ffSemi.IsAvailable() ? ffSemi : ff;
            const int medStyle = ffSemi.IsAvailable() ? Gdiplus::FontStyleRegular : Gdiplus::FontStyleBold;

            Gdiplus::Font fTitle(&ff, 24.0f * s, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
            Gdiplus::Font fSub(&ff, 14.0f * s, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            Gdiplus::Font fTab(&ffMed, 14.5f * s, medStyle, Gdiplus::UnitPixel);
            Gdiplus::Font fLabel(&ffMed, 14.0f * s, medStyle, Gdiplus::UnitPixel);
            Gdiplus::Font fBtn(&ffMed, 15.5f * s, medStyle, Gdiplus::UnitPixel);
            Gdiplus::Font fStatus(&ff, 13.0f * s, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

            DrawTextGdip(g, L"Gupt Remote Desktop", padX, 26.0f * s, innerW, 34.0f * s,
                         fTitle, Gdiplus::Color(255, 15, 23, 42), Gdiplus::StringAlignmentCenter);
            DrawTextGdip(g, L"Simple, secure screen sharing & control", padX, 62.0f * s, innerW, 22.0f * s,
                         fSub, Gdiplus::Color(255, 100, 116, 139), Gdiplus::StringAlignmentCenter);

            const float segY = 108.0f * s;
            const float segH = 48.0f * s;
            const float segPad = 4.0f * s;
            FillRoundRectGdip(g, padX, segY, innerW, segH, 11.0f * s,
                              Gdiplus::Color(255, 241, 245, 249), Gdiplus::Color(255, 226, 232, 240), 1.0f);

            const float tabW = (innerW - segPad * 2.0f) * 0.5f;
            const float tabH = segH - segPad * 2.0f;
            const float tabY = segY + segPad;
            g_LchTabViewRect  = ToRect(padX + segPad, tabY, tabW, tabH);
            g_LchTabShareRect = ToRect(padX + segPad + tabW, tabY, tabW, tabH);

            if (!g_LauncherShareMode) {
                FillRoundRectGdip(g, (float)g_LchTabViewRect.left, tabY + 1.0f, tabW, tabH, 8.0f * s,
                                  Gdiplus::Color(24, 15, 23, 42), Gdiplus::Color(0,0,0,0), 0.0f);
                FillRoundRectGdip(g, (float)g_LchTabViewRect.left, tabY, tabW, tabH, 8.0f * s,
                                  Gdiplus::Color(255, 255, 255, 255), Gdiplus::Color(255, 226, 232, 240), 1.0f);
            } else {
                FillRoundRectGdip(g, (float)g_LchTabShareRect.left, tabY + 1.0f, tabW, tabH, 8.0f * s,
                                  Gdiplus::Color(24, 15, 23, 42), Gdiplus::Color(0,0,0,0), 0.0f);
                FillRoundRectGdip(g, (float)g_LchTabShareRect.left, tabY, tabW, tabH, 8.0f * s,
                                  Gdiplus::Color(255, 255, 255, 255), Gdiplus::Color(255, 226, 232, 240), 1.0f);
            }

            DrawTextGdip(g, L"Connect (View)", (float)g_LchTabViewRect.left, tabY, tabW, tabH, fTab,
                         !g_LauncherShareMode ? Gdiplus::Color(255, 15, 23, 42)
                         : (g_LchHover == 1 ? Gdiplus::Color(255, 51, 65, 85) : Gdiplus::Color(255, 100, 116, 139)),
                         Gdiplus::StringAlignmentCenter);
            DrawTextGdip(g, L"Share Screen", (float)g_LchTabShareRect.left, tabY, tabW, tabH, fTab,
                         g_LauncherShareMode ? Gdiplus::Color(255, 15, 23, 42)
                         : (g_LchHover == 2 ? Gdiplus::Color(255, 51, 65, 85) : Gdiplus::Color(255, 100, 116, 139)),
                         Gdiplus::StringAlignmentCenter);

            if (!g_LauncherShareMode) {
                DrawTextGdip(g, L"Session ID", padX, 184.0f * s, innerW, 24.0f * s,
                             fLabel, Gdiplus::Color(255, 30, 41, 59), Gdiplus::StringAlignmentNear);

                const float boxY = 216.0f * s;
                const float boxH = 48.0f * s;
                g_LchInputRect = ToRect(padX, boxY, innerW, boxH);
                Gdiplus::Color inBrd = g_LauncherNeedIdHint ? Gdiplus::Color(255, 239, 68, 68)
                                     : g_LauncherEditFocused ? Gdiplus::Color(255, 79, 70, 229)
                                     : (g_LchHover == 3 ? Gdiplus::Color(255, 148, 163, 184) : Gdiplus::Color(255, 203, 213, 225));
                float inBrdW = (g_LauncherEditFocused || g_LauncherNeedIdHint) ? 1.6f : 1.1f;
                FillRoundRectGdip(g, padX, boxY, innerW, boxH, 10.0f * s,
                                  Gdiplus::Color(255, 255, 255, 255), inBrd, inBrdW);
                DrawKeyIconGdip(g, padX + 21.0f * s, boxY + boxH * 0.5f,
                                g_LauncherEditFocused ? Gdiplus::Color(255, 79, 70, 229) : Gdiplus::Color(255, 100, 116, 139), s);
            } else {
                const float cardY = 186.0f * s;
                const float cardH = 78.0f * s;
                g_LchInputRect = {0,0,0,0};
                FillRoundRectGdip(g, padX, cardY, innerW, cardH, 10.0f * s,
                                  Gdiplus::Color(255, 248, 250, 252), Gdiplus::Color(255, 226, 232, 240), 1.0f);
                DrawScreenShareIconGdip(g, padX + 28.0f * s, cardY + cardH * 0.5f, Gdiplus::Color(255, 79, 70, 229), s);
                DrawTextGdip(g, L"Share this computer's screen", padX + 52.0f * s, cardY + 15.0f * s, innerW - 68.0f * s, 24.0f * s,
                             fLabel, Gdiplus::Color(255, 15, 23, 42), Gdiplus::StringAlignmentNear);
                DrawTextGdip(g, L"Generates a unique Session ID for secure access", padX + 52.0f * s, cardY + 40.0f * s, innerW - 68.0f * s, 22.0f * s,
                             fStatus, Gdiplus::Color(255, 100, 116, 139), Gdiplus::StringAlignmentNear);
            }

            const float btnY = 294.0f * s;
            const float btnH = 50.0f * s;
            g_LchBtnRect = ToRect(padX, btnY, innerW, btnH);
            FillRoundRectGdip(g, padX + 2.0f * s, btnY + 4.0f * s, innerW - 4.0f * s, btnH, 11.0f * s,
                              Gdiplus::Color(36, 79, 70, 229), Gdiplus::Color(0,0,0,0), 0.0f);
            Gdiplus::Color btnBg = (g_LchHover == 4) ? Gdiplus::Color(255, 67, 56, 202) : Gdiplus::Color(255, 79, 70, 229);
            FillRoundRectGdip(g, padX, btnY, innerW, btnH, 11.0f * s, btnBg, Gdiplus::Color(0,0,0,0), 0.0f);
            DrawTextGdip(g, g_LauncherShareMode ? L"Start Sharing" : L"Connect Session",
                         padX, btnY, innerW, btnH, fBtn, Gdiplus::Color(255, 255, 255, 255), Gdiplus::StringAlignmentCenter);

            const float stY = 368.0f * s;
            const float stH = 22.0f * s;
            const wchar_t* stTxt = (!g_LauncherShareMode && g_LauncherNeedIdHint) ? L"Enter a Session ID to connect" : L"Ready";
            Gdiplus::Color stDotCol = (!g_LauncherShareMode && g_LauncherNeedIdHint)
                                    ? Gdiplus::Color(255, 245, 158, 11) : Gdiplus::Color(255, 16, 185, 129);
            Gdiplus::Color stTxtCol = (!g_LauncherShareMode && g_LauncherNeedIdHint)
                                    ? Gdiplus::Color(255, 180, 83, 9) : Gdiplus::Color(255, 100, 116, 139);
            Gdiplus::RectF measured;
            Gdiplus::StringFormat mFmt;
            g.MeasureString(stTxt, -1, &fStatus, Gdiplus::PointF(0, 0), &mFmt, &measured);
            float dotSz = 7.5f * s;
            float totalStW = dotSz + 8.0f * s + measured.Width;
            float stX = (w - totalStW) * 0.5f;
            Gdiplus::SolidBrush stBr(stDotCol);
            g.FillEllipse(&stBr, stX, stY + (stH - dotSz) * 0.5f, dotSz, dotSz);
            DrawTextGdip(g, stTxt, stX + dotSz + 7.0f * s, stY, measured.Width + 10.0f * s, stH,
                         fStatus, stTxtCol, Gdiplus::StringAlignmentNear);

            BitBlt(hdc, 0, 0, r.right, r.bottom, hdcBack, 0, 0, SRCCOPY);
            SelectObject(hdcBack, hOld); DeleteObject(hbmBack); DeleteDC(hdcBack);
        }
        EndPaint(hWnd, &ps);
        break;
    }
    case WM_MOUSEMOVE: {
        POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
        int h = HitTestLightLauncher(pt);
        if (h != g_LchHover) { g_LchHover = h; InvalidateRect(hWnd, NULL, FALSE); }
        break;
    }
    case WM_SETCURSOR: {
        if (LOWORD(lp) == HTCLIENT) {
            POINT pt{}; GetCursorPos(&pt); ScreenToClient(hWnd, &pt);
            int h = HitTestLightLauncher(pt);
            if (h == 1 || h == 2 || h == 4) { SetCursor(LoadCursor(NULL, IDC_HAND)); return TRUE; }
            if (h == 3) { SetCursor(LoadCursor(NULL, IDC_IBEAM)); return TRUE; }
        }
        return DefWindowProcA(hWnd, msg, wp, lp);
    }
    case WM_LBUTTONDOWN: {
        POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
        int h = HitTestLightLauncher(pt);
        if (h == 1 && g_LauncherShareMode) {
            g_LauncherShareMode = false;
            g_LauncherNeedIdHint = false;
            ShowWindow(g_hEditIp, SW_SHOW);
            SetFocus(g_hEditIp);
            InvalidateRect(hWnd, NULL, FALSE);
        } else if (h == 2 && !g_LauncherShareMode) {
            g_LauncherShareMode = true;
            g_LauncherNeedIdHint = false;
            ShowWindow(g_hEditIp, SW_HIDE);
            SetFocus(hWnd);
            InvalidateRect(hWnd, NULL, FALSE);
        } else if (h == 3 && !g_LauncherShareMode) {
            SetFocus(g_hEditIp);
        } else if (h == 4) {
            SubmitLightLauncher(hWnd);
        }
        break;
    }
    case WM_KEYDOWN: {
        if (wp == VK_RETURN) { SubmitLightLauncher(hWnd); return 0; }
        if (wp == VK_ESCAPE) { DestroyWindow(hWnd); return 0; }
        break;
    }
    case WM_COMMAND: {
        if (LOWORD(wp) == 103) {
            if (HIWORD(wp) == EN_SETFOCUS) { g_LauncherEditFocused = true; InvalidateRect(hWnd, NULL, FALSE); }
            else if (HIWORD(wp) == EN_KILLFOCUS) { g_LauncherEditFocused = false; InvalidateRect(hWnd, NULL, FALSE); }
            else if (HIWORD(wp) == EN_CHANGE && g_LauncherNeedIdHint) { g_LauncherNeedIdHint = false; InvalidateRect(hWnd, NULL, FALSE); }
        }
        if (LOWORD(wp) == 1) SubmitLightLauncher(hWnd);
        if (LOWORD(wp) == 2) DestroyWindow(hWnd);
        break;
    }
    case WM_DESTROY:
        if (g_FontTitle) { DeleteObject(g_FontTitle); g_FontTitle = NULL; }
        if (g_FontBody) { DeleteObject(g_FontBody); g_FontBody = NULL; }
        if (g_FontBtn) { DeleteObject(g_FontBtn); g_FontBtn = NULL; }
        if (g_LchEditBrush) { DeleteObject(g_LchEditBrush); g_LchEditBrush = NULL; }
        PostQuitMessage(0);
        break;
    default: return DefWindowProcA(hWnd, msg, wp, lp);
    }
    return 0;
}
} // namespace light_ui

float GetLauncherScale(HDC hdc) {
    float dpi = hdc ? ((float)GetDeviceCaps(hdc, LOGPIXELSX) / 96.0f) : 1.0f;
    if (dpi < 1.0f) dpi = 1.0f;
    if (dpi > 1.75f) dpi = 1.75f;
    return dpi;
}

HWND LauncherIpEditHandle() {
    if (light_ui::g_EnableLightLauncher) return light_ui::g_hEditIp;
    return ipEdit;
}

LauncherSelection GetLauncherSelection() {
    if (light_ui::g_EnableLightLauncher) return light_ui::g_LightSelection;
    return selection;
}

LRESULT CALLBACK LauncherWndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (light_ui::g_EnableLightLauncher) return light_ui::LightLauncherWndProc(window, message, wParam, lParam);
    switch (message) {
    case WM_CREATE: {
        const auto* create = reinterpret_cast<const CREATESTRUCTA*>(lParam);
        CreateLauncherControls(window, create->hInstance);
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        static HBRUSH cardBrush = CreateSolidBrush(CLR_CARD);
        SetTextColor(reinterpret_cast<HDC>(wParam), CLR_TEXT);
        SetBkColor(reinterpret_cast<HDC>(wParam), CLR_CARD);
        return reinterpret_cast<LRESULT>(cardBrush);
    }
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC target = BeginPaint(window, &paint);
        RECT bounds{};
        GetClientRect(window, &bounds);
        HDC back = CreateCompatibleDC(target);
        HBITMAP bitmap = CreateCompatibleBitmap(target, bounds.right, bounds.bottom);
        HBITMAP oldBitmap = static_cast<HBITMAP>(SelectObject(back, bitmap));

        RECT header{0, 0, bounds.right, 100};
        HBRUSH headerBrush = CreateSolidBrush(CLR_HEADER);
        FillRect(back, &header, headerBrush);
        DeleteObject(headerBrush);
        RECT body{0, 100, bounds.right, bounds.bottom};
        HBRUSH bodyBrush = CreateSolidBrush(CLR_BG);
        FillRect(back, &body, bodyBrush);
        DeleteObject(bodyBrush);

        SetBkMode(back, TRANSPARENT);
        SelectObject(back, titleFont);
        SetTextColor(back, RGB(255, 255, 255));
        RECT title{25, 25, bounds.right, 65};
        DrawTextA(back, "Gupt Remote Desktop", -1, &title, 0);
        SelectObject(back, bodyFont);
        SetTextColor(back, RGB(210, 210, 255));
        RECT subtitle{25, 55, bounds.right, 85};
        DrawTextA(back, "Secure, lightweight screen sharing", -1, &subtitle, 0);
        RECT card{30, 120, bounds.right - 30, 240};
        gupt::core::ui::DrawRoundedRect(back, card, 10, CLR_CARD, CLR_BORDER, 1);

        BitBlt(target, 0, 0, bounds.right, bounds.bottom, back, 0, 0, SRCCOPY);
        SelectObject(back, oldBitmap);
        DeleteObject(bitmap);
        DeleteDC(back);
        EndPaint(window, &paint);
        return 0;
    }
    case WM_COMMAND: {
        const int command = LOWORD(wParam);
        if (command == 101) ShowWindow(ipEdit, SW_HIDE);
        if (command == 102) ShowWindow(ipEdit, SW_SHOW);
        if (command == 1) {
            selection.asHost = SendMessage(hostRadio, BM_GETCHECK, 0, 0) == BST_CHECKED;
            if (!selection.asHost) {
                char host[64]{};
                GetWindowTextA(ipEdit, host, static_cast<int>(sizeof(host)));
                selection.hostIp = host;
            }
            selection.launched = true;
            DestroyWindow(window);
        } else if (command == 2) {
            selection = {};
            DestroyWindow(window);
        }
        return 0;
    }
    case WM_DRAWITEM: {
        const auto* item = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        const bool launch = item->CtlID == 1;
        POINT cursor{};
        GetCursorPos(&cursor);
        ScreenToClient(window, &cursor);
        const bool hovered = PtInRect(&item->rcItem, cursor) != FALSE;
        const bool pressed = (item->itemState & ODS_SELECTED) != 0;
        const COLORREF background = launch
            ? (pressed ? RGB(100, 70, 220) : (hovered ? RGB(130, 100, 255) : CLR_ACCENT))
            : (pressed ? RGB(30, 30, 45) : (hovered ? RGB(45, 45, 65) : CLR_CARD));
        gupt::core::ui::DrawRoundedRect(item->hDC, item->rcItem, 8, background, CLR_BORDER, 1);
        SetBkMode(item->hDC, TRANSPARENT);
        SetTextColor(item->hDC, CLR_TEXT);
        SelectObject(item->hDC, buttonFont);
        RECT textRect = item->rcItem;
        DrawTextA(item->hDC, launch ? "Launch Gupt" : "Cancel", -1,
                  &textRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return TRUE;
    }
    case WM_DESTROY:
        if (titleFont) DeleteObject(titleFont);
        if (bodyFont) DeleteObject(bodyFont);
        if (buttonFont) DeleteObject(buttonFont);
        titleFont = bodyFont = buttonFont = nullptr;
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcA(window, message, wParam, lParam);
    }
}
