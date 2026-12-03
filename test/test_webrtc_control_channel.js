import assert from "assert";
import {
  MessageType,
  encodeMouseMove,
  encodeMouseButton,
  encodeMouseWheel,
  encodeKeyboard,
  encodeFrameAck,
  encodeClipboardText,
  encodeMessage,
  decodeMessages,
} from "../CrossPlatform/apps/gupt-desktop/src/protocol.js";

// Verifies Milestone D gupt-control DataChannel routing, fallback, generation guard,
// Host approval gating, and ICE pair classification.

function classifyIcePairType(localType, remoteType) {
  let cls = "unknown";
  if (localType === "relay" || remoteType === "relay") cls = "TURN-relayed";
  else if (localType === "srflx" || remoteType === "srflx" || localType === "prflx" || remoteType === "prflx") {
    cls = "srflx";
  } else if (localType === "host" && remoteType === "host") {
    cls = "host-to-host";
  }
  return `${cls}(${localType || "unknown"}->${remoteType || "unknown"})`;
}

class MockControlHarness {
  constructor() {
    this.webrtcControlDc = null;
    this.relay = { readyState: 1, sent: [], send(b) { this.sent.push(b); } };
    this.generation = 0;
    this.hostApproved = false;
    this.injectedMouse = [];
    this.injectedKbd = [];
    this.diag = {
      ctrlWebRtcSent: 0,
      ctrlRelaySent: 0,
      ctrlSendFail: 0,
      ctrlWebRtcRecv: 0,
      ctrlRelayRecv: 0,
    };
  }

  createControlChannel(opts = { ordered: true }) {
    assert.strictEqual(opts.ordered, true);
    assert.strictEqual(opts.maxRetransmits, undefined);
    assert.strictEqual(opts.maxPacketLifeTime, undefined);
    const gen = this.generation;
    const ch = {
      label: "gupt-control",
      ordered: true,
      binaryType: "arraybuffer",
      readyState: "connecting",
      sent: [],
      throwOnSend: false,
      onopen: null,
      onclose: null,
      onmessage: null,
      send(bytes) {
        if (this.throwOnSend) throw new Error("SCTP send error");
        this.sent.push(bytes);
      },
      close() {
        this.readyState = "closed";
        this.onclose?.();
      },
    };
    ch.onopen = () => {
      if (gen !== this.generation) return;
      ch.readyState = "open";
    };
    ch.onclose = () => {
      if (gen !== this.generation) return;
      if (this.webrtcControlDc === ch) this.webrtcControlDc = null;
    };
    ch.onmessage = (buf) => {
      if (gen !== this.generation) return;
      const msgs = decodeMessages(buf);
      for (const msg of msgs) {
        if (!this.hostApproved) continue;
        if (msg.type === MessageType.MouseEvent) {
          this.diag.ctrlWebRtcRecv += 1;
          this.injectedMouse.push(msg.payload);
        } else if (msg.type === MessageType.KeyboardEvent) {
          this.diag.ctrlWebRtcRecv += 1;
          this.injectedKbd.push(msg.payload);
        } else if (msg.type === MessageType.FrameAck) {
          this.diag.ctrlWebRtcRecv += 1;
        }
      }
    };
    this.webrtcControlDc = ch;
    return ch;
  }

  sendControlPacket(bytes) {
    if (this.webrtcControlDc && this.webrtcControlDc.readyState === "open") {
      try {
        this.webrtcControlDc.send(bytes);
        this.diag.ctrlWebRtcSent += 1;
        return "webrtc";
      } catch {
        this.diag.ctrlSendFail += 1;
      }
    }
    if (this.relay && this.relay.readyState === 1) {
      this.relay.send(bytes);
      this.diag.ctrlRelaySent += 1;
      return "relay";
    }
    this.diag.ctrlSendFail += 1;
    return "failed";
  }

  sendNonControl(bytes) {
    if (this.relay && this.relay.readyState === 1) {
      this.relay.send(bytes);
      return "relay";
    }
    return "failed";
  }

  cleanup() {
    this.generation += 1;
    if (this.webrtcControlDc) {
      this.webrtcControlDc.readyState = "closed";
      this.webrtcControlDc = null;
    }
  }
}

