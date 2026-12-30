#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace gupt::core::ui {

void DrawRoundedRect(HDC hdc, RECT rect, int radius, COLORREF background, COLORREF border, int penWidth);

} // namespace gupt::core::ui
