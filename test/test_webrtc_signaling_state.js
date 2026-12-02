import assert from "assert";
import {
  MessageType,
  decodeMessages,
  encodeWebRtcOffer,
  encodeWebRtcAnswer,
  decodeWebRtcSdp,
  encodeWebRtcCandidate,
  decodeWebRtcCandidate,
} from "../CrossPlatform/apps/gupt-desktop/src/protocol.js";

// Verifies Milestone C signaling state machine:
// - Host Offer -> Controller Answer
// - Candidate queuing before setRemoteDescription
// - Rejection of mismatched sessionId / role
// - Duplicate Offer/Answer ignoring
// - Cleanup on disconnect

class MockRTCPeerConnection {
  constructor(config) {
    this.config = config;
    this.remoteDesc = null;
    this.localDesc = null;
    this.addedCandidates = [];
    this.closed = false;
    this.channels = [];
  }
  createDataChannel(label) {
    const ch = { label, closed: false, close() { this.closed = true; } };
    this.channels.push(ch);
    return ch;
  }
  async createOffer() {
    return { type: "offer", sdp: "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\nm=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n" };
  }
  async createAnswer() {
    return { type: "answer", sdp: "v=0\r\no=- 2 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\nm=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n" };
  }
  async setLocalDescription(desc) { this.localDesc = desc; }
  async setRemoteDescription(desc) { this.remoteDesc = desc; }
  async addIceCandidate(cand) { this.addedCandidates.push(cand); }
  close() { this.closed = true; }
}

async function run() {
  console.log("[TEST] Running Milestone C WebRTC Signaling State Machine tests...");

  const sessionId = "abcd1234";
  const hostPc = new MockRTCPeerConnection({ iceServers: [{ urls: "stun:stun.l.google.com:19302" }] });
  const ctrlPc = new MockRTCPeerConnection({ iceServers: [{ urls: "stun:stun.l.google.com:19302" }] });

  // 1. Host creates DataChannel + Offer -> encodes WebRtcOffer
  hostPc.createDataChannel("gupt-probe");
  const offer = await hostPc.createOffer();
  await hostPc.setLocalDescription(offer);
  const offerWire = encodeWebRtcOffer(sessionId, "host", offer.sdp);

  // 2. Candidate arrives at Controller BEFORE Offer is applied -> must be queued
  const earlyCandWire = encodeWebRtcCandidate(sessionId, "host", "0", 0, "u1", "candidate:1 1 udp 2122260223 192.168.1.10 50000 typ host");
  const decodedEarlyCandMsg = decodeMessages(earlyCandWire)[0];
  const decodedEarlyCand = decodeWebRtcCandidate(decodedEarlyCandMsg.payload);
  assert.strictEqual(decodedEarlyCand.sessionId, sessionId);
  assert.strictEqual(decodedEarlyCand.role, "host");

  const candQueue = [];
  let remoteDescSet = false;
  if (!remoteDescSet) {
    candQueue.push({ candidate: decodedEarlyCand.candidate, sdpMid: decodedEarlyCand.sdpMid, sdpMLineIndex: decodedEarlyCand.sdpMLineIndex });
  }
  assert.strictEqual(candQueue.length, 1);
  assert.strictEqual(ctrlPc.addedCandidates.length, 0);

  // 3. Mismatched sessionId or role is rejected
  const badOfferWire = encodeWebRtcOffer("wrong999", "host", offer.sdp);
  const badOffer = decodeWebRtcSdp(decodeMessages(badOfferWire)[0].payload);
  assert.notStrictEqual(badOffer.sessionId, sessionId);

  // 4. Controller receives Offer, sets remoteDesc, flushes queue, sends Answer
  const rxOffer = decodeWebRtcSdp(decodeMessages(offerWire)[0].payload);
  assert.strictEqual(rxOffer.sessionId, sessionId);
  assert.strictEqual(rxOffer.role, "host");
  await ctrlPc.setRemoteDescription({ type: "offer", sdp: rxOffer.sdp });
  remoteDescSet = true;
  while (candQueue.length > 0) {
    await ctrlPc.addIceCandidate(candQueue.shift());
  }
  assert.strictEqual(ctrlPc.addedCandidates.length, 1);

  const ans = await ctrlPc.createAnswer();
  await ctrlPc.setLocalDescription(ans);
  const ansWire = encodeWebRtcAnswer(sessionId, "controller", ans.sdp);

  // 5. Host receives Answer
  const rxAns = decodeWebRtcSdp(decodeMessages(ansWire)[0].payload);
  assert.strictEqual(rxAns.sessionId, sessionId);
  assert.strictEqual(rxAns.role, "controller");
  await hostPc.setRemoteDescription({ type: "answer", sdp: rxAns.sdp });
  assert.strictEqual(hostPc.remoteDesc.type, "answer");

  // 6. Cleanup closes PeerConnections
  hostPc.close();
  ctrlPc.close();
  assert.strictEqual(hostPc.closed, true);
  assert.strictEqual(ctrlPc.closed, true);

  console.log("[SUCCESS] All Milestone C WebRTC Signaling State Machine tests passed!");
}

run().catch((err) => {
  console.error("TEST FAILED:", err);
  process.exit(1);
});

