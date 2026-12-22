cmake_minimum_required(VERSION 3.20)
project(GuptRemoteDesktop LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "This project is strictly for Windows as it relies on Win32, DXGI, and Media Foundation APIs.")
endif()

# ── Static runtime: bundle C++ runtime inside the .exe (no DLL dependencies) ──
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Group core dependencies
set(WINDOWS_LIBS d3d11 dxgi ws2_32 user32 gdi32 msimg32 windowscodecs shlwapi comctl32 winhttp ole32 oleaut32 advapi32 bcrypt)

# Include directories
set(CORE_INCLUDES ${CMAKE_CURRENT_SOURCE_DIR})

# ════════════════════════════════════════════════════════
#   Gupt.exe  —  Unified single executable (Host + Client)
#   Portable: statically linked, no MSVC runtime DLLs needed
# ════════════════════════════════════════════════════════
add_executable(Gupt WIN32
    Launcher/main.cpp
    Shared/Protocol.h
    Core/Capture/ScreenCapturer.h
    Core/Capture/ScreenCapturer.cpp
    Core/Capture/ScreenshotService.h
    Core/Capture/ScreenshotService.cpp
    Core/IPC/NamedPipeBridge.h
    Core/IPC/NamedPipeBridge.cpp
    Core/Lifecycle/BackendProcessManager.h
    Core/Lifecycle/BackendProcessManager.cpp
    Core/Input/InputInjector.h
    Core/Input/InputInjector.cpp
    Core/Network/TcpNetwork.h
    Core/Network/TcpNetwork.cpp
    Core/Recording/ScreenRecorder.h
    Core/Recording/ScreenRecorder.cpp
    Core/Recording/AudioCapture.h
    Core/Recording/AudioCapture.cpp
    resources.rc
)
target_include_directories(Gupt PRIVATE ${CORE_INCLUDES})
target_link_libraries(Gupt PRIVATE ${WINDOWS_LIBS} mfplat mfreadwrite mfuuid shell32 ole32)
set_property(TARGET Gupt PROPERTY FOLDER "Applications")

# ════════════════════════════════════════════════════════
#   Stage 4 IPC Tests
# ════════════════════════════════════════════════════════
add_executable(GuptStage4Tests
    Tests/GuptStage4Tests.cpp
    Core/Capture/ScreenshotService.h
    Core/Capture/ScreenshotService.cpp
    Core/IPC/NamedPipeBridge.h
    Core/IPC/NamedPipeBridge.cpp
)
target_include_directories(GuptStage4Tests PRIVATE ${CORE_INCLUDES})
target_link_libraries(GuptStage4Tests PRIVATE advapi32 bcrypt ole32 oleaut32 windowscodecs)
set_property(TARGET GuptStage4Tests PROPERTY FOLDER "Tests")

add_executable(GuptBridgeHarness
    Tests/GuptBridgeHarness.cpp
    Core/Capture/ScreenshotService.h
    Core/Capture/ScreenshotService.cpp
    Core/IPC/NamedPipeBridge.h
    Core/IPC/NamedPipeBridge.cpp
)
target_include_directories(GuptBridgeHarness PRIVATE ${CORE_INCLUDES})
target_link_libraries(GuptBridgeHarness PRIVATE advapi32 bcrypt ole32 oleaut32 windowscodecs)
set_property(TARGET GuptBridgeHarness PROPERTY FOLDER "Tests")

add_executable(GuptPhase3Tests
    Tests/GuptPhase3Tests.cpp
    Core/Lifecycle/BackendProcessManager.h
    Core/Lifecycle/BackendProcessManager.cpp
)
target_include_directories(GuptPhase3Tests PRIVATE ${CORE_INCLUDES})
target_link_libraries(GuptPhase3Tests PRIVATE winhttp bcrypt user32)
set_property(TARGET GuptPhase3Tests PROPERTY FOLDER "Tests")

# ════════════════════════════════════════════════════════
#   Legacy split executables (kept for development only)
# ════════════════════════════════════════════════════════

# ==== Add Host Agent ====
add_executable(HostAgent
    HostAgent/main.cpp
    Shared/Protocol.h
    Core/Capture/ScreenCapturer.h
    Core/Capture/ScreenCapturer.cpp
    Core/Input/InputInjector.h
    Core/Input/InputInjector.cpp
    Core/Network/TcpNetwork.h
    Core/Network/TcpNetwork.cpp
    resources.rc
)
target_include_directories(HostAgent PRIVATE ${CORE_INCLUDES})
target_link_libraries(HostAgent PRIVATE ${WINDOWS_LIBS})
set_property(TARGET HostAgent PROPERTY FOLDER "Applications")

# ==== Add Client Viewer ====
add_executable(ClientViewer WIN32
    ClientViewer/main.cpp
    Shared/Protocol.h
    Core/Network/TcpNetwork.h
    Core/Network/TcpNetwork.cpp
    resources.rc
)
target_include_directories(ClientViewer PRIVATE ${CORE_INCLUDES})
target_link_libraries(ClientViewer PRIVATE ${WINDOWS_LIBS})
set_property(TARGET ClientViewer PROPERTY FOLDER "Applications")

# Primary startup project is now the unified launcher
set_property(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY VS_STARTUP_PROJECT Gupt)
