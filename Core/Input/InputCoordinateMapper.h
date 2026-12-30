#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cmath>

namespace gupt::core::input {

// Converts coordinates normalized against the captured monitor into the
// 0..65535 absolute coordinate space expected by SendInput with
// MOUSEEVENTF_VIRTUALDESK. The monitor and virtual-desktop rectangles are in
// physical desktop pixels and may have negative origins.
inline bool MapNormalizedToVirtualDesktop(
    float normalizedX,
    float normalizedY,
    const RECT& capturedMonitor,
    const RECT& virtualDesktop,
    LONG& absoluteX,
    LONG& absoluteY
) noexcept {
    if (!std::isfinite(normalizedX) || !std::isfinite(normalizedY) ||
        normalizedX < 0.0f || normalizedX > 1.0f ||
        normalizedY < 0.0f || normalizedY > 1.0f) {
        return false;
    }

    const LONG capturedWidth = capturedMonitor.right - capturedMonitor.left;
    const LONG capturedHeight = capturedMonitor.bottom - capturedMonitor.top;
    const LONG virtualWidth = virtualDesktop.right - virtualDesktop.left;
    const LONG virtualHeight = virtualDesktop.bottom - virtualDesktop.top;

    if (capturedWidth <= 0 || capturedHeight <= 0 ||
        virtualWidth <= 1 || virtualHeight <= 1 ||
        capturedMonitor.left < virtualDesktop.left ||
        capturedMonitor.top < virtualDesktop.top ||
        capturedMonitor.right > virtualDesktop.right ||
        capturedMonitor.bottom > virtualDesktop.bottom) {
        return false;
    }

    // Map to the last physical pixel, not the exclusive RECT right/bottom edge.
    const double desktopX = capturedMonitor.left +
        static_cast<double>(normalizedX) * static_cast<double>(capturedWidth - 1);
    const double desktopY = capturedMonitor.top +
        static_cast<double>(normalizedY) * static_cast<double>(capturedHeight - 1);

    const double virtualX = desktopX - virtualDesktop.left;
    const double virtualY = desktopY - virtualDesktop.top;

    absoluteX = static_cast<LONG>(std::lround(
        virtualX * 65535.0 / static_cast<double>(virtualWidth - 1)));
    absoluteY = static_cast<LONG>(std::lround(
        virtualY * 65535.0 / static_cast<double>(virtualHeight - 1)));

    return absoluteX >= 0 && absoluteX <= 65535 &&
           absoluteY >= 0 && absoluteY <= 65535;
}

} // namespace gupt::core::input
