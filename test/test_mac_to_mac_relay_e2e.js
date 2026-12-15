import assert from "assert";
import http from "http";
import { createRequire } from "module";
import {
  MessageType,
  decodeFrame,
  decodeMessages,
  decodeClipboardText,
  encodeClipboardText,
  encodeConnectRequest,
  encodeConnectResponse,
  encodeFrameAck,
  encodeKeyboard,
  encodeMessage,
  encodeMouseButton,
  encodeMouseMove,
} from "../CrossPlatform/apps/gupt-desktop/src/protocol.js";

const require = createRequire(import.meta.url);
const WebSocket = require("../SignalingServer/node_modules/ws");
const { server } = require("../SignalingServer/server");

function httpGetJson(baseUrl, reqPath) {
  return new Promise((resolve, reject) => {
    http
      .get(`${baseUrl}${reqPath}`, (res) => {
        let body = "";
        res.on("data", (chunk) => (body += chunk));
        res.on("end", () => {
          try {
            resolve({ status: res.statusCode, json: JSON.parse(body) });
          } catch (err) {
            reject(err);
          }
        });
      })
      .on("error", reject);
  });
}

function connectWs(wsUrl) {
  return new Promise((resolve, reject) => {
    const ws = new WebSocket(wsUrl);
    ws.binaryType = "arraybuffer";
    ws.once("open", () => resolve(ws));
    ws.once("error", reject);
  });
}

function nextMessage(ws, timeoutMs = 4000) {
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      cleanup();
      reject(new Error("Timed out waiting for WebSocket message"));
    }, timeoutMs);

    const onMsg = (data, isBinary) => {
      cleanup();
      resolve({ data, isBinary });
    };
    const onClose = (code, reason) => {
      cleanup();
      reject(new Error(`WebSocket closed (${code}): ${reason?.toString() || ""}`));
    };
    const cleanup = () => {
      clearTimeout(timer);
      ws.off("message", onMsg);
      ws.off("close", onClose);
    };

    ws.once("message", onMsg);
    ws.once("close", onClose);
  });
}

function encodeTestFrame(frameNum, width, height, jpegBytes) {
  const headerSize = 41;
  const payload = new Uint8Array(headerSize + jpegBytes.byteLength);
  const view = new DataView(payload.buffer);
  view.setUint32(0, frameNum, true);
  view.setUint32(4, width, true);
  view.setUint32(8, height, true);
  view.setUint32(12, width, true);
  view.setUint32(16, height, true);
  view.setUint32(20, 0, true);
  view.setUint32(24, 0, true);
  view.setUint32(28, 32, true);
  view.setUint8(32, 0);
  view.setBigUint64(33, BigInt(Date.now()), true);
  payload.set(jpegBytes, headerSize);
  return encodeMessage(MessageType.FrameData, payload);
}

