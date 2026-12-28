# GUPT Remote Desktop — Windows

The Windows repository contains GUPT's native Windows remote-desktop application. It is the current native Windows host/viewer implementation and owns Windows-specific capture, input injection, local process lifecycle, IPC, and Windows networking adapters.

The application is built primarily with C++17 and the Windows SDK. The main deliverable is the unified `Gupt.exe`, which provides Host and Client modes. Shared wire contracts and portable codecs are consumed from the sibling `project-gupt-common` repository.

> **Implementation status:** The existing Windows LAN/TCP application and unified launcher are the primary desktop baseline. The current `mahi_dev_gupt` working branch also contains additional native networking work (STUN, UDP P2P, ECDH/AES-GCM) and a WinHTTP authenticated relay-v2 adapter/test. Some of these newer adapters are compiled as a separate networking library or exercised by tests; do not assume every path is enabled in the normal launcher until the integration and end-to-end tests prove it.

## 1. Position in the GUPT architecture

| Repository | Responsibility |
|---|---|
| **`project-gupt-windows-app`** | Native Windows desktop, host/viewer, screen capture, remote input, Windows process lifecycle, local screenshot IPC and Windows networking |
| `project-gupt-mac` | Tauri desktop shell and macOS-side platform integration |
| `project-gupt-ai` | AI interview workflow, LLM/STT providers, agent routing and session memory |
| `project-gupt-common` | Shared message protocol, codecs, schemas, contracts and signaling/relay service |

This repository should not become the source of truth for shared wire formats. `Shared/Protocol.h` is now a compatibility include that forwards to Common's `gupt/protocol/RemoteDesktop.h`.

## 2. High-level architecture

```mermaid
flowchart TB
    USER[Windows user]
    subgraph DESKTOP[Gupt.exe — unified Win32 launcher]
      UI[Host / Client UI and session controller]
      CAP[Screen capture]
      INPUT[Input injector]
      NET[TCP / relay / P2P adapters]
      IPC[Named-pipe screenshot bridge]
      LIFE[AI backend process manager]
    end
    COMMON[project-gupt-common C++ contracts and codecs]
    RELAY[Common Node.js signaling / relay-v2]
    AI[project-gupt-ai FastAPI service]
    MAC[macOS Tauri client]
    USER --> UI
    UI --> CAP
    UI --> INPUT
    UI --> NET
    UI <--> IPC
    UI --> LIFE
    NET <--> COMMON
    NET <-->|LAN / relay binary messages| RELAY
    MAC <-->|remote desktop session| RELAY
    LIFE -->|loopback HTTP health / shutdown| AI
    MAC -. shared wire compatibility .-> COMMON
```

### Host-to-viewer data flow

1. The host starts a session and initializes the capture/network components.
2. The host captures the desktop using Windows-native capture code and encodes frame data for transport.
3. Frames are serialized using the shared Common message framing and sent over the selected transport.
4. The viewer parses messages, decodes frame metadata/image data and renders the remote desktop.
5. Viewer mouse and keyboard events are normalized and sent to the host.
6. The host validates the connection state and explicit approval before forwarding events to the Windows input injector.
7. Clipboard messages are synchronized when enabled.
8. Disconnect handling stops the active session and resets connection/approval state.

The LAN TCP implementation uses Winsock and the shared incremental `MessageStream` parser. Relay and P2P paths are separate adapters and must preserve the same application message semantics.

## 3. Main application components

### Unified launcher — `Launcher/main.cpp`

The launcher is the main Win32 application entry point. It coordinates the Host/Client mode selection, session UI, connection lifecycle, rendering and integration of the lower-level services. Keep UI concerns and session orchestration here; reusable capture, networking, IPC and lifecycle behavior belongs in the Core modules.

The repository also retains `HostAgent/` and `ClientViewer/` split executables as development/legacy targets. The CMake startup target is the unified `Gupt` application.

### Screen capture — `Core/Capture/`

The capture subsystem obtains desktop frames and provides them to the host networking path. The screenshot service additionally exposes the latest remote host frame to authorized local companion tools through the screenshot bridge. Frame metadata contracts are shared through Common.

### Input injection — `Core/Input/`

The Windows input subsystem maps remote mouse and keyboard messages to Windows input events. It must only be invoked after the host has approved the peer. Input validation, coordinate normalization and lifecycle cleanup are security boundaries.

### Network layer — `Core/Network/`

