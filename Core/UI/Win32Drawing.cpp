#include "Win32Drawing.h"

namespace gupt::core::ui {

void DrawRoundedRect(HDC hdc, RECT rect, int radius, COLORREF background, COLORREF border, int penWidth) {
    HBRUSH brush = CreateSolidBrush(background);
    HBRUSH oldBrush = static_cast<HBRUSH>(SelectObject(hdc, brush));
    HPEN pen = CreatePen(PS_SOLID, penWidth, border);
    HPEN oldPen = static_cast<HPEN>(SelectObject(hdc, pen));

    RoundRect(hdc, rect.left, rect.top, rect.right, rect.bottom, radius, radius);

    SelectObject(hdc, oldBrush);
    DeleteObject(brush);
    SelectObject(hdc, oldPen);
    DeleteObject(pen);
}

} // namespace gupt::core::ui