async function run() {
  console.log("[TEST] Running Mac-to-Mac Relay End-to-End integration test...");

  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
  const { port } = server.address();
  const baseUrl = `http://127.0.0.1:${port}`;
  const wsBase = `ws://127.0.0.1:${port}`;

  let hostWs;
  let clientWs;

  try {
    // 1. Mac Host registers session
    const reg = await httpGetJson(baseUrl, "/register");
    assert.strictEqual(reg.status, 200);
    const { sessionId, hostSecret } = reg.json;
    assert.ok(sessionId && hostSecret);

    // 2. Mac Host opens /relay-v2 and sends relay_auth
    hostWs = await connectWs(`${wsBase}/relay-v2?role=host&session=${encodeURIComponent(sessionId)}`);
    const hostAuthP = nextMessage(hostWs);
    hostWs.send(JSON.stringify({ type: "relay_auth", role: "host", sessionId, hostSecret }));
    const hostAuthAck = await hostAuthP;
    assert.strictEqual(hostAuthAck.isBinary, false);
    assert.strictEqual(JSON.parse(hostAuthAck.data.toString()).type, "relay_auth_ok");

    // 3. Mac Client opens /relay-v2 and sends relay_auth (NOT binary ConnectRequest first)
    clientWs = await connectWs(`${wsBase}/relay-v2?role=client&session=${encodeURIComponent(sessionId)}`);
    const clientAuthP = nextMessage(clientWs);
    clientWs.send(JSON.stringify({ type: "relay_auth", role: "client", sessionId }));
    const clientAuthAck = await clientAuthP;
    assert.strictEqual(clientAuthAck.isBinary, false);
    assert.strictEqual(JSON.parse(clientAuthAck.data.toString()).type, "relay_auth_ok");

    // 4. After relay_auth_ok, Mac Client sends ConnectRequest; Mac Host approves
    const hostReqP = nextMessage(hostWs);
    clientWs.send(encodeConnectRequest(sessionId));
    const hostReqMsg = await hostReqP;
    assert.strictEqual(hostReqMsg.isBinary, true);
    const reqDecoded = decodeMessages(new Uint8Array(hostReqMsg.data));
    assert.strictEqual(reqDecoded.length, 1);
    assert.strictEqual(reqDecoded[0].type, MessageType.ConnectRequest);

    const clientRespP = nextMessage(clientWs);
    hostWs.send(encodeConnectResponse(true, "OK"));
    const clientRespMsg = await clientRespP;
    const respDecoded = decodeMessages(new Uint8Array(clientRespMsg.data));
    assert.strictEqual(respDecoded.length, 1);
    assert.strictEqual(respDecoded[0].type, MessageType.ConnectResponse);
    assert.strictEqual(respDecoded[0].payload[0], 1);

    // 5. Mac Host streams FrameData; Mac Client decodes and ACKs
    const fakeJpeg = new Uint8Array([0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0xff, 0xd9]);
    const clientFrameP = nextMessage(clientWs);
    hostWs.send(encodeTestFrame(7, 1440, 900, fakeJpeg));
    const clientFrameMsg = await clientFrameP;
    const frameMsgs = decodeMessages(new Uint8Array(clientFrameMsg.data));
    assert.strictEqual(frameMsgs.length, 1);
    assert.strictEqual(frameMsgs[0].type, MessageType.FrameData);
    const decodedFrame = decodeFrame(frameMsgs[0].payload);
    assert.strictEqual(decodedFrame.frameNumber, 7);
    assert.strictEqual(decodedFrame.totalWidth, 1440);
    assert.strictEqual(decodedFrame.totalHeight, 900);
    assert.deepStrictEqual(Array.from(decodedFrame.jpeg), Array.from(fakeJpeg));

    const hostAckP = nextMessage(hostWs);
    clientWs.send(encodeFrameAck(decodedFrame.frameNumber));
    const hostAckMsg = await hostAckP;
    const ackMsgs = decodeMessages(new Uint8Array(hostAckMsg.data));
    assert.strictEqual(ackMsgs[0].type, MessageType.FrameAck);
    assert.strictEqual(new DataView(ackMsgs[0].payload.buffer, ackMsgs[0].payload.byteOffset, 4).getUint32(0, true), 7);

    // 6. Mac Client sends mouse, keyboard, and clipboard to Mac Host
    const hostMouseP = nextMessage(hostWs);
    clientWs.send(encodeMouseMove(0.25, 0.75));
    const hostMouseMsg = await hostMouseP;
    const mouseMsgs = decodeMessages(new Uint8Array(hostMouseMsg.data));
    assert.strictEqual(mouseMsgs[0].type, MessageType.MouseEvent);

    const hostClickP = nextMessage(hostWs);
    clientWs.send(encodeMouseButton(0.25, 0.75, 0, true));
    const hostClickMsg = await hostClickP;
    assert.strictEqual(decodeMessages(new Uint8Array(hostClickMsg.data))[0].type, MessageType.MouseEvent);

    const hostKbdP = nextMessage(hostWs);
    clientWs.send(encodeKeyboard(0x5b, true));
    const hostKbdMsg = await hostKbdP;
    assert.strictEqual(decodeMessages(new Uint8Array(hostKbdMsg.data))[0].type, MessageType.KeyboardEvent);

    const hostClipP = nextMessage(hostWs);
    clientWs.send(encodeClipboardText("mac-to-mac-sync"));
    const hostClipMsg = await hostClipP;
    const clipMsgs = decodeMessages(new Uint8Array(hostClipMsg.data));
    assert.strictEqual(clipMsgs[0].type, MessageType.ClipboardText);
    assert.strictEqual(decodeClipboardText(clipMsgs[0].payload).text, "mac-to-mac-sync");

    // 7. Disconnect propagates cleanly
    const hostDiscP = nextMessage(hostWs);
    clientWs.send(encodeMessage(MessageType.Disconnect));
    const hostDiscMsg = await hostDiscP;
    assert.strictEqual(decodeMessages(new Uint8Array(hostDiscMsg.data))[0].type, MessageType.Disconnect);

    console.log("[SUCCESS] Mac-to-Mac Relay End-to-End integration test PASSED!");
  } finally {
    if (clientWs && clientWs.readyState === WebSocket.OPEN) clientWs.close();
    if (hostWs && hostWs.readyState === WebSocket.OPEN) hostWs.close();
    server.close();
  }
}

run().catch((err) => {
  console.error("E2E TEST FAILED:", err);
  process.exit(1);
});