- `TcpNetwork.h/.cpp`: Winsock TCP server/client, send serialization, receive loops and incremental Common message parsing.
- `StunClient.h/.cpp`: STUN discovery of a public mapped UDP endpoint with primary/backup STUN hosts.
- `UdpP2PTransport.h/.cpp`: UDP transport, NAT hole-punching attempt, keepalive, fragmentation and message reassembly.
- `CryptoSession.h/.cpp`: Windows CNG-based ephemeral ECDH P-256 key exchange and AES-256-GCM authenticated encryption session.
- `WinHttpRelay.h`: WinHTTP WebSocket relay-v2 adapter. It opens the relay socket, sends the role/session authentication envelope, waits for `relay_auth_ok`, and sends/receives binary packets.

The CMake configuration builds `GuptNativeNetworking` from the STUN, UDP and crypto source files and links it to Common and Windows networking/crypto libraries. The WinHTTP relay adapter is header-based and is used by the relay test harness. Verify runtime wiring and peer interoperability before describing a transport as production-enabled.

### Local IPC and screenshot bridge — `Core/IPC/` and `Core/Capture/ScreenshotService.*`

The Named Pipe bridge exposes a local, authenticated interface for a companion process to query status and request a screenshot of the latest remote host frame. It:
- Uses a Windows named pipe with a restrictive security descriptor.
- Generates a random token and writes it to a local token file for the authorized companion.
- Validates requests and supports bounded overlapped I/O.
- Returns status/error/screenshot responses using Common's screenshot bridge contract.
- Encodes copied BGRA pixels to PNG or JPEG using Windows Imaging Component (WIC).

The screenshot service copies the latest frame under the relevant lock and performs encoding after releasing the frame lock to avoid holding up the viewer render path. The companion must be a trusted local process; protect the token file and avoid exposing screenshots through unauthenticated IPC.

### Backend process lifecycle — `Core/Lifecycle/BackendProcessManager.*`

The backend manager supervises an optional local AI companion service:
- Checks the configured loopback health endpoint.
- Connects to an already-running external backend when available.
- Otherwise discovers a configured executable or Python virtual-environment command and launches a managed child process.
- Passes a per-process shutdown token through the child environment.
- Monitors readiness and health, records lifecycle status and restarts a managed backend within configured limits.
- Attempts authenticated graceful shutdown, then uses Windows Job Objects/process termination as a fallback.
- Can assign companion child processes to a kill-on-close job.

The manager does not replace the AI service; it supervises a local process implementing the expected HTTP health/shutdown contract. Configure the actual backend launch command/path for the packaged application and test it with the AI repository version being shipped.

### Shared contracts — `Shared/Protocol.h`

This header intentionally includes `<gupt/protocol/RemoteDesktop.h>` from Common. Do not add a second independent definition of message IDs or wire structures here. The Windows project links `gupt::common` and uses its C++17 headers and screenshot bridge implementation.

## 4. Repository layout

```text
project-gupt-windows-app/
├── Launcher/               # Unified Win32 Host/Client application
├── Core/
│   ├── Capture/            # Desktop capture and remote screenshot service
│   ├── IPC/                 # Authenticated local named-pipe bridge
│   ├── Input/               # Windows mouse/keyboard injection
│   ├── Lifecycle/           # AI companion process supervision
│   └── Network/             # TCP, STUN, UDP P2P, crypto and relay adapter
├── Shared/                  # Compatibility include for Common protocol
├── HostAgent/               # Legacy/development host target
├── ClientViewer/            # Legacy/development viewer target
├── SignalingServer/         # Pointer to canonical Common signaling service
├── Tests/                   # Windows IPC, lifecycle, bridge and relay harnesses
├── CMakeLists.txt
└── README.md
```

## 5. Build requirements

- Windows 10 or Windows 11.
- Visual Studio 2022 with the MSVC C++ workload and Windows SDK.
- CMake 3.20 or newer.
- A sibling checkout of `project-gupt-common` (default path: `../project-gupt-common`).

The project uses Win32, Winsock, DXGI/GDI/WIC and WinHTTP APIs. It is intentionally configured to fail on non-Windows hosts.

### Configure and build

From the Windows repository root in PowerShell:

```powershell
cmake -S . -B build -DGUPT_COMMON_DIR="..\project-gupt-common"
cmake --build build --target Gupt --config Release
```

Expected primary executable:

```text
build/Release/Gupt.exe
```

To build the additional test/harness targets:

```powershell
cmake --build build --config Release
```

The CMake project also defines `HostAgent` and `ClientViewer` legacy/development executables, `GuptStage4Tests`, `GuptBridgeHarness`, `GuptPhase3Tests` and `GuptRelayTests`. Run each harness according to its arguments and test setup; the relay integration harness requires a running Common signaling service and a test host secret supplied through `GUPT_TEST_HOST_SECRET`.

## 6. Running the application

