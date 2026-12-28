#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cassert>
#include <cmath>
#include <iostream>
#include <limits>

#include "Core/Input/InputCoordinateMapper.h"

using gupt::core::input::MapNormalizedToVirtualDesktop;

static void TestSingleMonitorMapping() {
    const RECT monitor{0, 0, 1920, 1080};
    const RECT virtualDesktop{0, 0, 1920, 1080};
    LONG x = -1;
    LONG y = -1;

    assert(MapNormalizedToVirtualDesktop(0.0f, 0.0f, monitor, virtualDesktop, x, y));
    assert(x == 0 && y == 0);

    assert(MapNormalizedToVirtualDesktop(1.0f, 1.0f, monitor, virtualDesktop, x, y));
    assert(x == 65535 && y == 65535);

    assert(MapNormalizedToVirtualDesktop(0.5f, 0.5f, monitor, virtualDesktop, x, y));
    assert(x > 32700 && x < 32800);
    assert(y > 32700 && y < 32800);
}

static void TestMonitorLeftOfPrimary() {
    // The captured monitor is entirely left of the primary monitor.
    const RECT capturedMonitor{-1920, 0, 0, 1080};
    const RECT virtualDesktop{-1920, 0, 1920, 1080};
    LONG x = -1;
    LONG y = -1;

    assert(MapNormalizedToVirtualDesktop(0.0f, 0.5f, capturedMonitor, virtualDesktop, x, y));
    assert(x == 0);
    assert(MapNormalizedToVirtualDesktop(1.0f, 0.5f, capturedMonitor, virtualDesktop, x, y));
    assert(x > 0 && x < 32768);
}

static void TestMonitorRightOfPrimary() {
    // The captured monitor is the primary monitor's right-hand neighbor.
    const RECT capturedMonitor{1920, 0, 3840, 1080};
    const RECT virtualDesktop{0, 0, 3840, 1080};
    LONG x = -1;
    LONG y = -1;

    assert(MapNormalizedToVirtualDesktop(0.0f, 0.5f, capturedMonitor, virtualDesktop, x, y));
    assert(x > 32767 && x < 33000);
    assert(MapNormalizedToVirtualDesktop(1.0f, 0.5f, capturedMonitor, virtualDesktop, x, y));
    assert(x == 65535);
}

static void TestInvalidCoordinatesAndBoundsAreRejected() {
    const RECT monitor{0, 0, 1920, 1080};
    const RECT virtualDesktop{0, 0, 1920, 1080};
    LONG x = 0;
    LONG y = 0;

    assert(!MapNormalizedToVirtualDesktop(-0.01f, 0.5f, monitor, virtualDesktop, x, y));
    assert(!MapNormalizedToVirtualDesktop(0.5f, 1.01f, monitor, virtualDesktop, x, y));
    assert(!MapNormalizedToVirtualDesktop(std::numeric_limits<float>::quiet_NaN(), 0.5f, monitor, virtualDesktop, x, y));

    const RECT outsideVirtual{1920, 0, 3840, 1080};
    assert(!MapNormalizedToVirtualDesktop(0.5f, 0.5f, outsideVirtual, virtualDesktop, x, y));

    const RECT emptyMonitor{0, 0, 0, 1080};
    assert(!MapNormalizedToVirtualDesktop(0.5f, 0.5f, emptyMonitor, virtualDesktop, x, y));
}

int main() {
    TestSingleMonitorMapping();
    TestMonitorLeftOfPrimary();
    TestMonitorRightOfPrimary();
    TestInvalidCoordinatesAndBoundsAreRejected();
    std::cout << "All 4 input coordinate mapping tests passed.\n";
    return 0;
}
