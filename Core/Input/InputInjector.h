#pragma once

#include <windows.h>
#include <mutex>

#include "../../Shared/Protocol.h"

namespace gupt {
namespace core {
namespace input {

class InputInjector {
public:
    InputInjector();
    ~InputInjector();

    bool Initialize(const RECT& capturedMonitorBounds);
    bool UpdateCaptureBounds(const RECT& capturedMonitorBounds);
    bool IngestKeyboardEvent(const gupt::shared::KeyboardEvent& ev);
    bool IngestMouseEvent(const gupt::shared::MouseEvent& ev);

private:
    mutable std::mutex m_BoundsMutex;
    RECT m_CapturedMonitorBounds = { 0, 0, 0, 0 };
    bool m_Initialized = false;
};

} // namespace input
} // namespace core
} // namespace gupt
