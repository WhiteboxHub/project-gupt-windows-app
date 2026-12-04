import assert from "assert";

// Verifies Milestone F2 macOS relay socket ownership, stale callback isolation,
// WebRTC preservation during temporary relay drops, and disconnect reason handling.

class MockWebSocket {
  constructor(url) {
    this.url = url;
    this.readyState = 1; // OPEN
    this.listeners = { open: [], message: [], close: [], error: [] };
    this._guptStale = false;
  }
  addEventListener(type, fn) {
    this.listeners[type].push(fn);
  }
  emit(type, ev = {}) {
    for (const fn of this.listeners[type]) fn(ev);
  }
  close() {
    this.readyState = 3;
    // Simulate async browser close event firing after replacement
    this._pendingClose = () => this.emit("close", { code: 1005, reason: "" });
  }
  flushClose() {
    if (this._pendingClose) {
      const fn = this._pendingClose;
      this._pendingClose = null;
      fn();
    }
  }
  send() {}
}

class MockMacLifecycleF2 {
  constructor() {
    this.relay = null;
    this.relayGeneration = 0;
    this.activeSessionId = "";
    this.isSessionConnected = false;
    this.intentionalDisconnect = false;
    this.reconnectAttempts = 0;
    this.reconnectTimer = null;
    this.scheduledTimers = [];
    this.clearedTimers = [];
    this.nextTimerId = 1;
    this.webrtcPc = null;
    this.webrtcControlDc = null;
    this.cleanupCalls = [];
    this.disconnectReasons = [];
    this.errors = [];
    this.hostApproved = false;
  }

  cleanupWebRtcPeerConnection(caller = "unknown") {
    if (this.webrtcPc || this.webrtcControlDc) {
      this.cleanupCalls.push(caller);
      this.webrtcPc = null;
      this.webrtcControlDc = null;
    }
  }

  closeRelaySocket(reason = "replaced") {
    if (!this.relay) return null;
    const old = this.relay;
    this.relay = null;
    this.relayGeneration += 1;
    old._guptStale = true;
    old.close();
    return old;
  }

  connectRelay(role, session) {
    if (this.reconnectTimer !== null) {
      this.clearedTimers.push(this.reconnectTimer);
      this.reconnectTimer = null;
    }
    const prev = this.closeRelaySocket(`connect-${role}-${session}`);
    const gen = ++this.relayGeneration;
    const ws = new MockWebSocket(`wss://relay/${role}/${session}`);
    this.relay = ws;

    const isOwnedSocket = () => {
      if (ws._guptStale || ws !== this.relay || gen !== this.relayGeneration || (this.activeSessionId && session !== this.activeSessionId)) {
        return false;
      }
      return true;
    };

    ws.addEventListener("open", () => {
      if (!isOwnedSocket()) return;
      this.reconnectAttempts = 0;
    });
    ws.addEventListener("message", () => {
      if (!isOwnedSocket()) return;
    });
    ws.addEventListener("close", (ev) => {
      if (!isOwnedSocket()) return;
      this.handleRelayClose(role, session, ws, gen, ev);
    });
    ws.addEventListener("error", () => {
      if (!isOwnedSocket()) return;
      this.errors.push(session);
    });
    return { ws, gen, prev };
  }

  handleRelayClose(role, session, closedWs = null, closedGen = null) {
    if (
      (closedWs && (closedWs._guptStale || closedWs !== this.relay)) ||
      (closedGen !== null && closedGen !== this.relayGeneration) ||
      (this.activeSessionId && session !== this.activeSessionId)
    ) {
      return "ignored-stale";
    }

    this.isSessionConnected = false;
    const pcState = this.webrtcPc?.connectionState || "none";
    if (this.webrtcPc && pcState === "connected") {
      // Preserve connected PeerConnection and open gupt-control!
    } else if (this.webrtcPc) {
      this.cleanupWebRtcPeerConnection("relay-close-nonconnected");
    }

    if (this.intentionalDisconnect) return "intentional";

    if (this.reconnectTimer !== null) {
      this.clearedTimers.push(this.reconnectTimer);
      this.reconnectTimer = null;
    }
    this.reconnectAttempts += 1;
    const id = this.nextTimerId++;
    this.reconnectTimer = id;
    this.scheduledTimers.push({ id, session, attempt: this.reconnectAttempts });
    return "scheduled-reconnect";
  }

  startClient(session) {
    if (this.reconnectTimer !== null) {
      this.clearedTimers.push(this.reconnectTimer);
      this.reconnectTimer = null;
    }
    const prev = this.closeRelaySocket("start-client");
    this.intentionalDisconnect = false;
    this.isSessionConnected = false;
    this.activeSessionId = session;
    this.reconnectAttempts = 0;
    const res = this.connectRelay("client", session);
    return { ...res, prev };
  }

