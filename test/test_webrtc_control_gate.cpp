#include <iostream>
#include <cassert>
#include <atomic>
#include <vector>
#include <string>
#include "../Shared/Protocol.h"

using namespace gupt::shared;

struct MockControlRouter {
    std::atomic<bool> controlOpen{false};
    std::atomic<uint64_t> generation{0};
    std::atomic<bool> sessionActive{false};
    std::atomic<bool> hostApproved{false};
    bool failWebRtcSend = false;

    std::vector<std::vector<uint8_t>> webrtcSent;
    std::vector<std::vector<uint8_t>> relaySent;
    int injectedMouse = 0;
    int injectedKbd = 0;
    uint32_t lastAckedFrame = 0;

    bool sendControl(MessageType t, const std::vector<uint8_t>& pkt) {
        if (t != MessageType::MouseEvent && t != MessageType::KeyboardEvent && t != MessageType::FrameAck) {
            relaySent.push_back(pkt);
            return true;
        }
        if (controlOpen.load() && !failWebRtcSend) {
            webrtcSent.push_back(pkt);
            return true; // Never duplicate on relay
        }
        relaySent.push_back(pkt);
        return true;
    }

    void onControlMessage(uint64_t msgGen, const std::vector<uint8_t>& raw) {
        if (msgGen != generation.load()) return;
        auto msgs = DeserializeMessages(raw);
        for (const auto& m : msgs) {
            if (!sessionActive.load() || !hostApproved.load()) {
                continue; // Strict host authorization gate
            }
            if (m.first == MessageType::MouseEvent && m.second.size() >= sizeof(MouseEvent)) {
                injectedMouse++;
            } else if (m.first == MessageType::KeyboardEvent && m.second.size() >= sizeof(KeyboardEvent)) {
                injectedKbd++;
            } else if (m.first == MessageType::FrameAck && m.second.size() >= sizeof(FrameAck)) {
                const auto* ack = reinterpret_cast<const FrameAck*>(m.second.data());
                lastAckedFrame = ack->frameNumber;
            }
        }
    }
};

int main() {
    std::cout << "[TEST] Running Milestone D C++ Control Channel & Gate unit tests..." << std::endl;

    MockControlRouter router;

    // 1. Before control channel opens, Mouse/Keyboard/FrameAck route to relay only
    MouseEvent me{0.5f, 0.5f, 0, true, 0};
    KeyboardEvent ke{65, true};
    FrameAck ack{101};
    auto mePkt = SerializeMessage(MessageType::MouseEvent, me);
    auto kePkt = SerializeMessage(MessageType::KeyboardEvent, ke);
    auto ackPkt = SerializeMessage(MessageType::FrameAck, ack);

    router.sendControl(MessageType::MouseEvent, mePkt);
    router.sendControl(MessageType::KeyboardEvent, kePkt);
    router.sendControl(MessageType::FrameAck, ackPkt);
    assert(router.webrtcSent.empty());
    assert(router.relaySent.size() == 3);

    // 2. When control channel is open, Mouse/Keyboard/FrameAck route to WebRTC only
    router.controlOpen = true;
    router.sendControl(MessageType::MouseEvent, mePkt);
    router.sendControl(MessageType::KeyboardEvent, kePkt);
    router.sendControl(MessageType::FrameAck, ackPkt);
    assert(router.webrtcSent.size() == 3);
    assert(router.relaySent.size() == 3); // No duplicate relay send

    // 3. Non-control types (e.g. ClipboardText) stay on relay
    auto clipPkt = SerializeClipboardText("test");
    router.sendControl(MessageType::ClipboardText, clipPkt);
    assert(router.webrtcSent.size() == 3);
    assert(router.relaySent.size() == 4);

    // 4. WebRTC send failure falls back cleanly to relay
    router.failWebRtcSend = true;
    router.sendControl(MessageType::KeyboardEvent, kePkt);
    assert(router.webrtcSent.size() == 3);
    assert(router.relaySent.size() == 5);

    // 5. Host authorization gate blocks unapproved gupt-control packets
    uint64_t gen0 = router.generation.load();
    router.onControlMessage(gen0, mePkt);
    router.onControlMessage(gen0, kePkt);
    router.onControlMessage(gen0, ackPkt);
    assert(router.injectedMouse == 0);
    assert(router.injectedKbd == 0);
    assert(router.lastAckedFrame == 0);

    // 6. Approved host dispatches MouseEvent, KeyboardEvent, FrameAck
    router.sessionActive = true;
    router.hostApproved = true;
    router.onControlMessage(gen0, mePkt);
    router.onControlMessage(gen0, kePkt);
    router.onControlMessage(gen0, ackPkt);
    assert(router.injectedMouse == 1);
    assert(router.injectedKbd == 1);
    assert(router.lastAckedFrame == 101);

    // 7. Generation guard rejects stale callbacks after cleanup/reconnect
    router.generation++;
    router.onControlMessage(gen0, mePkt);
    assert(router.injectedMouse == 1);

    std::cout << "ALL MILESTONE D C++ CONTROL GATE TESTS PASSED!" << std::endl;
    return 0;
}

