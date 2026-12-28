# Recording validation: screen stability and negotiated Host audio

Use matching test builds on two Windows machines and an explicitly authorized session. Host audio is available only when the TLS signaling server advertises `recordingAudio: "pcm-v1"` and enforces v2-only audio dispatch; otherwise this Windows build retains screen-only recording. Current Common server source does not advertise that capability yet. Do not turn on the capability without implementing the server-side relay checks.

- Yes at the Host prompt allows the disclosed sources, No allows remote access only, Cancel rejects. Verify the Host red dot is visible while recording; click it to revoke and confirm audio capture and recording stop. Reconnect requires fresh approval.
- Toggle recording repeatedly. Check screen frames, Host voice and Host playback together, and verify Client microphone is not used. Switch defaults and unplug/replug devices; screen and input must keep working. Use a permitted test audio clip.
- Exercise LAN/legacy and unsupported server configurations: remote control and screen-only recording continue, no audio packet is generated.
- Exercise mouse and keyboard, sidebar open, fullscreen, dragging and scrolling; compare recording OFF, screen-only, and screen+audio on identical hardware/network.
- Use arbitrary user-selected recording lengths, including sustained sessions. Check playback, A/V drift against a visible stopwatch/clap, file finalization, CPU/GPU, memory growth, network and disk throughput. No recording-duration cutoff is introduced; the signaling service's existing session policy is independent.
- Simulate congestion and verify no unbounded audio accumulation. Four unacknowledged audio packets max, one pending Host packet, bounded timestamped client buffer; gaps become silence. PCM bandwidth is approximately 1.536 Mbit/s plus framing. Codec compression and full adaptive video bitrate are not included.
- Windows debugger OutputDebugString reports Host audio sent/acknowledged/dropped and max send time; Client buffer drops, input queue peak and max recording write time. These are diagnostics, not actual input-to-screen latency. Measure input latency with instrumented observations or a high-frame-rate camera.
- Host-relative sample indices and a receiver clock anchor approximate audio/video timing. Shared TCP transmission can still encounter head-of-line delay. Actual sync, workload and reliability require native testing.

Build and test:
```powershell
cmake -S . -B build-recording-audio -A x64
cmake --build build-recording-audio --target Gupt --config Release
ctest --test-dir build-recording-audio -C Release --output-on-failure
```
