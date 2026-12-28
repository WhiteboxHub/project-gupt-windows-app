# Dynamic Host recording — manual validation

Use identical consent-aware Windows builds on both PCs from this branch (no separate Common checkout needed). Use a test session and participants who agree to recording. For Host audio, connect with the internet session ID via the authenticated TLS relay, not a plain LAN IP. The deployed signaling service must support the relay-v2 authentication contract; confirm that on a test session before runtime validation.

1. Open Host and Client. On the single Host connection dialog select NO (remote access only). Enable Recording on Client; verify denial, no new MP4 and no audio packets. CANCEL rejects connection.
2. Reconnect and select YES (remote access plus explicitly disclosed session recording). Click Recording ON; automatic audio selection requires no manual mode. Verify no second popup, sidebar remains open, responsive mouse/keyboard and a visible Host red recording dot. Hover the dot to verify the tooltip explains recording and how to stop it. Toggle OFF then ON again in the same session; no second popup should appear. Repeat ON/OFF at least five times; wait for Saving recording to finish each time, verify separate playable MP4s, and verify no extra consent popup.
3. Verify automatic capture of the Host microphone and system playback (play a permitted spoken test clip), then disconnect one source and eventually both. Video must continue; available Host audio should resume when devices return. Speak unique phrases on each machine; Client audio must not be included. LAN is screen-only.
4. Switch Host playback default and microphone while recording. Check recovery, silence interval, sound and duration. Unplug/replug one device. Verify remaining audio and screen continue.
5. Click the Host red recording dot to revoke. Verify Client stops, file finalizes, and packet count ceases. Reconnect and confirm fresh permission is required.
6. In a controlled test, interrupt recording-lease renewal for more than six seconds while maintaining the authorized remote session. Verify the current recording ends, the indicator disappears, and late renewals cannot restart the retired recording ID. Manually start a new recording only if prior session consent is still active. If the Host clicked the dot to revoke, a new session with explicit approval is required.
7. Run normal stop/disconnect and 5, 30, 60, 90 minute tests. Compare playback with a visible stopwatch; verify no silent unexpectedly missing sections and measure A/V drift.
8. Same hardware/network and activity, recording OFF then ON: note Host and Client CPU %, RAM, GPU, network throughput, frame rate, input/display latency, disk use and Host-audio packet count/client buffer drops (developer debug output at recording stop, not shown in the sidebar). In each run move the cursor continuously, click a test window, and scroll an authorized document, checking for freezes before and after recording starts. Mark results as measured and do not infer latency from FPS. Use a high-frame-rate camera/stopwatch for actual input-to-display latency or an instrumented build.
9. PCM transport budget: 48,000 * 2 * 16 = 1.536 Mbit/s (before framing/TLS); 25 packets/s, 40 ms per packet. This is independent of screen streaming. Under load, dropped packets may produce silence. Do not call it lossless or production-ready until long-duration and impairment tests pass.

Native build (from project-gupt-windows-app):
```powershell
cmake -S . -B build-dynamic-recording -G "Visual Studio 18 2026" -A x64
cmake --build build-dynamic-recording --target Gupt --config Release
.\build-dynamic-recording\Release\Gupt.exe
```
Run `ctest --test-dir build-dynamic-recording -C Release --output-on-failure` after building. If cmake is not on PATH, use the Visual Studio bundled cmake executable.
