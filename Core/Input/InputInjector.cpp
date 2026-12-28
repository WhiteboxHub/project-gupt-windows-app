#include "InputInjector.h"
#include "InputCoordinateMapper.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace gupt {
namespace core {
namespace input {

namespace {

bool IsValidRect(const RECT& rect) {
    return rect.right > rect.left && rect.bottom > rect.top;
}

RECT GetVirtualDesktopBounds() {
    const int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    return RECT{left, top, left + width, top + height};
}

void LogInputFailure(const char* kind, const char* reason, UINT inserted, DWORD error,
                     const RECT* capturedBounds, const RECT* virtualBounds) {
    static std::mutex logMutex;
    static ULONGLONG lastLogTick = 0;
    const ULONGLONG now = GetTickCount64();

    // A denied mouse move can occur hundreds of times per second. Keep the
    // diagnostic useful without continuously writing to disk.
    std::lock_guard<std::mutex> lock(logMutex);
    if (now - lastLogTick < 1000) return;
    lastLogTick = now;

    char message[768] = {};
    const RECT empty{0, 0, 0, 0};
    const RECT& capture = capturedBounds ? *capturedBounds : empty;
    const RECT& desktop = virtualBounds ? *virtualBounds : empty;
    std::snprintf(
        message, sizeof(message),
        "[GUPT input] %s failed: %s; SendInput inserted=%u, GetLastError=%lu; "
        "capture=[%ld,%ld,%ld,%ld], virtual=[%ld,%ld,%ld,%ld]. "
        "A higher-integrity target or secure desktop can block SendInput.\n",
        kind, reason, inserted, static_cast<unsigned long>(error),
        capture.left, capture.top, capture.right, capture.bottom,
        desktop.left, desktop.top, desktop.right, desktop.bottom
    );
    OutputDebugStringA(message);

    char tempPath[MAX_PATH] = {};
    const DWORD tempLength = GetTempPathA(MAX_PATH, tempPath);
    if (tempLength == 0 || tempLength >= MAX_PATH) return;

    char logPath[MAX_PATH] = {};
    const int pathLength = std::snprintf(logPath, sizeof(logPath), "%sgupt-input-injection.log", tempPath);
    if (pathLength <= 0 || static_cast<size_t>(pathLength) >= sizeof(logPath)) return;

    HANDLE file = CreateFileA(
        logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr
    );
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(file, message, static_cast<DWORD>(std::strlen(message)), &written, nullptr);
    CloseHandle(file);
}

} // namespace

InputInjector::InputInjector() {}
InputInjector::~InputInjector() {}

bool InputInjector::Initialize(const RECT& capturedMonitorBounds) {
    if (!IsValidRect(capturedMonitorBounds)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_BoundsMutex);
    m_CapturedMonitorBounds = capturedMonitorBounds;
    m_Initialized = true;
    return true;
}

bool InputInjector::UpdateCaptureBounds(const RECT& capturedMonitorBounds) {
    if (!IsValidRect(capturedMonitorBounds)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_BoundsMutex);
    m_CapturedMonitorBounds = capturedMonitorBounds;
    m_Initialized = true;
    return true;
}

bool InputInjector::IngestKeyboardEvent(const gupt::shared::KeyboardEvent& ev) {
    if (ev.virtualKey == 0 || ev.virtualKey > 0xFF) {
        return false;
    }

    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = static_cast<WORD>(ev.virtualKey);
    if (!ev.isDown) {
        input.ki.dwFlags = KEYEVENTF_KEYUP;
    }

    const UINT inserted = SendInput(1, &input, sizeof(INPUT));
    if (inserted != 1) {
        const DWORD error = GetLastError();
        LogInputFailure("keyboard", "SendInput did not insert the event", inserted, error, nullptr, nullptr);
        return false;
    }
    return true;
}

bool InputInjector::IngestMouseEvent(const gupt::shared::MouseEvent& ev) {
    if (!std::isfinite(ev.normalizedX) || !std::isfinite(ev.normalizedY) ||
        ev.normalizedX < 0.0f || ev.normalizedX > 1.0f ||
        ev.normalizedY < 0.0f || ev.normalizedY > 1.0f ||
        (ev.buttonId > 2 && ev.buttonId != 255)) {
        return false;
    }

    RECT capturedBounds{};
    {
        std::lock_guard<std::mutex> lock(m_BoundsMutex);
        if (!m_Initialized) {
            LogInputFailure("mouse", "captured monitor bounds are not initialized", 0,
                            ERROR_NOT_READY, nullptr, nullptr);
            return false;
        }
        capturedBounds = m_CapturedMonitorBounds;
    }

    const RECT virtualBounds = GetVirtualDesktopBounds();
    LONG absoluteX = 0;
    LONG absoluteY = 0;
    if (!MapNormalizedToVirtualDesktop(
            ev.normalizedX, ev.normalizedY, capturedBounds, virtualBounds, absoluteX, absoluteY)) {
        LogInputFailure("mouse", "could not map captured-monitor coordinates to the virtual desktop",
                        0, ERROR_INVALID_PARAMETER, &capturedBounds, &virtualBounds);
        return false;
    }

    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dx = absoluteX;
    input.mi.dy = absoluteY;
    input.mi.dwFlags = MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_MOVE | MOUSEEVENTF_VIRTUALDESK;

    if (ev.wheelDelta != 0) {
        input.mi.dwFlags |= MOUSEEVENTF_WHEEL;
        input.mi.mouseData = static_cast<DWORD>(ev.wheelDelta);
    }

    if (ev.buttonId != 255) {
        if (ev.isDown) {
            if (ev.buttonId == 0) input.mi.dwFlags |= MOUSEEVENTF_LEFTDOWN;
            else if (ev.buttonId == 1) input.mi.dwFlags |= MOUSEEVENTF_RIGHTDOWN;
            else if (ev.buttonId == 2) input.mi.dwFlags |= MOUSEEVENTF_MIDDLEDOWN;
        } else {
            if (ev.buttonId == 0) input.mi.dwFlags |= MOUSEEVENTF_LEFTUP;
            else if (ev.buttonId == 1) input.mi.dwFlags |= MOUSEEVENTF_RIGHTUP;
            else if (ev.buttonId == 2) input.mi.dwFlags |= MOUSEEVENTF_MIDDLEUP;
        }
    }

    const UINT inserted = SendInput(1, &input, sizeof(INPUT));
    if (inserted != 1) {
        const DWORD error = GetLastError();
        LogInputFailure("mouse", "SendInput did not insert the event", inserted, error,
                        &capturedBounds, &virtualBounds);
        return false;
    }
    return true;
}

} // namespace input
} // namespace core
} // namespace gupt