  disconnect(reason = "") {
    this.disconnectReasons.push(reason || "user");
    this.intentionalDisconnect = true;
    this.isSessionConnected = false;
    this.hostApproved = false;
    if (this.reconnectTimer !== null) {
      this.clearedTimers.push(this.reconnectTimer);
      this.reconnectTimer = null;
    }
    this.cleanupWebRtcPeerConnection(`disconnect:${reason || "user"}`);
    this.closeRelaySocket(`disconnect:${reason || "user"}`);
    this.activeSessionId = "";
  }

  onHostRejected() {
    this.hostApproved = false;
    this.cleanupWebRtcPeerConnection("host-rejected");
  }

  onPcConnectionStateChange(state) {
    if (state === "failed") {
      this.cleanupWebRtcPeerConnection("pc-connection-failed");
    }
  }
}

function run() {
  console.log("[TEST] Running Milestone F2 macOS Relay Lifecycle & WebRTC Preservation tests...");

  const m = new MockMacLifecycleF2();

  // 1 & 2. Old relay socket (dac6b84d) closes/errors AFTER new session (a48ff185) starts
  const s1 = m.startClient("dac6b84d");
  s1.ws.emit("open");
  s1.ws.emit("close", { code: 1006 }); // schedules reconnect timer #1 for dac6b84d
  assert.strictEqual(m.scheduledTimers.length, 1);
  assert.strictEqual(m.reconnectTimer, 1);

  // Start new session a48ff185 -> clears timer #1 and marks s1.ws stale
  const s2 = m.startClient("a48ff185");
  assert.ok(m.clearedTimers.includes(1));
  m.isSessionConnected = true;
  m.webrtcPc = { connectionState: "connected" };
  m.webrtcControlDc = { readyState: "open" };

  // Old socket s1.ws emits close & error -> MUST NOT affect a48ff185 or clean up WebRTC
  s1.ws.flushClose();
  s1.ws.emit("close", { code: 1006 });
  s1.ws.emit("error");
  assert.strictEqual(m.activeSessionId, "a48ff185");
  assert.strictEqual(m.isSessionConnected, true);
  assert.strictEqual(m.cleanupCalls.length, 0);
  assert.strictEqual(m.errors.length, 0);
  assert.ok(m.webrtcPc !== null);

  // 3 & 4. Active relay socket closes temporarily while WebRTC is connected -> WebRTC preserved, single reconnect
  s2.ws.emit("close", { code: 1006 });
  assert.strictEqual(m.cleanupCalls.length, 0);
  assert.ok(m.webrtcPc !== null);
  assert.strictEqual(m.webrtcControlDc.readyState, "open");
  assert.strictEqual(m.scheduledTimers.length, 2);
  const s2Reconnect = m.connectRelay("client", "a48ff185");
  // Flushing old s2.ws close after replacement does NOT trigger duplicate reconnect
  s2.ws.flushClose();
  assert.strictEqual(m.scheduledTimers.length, 2);

  // 5. Starting a new session clears any pending reconnect timer
  s2Reconnect.ws.emit("close", { code: 1006 });
  const pendingTimer = m.reconnectTimer;
  assert.ok(pendingTimer !== null);
  m.startClient("next1234");
  assert.ok(m.clearedTimers.includes(pendingTimer));
  assert.strictEqual(m.reconnectTimer, null);

  // 6. Explicit user disconnect (via button wrapper) passes "user-click" (not PointerEvent) and cleans up WebRTC
  m.webrtcPc = { connectionState: "connected" };
  m.webrtcControlDc = { readyState: "open" };
  const clickHandler = () => m.disconnect("user-click");
  clickHandler({ type: "pointerdown" });
  assert.strictEqual(m.disconnectReasons[0], "user-click");
  assert.strictEqual(m.cleanupCalls.at(-1), "disconnect:user-click");
  assert.strictEqual(m.webrtcPc, null);

  // 7. Explicit peer Disconnect cleans up WebRTC
  m.startClient("peerdisc");
  m.webrtcPc = { connectionState: "connected" };
  m.disconnect("Host disconnected the session.");
  assert.strictEqual(m.disconnectReasons.at(-1), "Host disconnected the session.");
  assert.strictEqual(m.webrtcPc, null);

  // 8. Host approval rejection cleans up WebRTC
  m.webrtcPc = { connectionState: "connecting" };
  m.onHostRejected();
  assert.strictEqual(m.cleanupCalls.at(-1), "host-rejected");
  assert.strictEqual(m.webrtcPc, null);

  // 9. Failed WebRTC connection cleans up PC
  m.webrtcPc = { connectionState: "failed" };
  m.onPcConnectionStateChange("failed");
  assert.strictEqual(m.cleanupCalls.at(-1), "pc-connection-failed");
  assert.strictEqual(m.webrtcPc, null);

  // 10. Non-connected WebRTC IS cleaned up on relay close (not left dangling)
  const s3 = m.startClient("halfopen");
  m.webrtcPc = { connectionState: "connecting" };
  s3.ws.emit("close", { code: 1006 });
  assert.strictEqual(m.cleanupCalls.at(-1), "relay-close-nonconnected");
  assert.strictEqual(m.webrtcPc, null);

  console.log("ALL MILESTONE F2 MACOS RELAY LIFECYCLE TESTS PASSED!");
}

run();