1. Build and launch `Gupt.exe`.
2. Select Host to share this Windows desktop, or Client to connect to a host session.
3. The host should review and explicitly approve each incoming connection.
4. Use the viewer controls for fullscreen, disconnect and clipboard synchronization.
5. Close the session to stop transport and clear the active approval state.

For remote internet connectivity, configure the signaling/relay service and ensure the desktop adapter uses the same registration, authentication and binary protocol version. For LAN testing, verify the direct TCP path separately from relay and UDP P2P experiments.

## 7. Security model

- Require explicit host approval before accepting remote input or sharing protected desktop data.
- Reset approval on disconnect and on peer replacement; a new peer must never inherit a previous peer's consent.
- Protect the named-pipe token and restrict pipe access to the intended local user/process context.
- Treat host secrets, service tokens and encryption key material as secrets; never commit them or print them in logs.
- Use TLS for internet-facing relay connections.
- Validate message lengths, payload types, input coordinates and session state before processing.
- The ECDH/AES-GCM code is a transport/session primitive; it does not by itself prove that all runtime traffic is encrypted or that key exchange is authenticated. Verify key confirmation, identity binding, nonce uniqueness and downgrade resistance before production claims.
- The relay service is owned by Common; do not reintroduce a second independent signaling server in this repository.

## 8. Tests and quality gates

The repository contains C++ test targets for the screenshot/IPC bridge, lifecycle behavior and relay adapter, plus integration scripts. Before merging networking or lifecycle changes, validate:
1. Clean CMake configure and Release build with the matching Common checkout.
2. TCP framing across partial and coalesced socket reads.
3. Host approval and consent reset on disconnect/reconnect.
4. Named-pipe authorization, invalid token rejection, timeout and disconnect behavior.
5. Screenshot encoding and concurrent frame access.
6. AI backend discovery, health check, restart and graceful shutdown.
7. STUN discovery, UDP fragmentation/reassembly and loss/reorder behavior.
8. ECDH key agreement, AES-GCM tamper rejection and nonce/counter uniqueness.
9. Relay authentication, invalid host secret rejection, binary forwarding and peer-disconnect handling.
10. Windows-to-Mac interoperability against the Common fixtures.

Do not infer that all tests have passed merely because a target builds. Record exact commands, OS/SDK versions and test outcomes for release validation.

## 9. Integration with the other repositories

- **Common:** Required sibling dependency for C++ protocol, message stream and screenshot bridge contracts. Keep the Windows and Common branches compatible.
- **Mac:** Uses the JavaScript codec and Tauri application. Verify the same message IDs, framing, input mapping, host consent and relay-v2 authentication on both ends.
- **AI:** The backend manager can supervise a local AI process through loopback health/shutdown behavior. AI HTTP/audio schemas are owned by Common and implemented by the AI service. Do not put LLM provider or LangGraph code in this Windows repository.

## 10. Current branch notes and roadmap

The `mahi_dev_gupt` branch contains ongoing changes to the launcher, TCP integration, backend process manager, named-pipe bridge, shared protocol compatibility header and native networking additions. The previous in-repository signaling implementation has been removed in favor of the canonical service in `project-gupt-common/services/signaling/`. The deleted `build_msvc/resources.res` is a generated build artifact and should not be treated as source.

Recommended next steps:
1. Complete and run the Windows relay-v2 registration/authentication integration against Common.
2. Wire STUN/UDP P2P and crypto into an explicit negotiated transport state machine, with a tested TCP/relay fallback.
3. Verify encryption key exchange and consent/security boundaries end-to-end.
4. Run all Windows CMake test targets and cross-platform fixtures.
5. Validate the local AI backend process contract against the current `project-gupt-ai` API.
6. Produce and test a clean Release `Gupt.exe` package on supported Windows versions.


## 11. Development update — 23 December 2026

This section records the changes committed to the `mahi_dev_gupt` branch during the current integration work. It supplements the architecture and implementation notes above; it does not imply that every transport path has passed end-to-end validation.

### Signaling endpoint configuration

Commit: `389260a` — `fix: align desktop clients with deployable signaling config`

- The unified Windows launcher now reads the optional `GUPT_SIGNALING_HOST` environment variable during startup. When it is present and fits in the configured buffer, it overrides the compiled-in signaling host.
- It also reads `GUPT_SIGNALING_PORT`. The value is parsed as a decimal integer and accepted only when the entire value is numeric and the port is in the valid TCP/UDP port range (1–65535). Invalid or out-of-range values are ignored, preserving the existing default.
- Added the standard C library include required for `strtol` parsing.
- This lets development, CI and packaged environments select the Common signaling endpoint without rebuilding the Windows executable. Do not place credentials or host secrets in these environment variables; they configure the endpoint only.