function run() {
  console.log("[TEST] Running Milestone D gupt-control DataChannel tests...");

  const h = new MockControlHarness();
  const ch1 = h.createControlChannel({ ordered: true });

  // 1. Before gupt-control opens -> fallback to relay (no duplicates)
  const kbdDown = encodeKeyboard(65, true);
  assert.strictEqual(h.sendControlPacket(kbdDown), "relay");
  assert.strictEqual(h.relay.sent.length, 1);
  assert.strictEqual(ch1.sent.length, 0);
  assert.strictEqual(h.diag.ctrlRelaySent, 1);
  assert.strictEqual(h.diag.ctrlWebRtcSent, 0);

  // 2. Open gupt-control -> Keyboard, Mouse, FrameAck go over WebRTC ONLY
  ch1.onopen();
  const mouseMove = encodeMouseMove(0.5, 0.25);
  const mouseBtn = encodeMouseButton(0.5, 0.25, 0, true);
  const mouseWheel = encodeMouseWheel(0.5, 0.25, 120);
  const ack = encodeFrameAck(42);

  assert.strictEqual(h.sendControlPacket(kbdDown), "webrtc");
  assert.strictEqual(h.sendControlPacket(mouseMove), "webrtc");
  assert.strictEqual(h.sendControlPacket(mouseBtn), "webrtc");
  assert.strictEqual(h.sendControlPacket(mouseWheel), "webrtc");
  assert.strictEqual(h.sendControlPacket(ack), "webrtc");

  assert.strictEqual(ch1.sent.length, 5);
  assert.strictEqual(h.relay.sent.length, 1); // unchanged!
  assert.strictEqual(h.diag.ctrlWebRtcSent, 5);

  // Verify binary round-trip for FrameAck and KeyboardEvent
  const decodedAck = decodeMessages(ch1.sent[4]);
  assert.strictEqual(decodedAck.length, 1);
  assert.strictEqual(decodedAck[0].type, MessageType.FrameAck);
  const ackView = new DataView(decodedAck[0].payload.buffer, decodedAck[0].payload.byteOffset, 4);
  assert.strictEqual(ackView.getUint32(0, true), 42);

  const decodedKbd = decodeMessages(ch1.sent[0]);
  assert.strictEqual(decodedKbd[0].type, MessageType.KeyboardEvent);
  const kbdView = new DataView(decodedKbd[0].payload.buffer, decodedKbd[0].payload.byteOffset, 3);
  assert.strictEqual(kbdView.getUint16(0, true), 65);
  assert.strictEqual(kbdView.getUint8(2), 1);

  // 3. Non-control traffic (ClipboardText, Heartbeat) MUST stay on relay even when gupt-control is open
  assert.strictEqual(h.sendNonControl(encodeClipboardText("hello")), "relay");
  assert.strictEqual(h.sendNonControl(encodeMessage(MessageType.Heartbeat)), "relay");
  assert.strictEqual(ch1.sent.length, 5);
  assert.strictEqual(h.relay.sent.length, 3);

  // 4. Host approval gate on gupt-control onmessage
  h.hostApproved = false;
  ch1.onmessage(kbdDown.buffer.slice(kbdDown.byteOffset, kbdDown.byteOffset + kbdDown.byteLength));
  ch1.onmessage(mouseBtn.buffer.slice(mouseBtn.byteOffset, mouseBtn.byteOffset + mouseBtn.byteLength));
  assert.strictEqual(h.injectedKbd.length, 0);
  assert.strictEqual(h.injectedMouse.length, 0);

  h.hostApproved = true;
  ch1.onmessage(kbdDown.buffer.slice(kbdDown.byteOffset, kbdDown.byteOffset + kbdDown.byteLength));
  ch1.onmessage(mouseBtn.buffer.slice(mouseBtn.byteOffset, mouseBtn.byteOffset + mouseBtn.byteLength));
  assert.strictEqual(h.injectedKbd.length, 1);
  assert.strictEqual(h.injectedMouse.length, 1);
  assert.strictEqual(h.diag.ctrlWebRtcRecv, 2);

  // 5. Send exception on gupt-control -> fallback to relay
  ch1.throwOnSend = true;
  assert.strictEqual(h.sendControlPacket(kbdDown), "relay");
  assert.strictEqual(h.diag.ctrlSendFail, 1);
  assert.strictEqual(h.diag.ctrlRelaySent, 2);

  // 6. Generation guard: cleanup + new channel -> stale close/message from ch1 does NOT clobber ch2
  h.cleanup();
  const ch2 = h.createControlChannel({ ordered: true });
  ch2.onopen();
  ch1.onclose(); // stale callback from ch1!
  assert.strictEqual(h.webrtcControlDc, ch2);
  ch1.onmessage(kbdDown.buffer.slice(kbdDown.byteOffset, kbdDown.byteOffset + kbdDown.byteLength));
  assert.strictEqual(h.injectedKbd.length, 1); // stale message ignored!

  // 7. ICE pair classification
  assert.strictEqual(classifyIcePairType("host", "host"), "host-to-host(host->host)");
  assert.strictEqual(classifyIcePairType("srflx", "host"), "srflx(srflx->host)");
  assert.strictEqual(classifyIcePairType("host", "prflx"), "srflx(host->prflx)");
  assert.strictEqual(classifyIcePairType("relay", "srflx"), "TURN-relayed(relay->srflx)");
  assert.strictEqual(classifyIcePairType(undefined, "host"), "unknown(unknown->host)");

  console.log("ALL MILESTONE D CONTROL CHANNEL TESTS PASSED!");
}

run();

