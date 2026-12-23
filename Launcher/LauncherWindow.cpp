#include "LauncherWindow.h"
#include "Core/UI/Win32Drawing.h"

#include <commctrl.h>

#pragma comment(lib, "comctl32.lib")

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

HWND LauncherIpEditHandle() {
    return ipEdit;
}

LauncherSelection GetLauncherSelection() {
    return selection;
}

LRESULT CALLBACK LauncherWndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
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
