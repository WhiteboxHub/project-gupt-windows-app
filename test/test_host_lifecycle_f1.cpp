#include <iostream>
#include <cassert>
#include <atomic>
#include <string>
#include <vector>
#include <cstdint>
#include "../Shared/Protocol.h"

using namespace gupt::shared;

// Mirrors Milestone F1 Windows Host lifecycle & relay recovery state machine in Launcher/main.cpp
struct MockHostLifecycleF1 {
    std::atomic<bool> appRunning{true};
    std::atomic<bool> sessionActive{false};
    std::atomic<bool> hostApproved{false};
    std::atomic<bool> approvalPending{false};
    std::atomic<bool> explicitDisconnect{false};
    std::atomic<bool> relayConnected{true};
    std::atomic<bool> relayReconnecting{false};
    std::atomic<bool> relayThreadStarted{false};
    std::atomic<int> relayThreadCount{0};

    uint64_t webrtcGen = 0;
    bool webrtcActive = false;
    bool webrtcControlOpen = false;
    int approvalPromptCount = 0;
    int reconnectAttempts = 0;
    std::vector<uint32_t> backoffSchedule;
    bool processExited = false;

    void startRelayReceiverOnce() {
        if (!relayThreadStarted.exchange(true)) {
            relayThreadCount++;
        }
    }

    void runMainLoopTick() {
        // Mirrors: while (g_AppRunning.load()) { ... }
        if (!appRunning.load()) {
            processExited = true;
        }
    }

    void onConnectRequest(bool acceptIfPrompted) {
        explicitDisconnect = false;
        if (sessionActive.load() && hostApproved.load()) {
            // Seamless reconnect: re-accept without re-prompting, and renegotiate WebRTC
            webrtcGen++;
            webrtcActive = true;
            webrtcControlOpen = true;
            return;
        }
        approvalPending = true;
        approvalPromptCount++;
        approvalPending = false;
        if (acceptIfPrompted) {
            hostApproved = true;
            sessionActive = true;
            webrtcGen++;
            webrtcActive = true;
            webrtcControlOpen = true;
        } else {
            hostApproved = false;
            sessionActive = false;
        }
    }

    void onTemporaryRelayDisconnect() {
        relayConnected = false;
        if (!appRunning.load()) {
            return; // Stop retrying on application exit
        }
        relayReconnecting = true;
        // F1 invariant: NEVER clear sessionActive, hostApproved, or appRunning!
        reconnectAttempts++;
        int shift = (reconnectAttempts > 1) ? (reconnectAttempts - 1) : 0;
        if (shift > 4) shift = 4;
        uint32_t backoffMs = 500u << shift;
        if (backoffMs > 8000u) backoffMs = 8000u;
        backoffSchedule.push_back(backoffMs);
    }

    void onRelayReconnected() {
        relayConnected = true;
        relayReconnecting = false;
        reconnectAttempts = 0;
    }

    void onExplicitDisconnect() {
        sessionActive = false;
        hostApproved = false;
        approvalPending = false;
        explicitDisconnect = true;
        webrtcGen++;
        webrtcActive = false;
        webrtcControlOpen = false;
    }

    void onAppExit() {
        appRunning = false;
        relayConnected = false;
        runMainLoopTick();
    }
};

int main() {
    std::cout << "[TEST] Running Milestone F1 Host Lifecycle & Relay Recovery tests..." << std::endl;

    MockHostLifecycleF1 host;

    // 1. Normal Host startup: app stays alive even before controller connects (sessionActive == false)
    host.startRelayReceiverOnce();
    host.startRelayReceiverOnce(); // duplicate call must NOT spawn second thread
    assert(host.relayThreadCount == 1);
    host.runMainLoopTick();
    assert(!host.processExited);
    assert(!host.sessionActive.load());

    // 2. Normal Windows Host -> Mac Controller connection + Host approval
    host.onConnectRequest(true);
    assert(host.sessionActive.load());
    assert(host.hostApproved.load());
    assert(host.approvalPromptCount == 1);
    assert(host.webrtcActive && host.webrtcControlOpen);
    uint64_t gen1 = host.webrtcGen;

    // 3. Temporary relay disconnection does NOT terminate Gupt.exe or clear Host approval
    host.onTemporaryRelayDisconnect();
    host.runMainLoopTick();
    assert(!host.processExited);
    assert(host.appRunning.load());
    assert(host.sessionActive.load());
    assert(host.hostApproved.load());
    assert(host.relayReconnecting.load());
    assert(host.backoffSchedule.back() == 500);

    // Bounded backoff progression: 500 -> 1000 -> 2000 -> 4000 -> 8000 -> 8000
    host.onTemporaryRelayDisconnect(); // #2 -> 1000
    host.onTemporaryRelayDisconnect(); // #3 -> 2000
    host.onTemporaryRelayDisconnect(); // #4 -> 4000
    host.onTemporaryRelayDisconnect(); // #5 -> 8000
    host.onTemporaryRelayDisconnect(); // #6 -> 8000 (capped)
    assert((host.backoffSchedule == std::vector<uint32_t>{500, 1000, 2000, 4000, 8000, 8000}));

    // 4. Relay recovery + Controller reconnect seamlessly re-accepts WITHOUT re-prompting and renegotiates WebRTC
    host.onRelayReconnected();
    assert(!host.relayReconnecting.load());
    assert(host.relayConnected.load());
    host.onConnectRequest(false); // acceptIfPrompted=false proves no prompt is needed
    assert(host.approvalPromptCount == 1); // still 1!
    assert(host.webrtcGen > gen1);
    assert(host.webrtcActive && host.webrtcControlOpen);

    // 5. Explicit controller disconnect terminates session while Host stays available for a new session
    host.onExplicitDisconnect();
    assert(!host.sessionActive.load());
    assert(!host.hostApproved.load());
    assert(host.explicitDisconnect.load());
    assert(!host.webrtcActive && !host.webrtcControlOpen);
    // Even if relay blips after explicit disconnect, Host recovers relay & requires fresh approval for a new session
    host.onTemporaryRelayDisconnect();
    host.onRelayReconnected();
    host.onConnectRequest(true);
    assert(host.sessionActive.load());
    assert(host.hostApproved.load());
    assert(host.approvalPromptCount == 2); // Fresh approval required!

    // 6. Application exit stops relay retries and shuts down cleanly
    host.onAppExit();
    assert(!host.appRunning.load());
    assert(host.processExited);
    size_t backoffsAtExit = host.backoffSchedule.size();
    host.onTemporaryRelayDisconnect();
    assert(host.backoffSchedule.size() == backoffsAtExit);

    std::cout << "ALL MILESTONE F1 HOST LIFECYCLE TESTS PASSED!" << std::endl;
    return 0;
}

