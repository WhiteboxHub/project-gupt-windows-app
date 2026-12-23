#pragma once

#include <windows.h>
#include <string>

struct LauncherSelection {
    bool launched = false;
    bool asHost = true;
    std::string hostIp;
};

LRESULT CALLBACK LauncherWndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
HWND LauncherIpEditHandle();
LauncherSelection GetLauncherSelection();
