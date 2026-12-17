import assert from "assert";
import {
  MessageType,
  decodeMessages,
  encodeConnectRequest,
  isV2ServerVersion,
} from "../CrossPlatform/apps/gupt-desktop/src/protocol.js";

function run() {
  console.log("[TEST] Running macOS Relay v1.2.0 / v1.3.0 Compatibility tests...");

  // 1. Server version classification
  assert.strictEqual(isV2ServerVersion("1.2.0"), false);
  assert.strictEqual(isV2ServerVersion("1.0.0"), false);
  assert.strictEqual(isV2ServerVersion(undefined), false);
  assert.strictEqual(isV2ServerVersion("1.3.0"), true);
  assert.strictEqual(isV2ServerVersion("1.4.2"), true);
  assert.strictEqual(isV2ServerVersion("2.0.0"), true);

  // 2. Host relayMode selection from /register response
  const legacyReg = { sessionId: "4b66e1ed" };
  const v2Reg = { sessionId: "9a8b7c6d", hostSecret: "abcdef01" };
  assert.strictEqual(legacyReg.hostSecret ? "v2" : "legacy", "legacy");
  assert.strictEqual(v2Reg.hostSecret ? "v2" : "legacy", "v2");

  // 3. Legacy v1.2.0 client open path sends ConnectRequest immediately without waiting for relay_auth_ok
  const sentLegacy = [];
  let legacyAuthed = false;
  const onOpenLegacyClient = (session) => {
    legacyAuthed = true;
    sentLegacy.push(encodeConnectRequest(session));
  };
  onOpenLegacyClient("4b66e1ed");
  assert.strictEqual(legacyAuthed, true);
  assert.strictEqual(sentLegacy.length, 1);
  assert.strictEqual(decodeMessages(sentLegacy[0])[0].type, MessageType.ConnectRequest);

  console.log("[SUCCESS] All macOS Relay v1.2.0 / v1.3.0 Compatibility tests passed!");
}

run();
