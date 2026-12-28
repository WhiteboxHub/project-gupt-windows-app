# Phase 1: Windows screen recording and remote control stability

This branch starts from Windows main and retains its existing transport and build architecture. Both test computers must run the same new build. Use an authorized test session with the host operator present.

- Build the Gupt target in Release and run CTest if tests are available.
- Test the connection dialog: Yes permits remote access and screen recording; No permits remote access only; Cancel rejects. Verify no file is created for No or Cancel.
- On an approved session toggle recording on and off several times. Verify distinct playable files under Downloads\\Gupt, recording status, the host red dot, and the dot's click-to-stop behavior. Verify approval expires if replies stop and the client does not automatically resume recording after disconnect.
- Hold the sidebar open while moving the cursor, clicking, dragging and scrolling. Compare recording on and off. Confirm clicks and releases are not coalesced with pointer movement.
- Record an idle screen, active screen, and resolution change. Verify files finalize and timestamps progress; test 5, 30, 60 and 90 minutes.
- Measure CPU, GPU, RAM, frame rate, input-to-display latency, network and disk throughput before and during recording on identical hardware. Record actual results; no performance target is yet verified.
- Host audio transport is deliberately excluded from this first phase. The audio capture worker's automatic endpoint retry is groundwork only: the client does not capture local microphone/playback to misrepresent it as Host audio.
- The baseline relay/LAN transport remains unchanged apart from connection handling. Verify session separation, explicit reconnect approval and transport behavior before any production deployment. Authenticated Host audio over TLS and A/V synchronization are follow-up tasks.