### Relationship to the other repositories

- Windows continues to consume the C++ protocol contracts from the sibling `project-gupt-common` checkout.
- The Common deployment workflow was updated to support the `mahi_dev_gupt` branch, and the Mac frontend now accepts the same configurable signaling URL. These changes align configuration, but do not by themselves prove Windows/Mac interoperability.
- The Windows launcher currently expects the newer registration response containing both a session ID and host secret for relay-v2. The live signaling service must implement the matching contract. The currently deployed older service response is not sufficient for the new authenticated relay path; LAN mode remains a separate fallback.

### Validation and remaining work

- The change is limited to launcher startup configuration and does not replace the existing LAN/TCP implementation.
- Validate the environment-variable behavior with unset, valid, malformed, and out-of-range values on Windows.
- Run the Windows CMake build and relay harness against the exact Common branch intended for deployment.
- Test the existing installed Windows client separately from a newly built branch executable. The Common service's legacy `/relay` compatibility must be addressed before switching production traffic to a server that only accepts `/relay-v2`.
- Do not infer that STUN, UDP P2P, or ECDH/AES-GCM adapters are active in the normal launcher solely because their library or tests compile; runtime negotiation and security validation remain required.

## 12. Architecture review and expanded test coverage

The Windows repository has useful module boundaries under `Core/Capture`, `Core/Input`, `Core/IPC`, `Core/Lifecycle` and `Core/Network`. The main remaining separation-of-concerns issue is the large `Launcher/main.cpp`, which still coordinates UI, session state, signaling and backend lifecycle. Extract these responsibilities incrementally behind small interfaces; avoid a large rewrite while relay compatibility is being stabilized.

The current CI now registers and runs the Stage 4 named-pipe/screenshot suite through CTest. It also runs the native WinHTTP relay-v2 integration harness against a disposable local Common signaling server. Assertion-based test targets explicitly retain assertions in Release builds. The Phase 3 lifecycle suite still builds but is not run by default because it depends on the legacy `desktop.main` backend; the bridge harness remains a manual cross-process test tool.

See [Architecture quality review and test strategy](https://github.com/WhiteboxHub/project-gupt-common/blob/mahi_dev_gupt/docs/architecture-quality-review.md) for the cross-repository assessment, test matrix and remaining release gaps.


## 9. Internal module boundaries

The unified launcher is a composition root rather than the owner of every platform concern. The current branch separates these responsibilities:

| Module | Responsibility |
|---|---|
| `Launcher/LauncherWindow.cpp` | Startup mode selection and launcher-only Win32 controls |
| `Core/UI/Win32Drawing.cpp` | Shared rounded-rectangle drawing helper |
| `Core/Network/SignalingHttpClient.cpp` | HTTP registration requests to the Common signaling service |
| `Core/Network/WinHttpRelay.h` | Authenticated WebSocket relay transport |
| `Core/Capture/RemoteFrameDecoder.cpp` | WIC decoding and safe composition of received frame tiles |
| `Core/Capture/ScreenCapturer.cpp` | Host screen capture |
| `Core/Input/InputInjector.cpp` | Validated remote mouse and keyboard injection |
| `Core/IPC/NamedPipeBridge.cpp` | Local AI screenshot/status IPC |
| `Core/Lifecycle/BackendProcessManager.cpp` | AI backend process lifecycle |

`Launcher/main.cpp` still contains host/client session composition and the viewer's Win32 message handling. The next safe extraction is to move host and client session lifecycles behind dedicated controllers while keeping the UI message handlers thin. This is intentionally incremental because the controller currently coordinates consent, capture, clipboard, frame queues, relay and backend lifecycle.

The frame decoder has a dedicated CTest target for short, oversized and malformed frame packets. Windows CI builds and runs this target alongside the existing IPC and relay suites.

## Session recording (client)

Open the sidebar and click **Record** inside **Capture & Assistant**. While connected and the remote screen is live, the client records it automatically (H.264 MP4, 15 fps) and stops on disconnect, clicking **Stop**, or closing the app.

Files are saved to `Downloads/Gupt/YYYY-MM-DD HH-MM-SS.mp4` (with a Videos or temporary-folder fallback).

Audio is captured on the client PC and stored as an AAC track in the same file. The **Audio** button cycles through *Mic + System*, *Mic only*, *System only* and *Off* (locked while recording). *System* means audio playing on the client PC. Use headphones to avoid recording the call twice.

If a source is unavailable, such as a microphone blocked in Windows privacy settings, a note appears and recording continues where possible. While recording, the host displays a small red indicator.
