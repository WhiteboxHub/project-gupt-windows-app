#!/usr/bin/env python3
"""Wire-protocol parity test for Gupt macOS Unix domain socket IPC bridge."""

import json
import os
import socket
import struct
import tempfile
import unittest

BRIDGE_MAGIC = 0x47555054  # "GUPT"
BRIDGE_VERSION = 1
MSG_HELLO = 1
MSG_HEALTH_CHECK = 2
MSG_SCREENSHOT_REQUEST = 3
MSG_SCREENSHOT_RESPONSE = 4
MSG_ERROR = 5
MSG_SHUTDOWN = 6
HDR_FMT = "<IHHI"
HDR_SIZE = struct.calcsize(HDR_FMT)


def encode_frame(msg_type: int, payload: bytes) -> bytes:
    header = struct.pack(HDR_FMT, BRIDGE_MAGIC, BRIDGE_VERSION, msg_type, len(payload))
    return header + payload


def decode_frame(data: bytes):
    assert len(data) >= HDR_SIZE
    magic, version, msg_type, payload_len = struct.unpack(HDR_FMT, data[:HDR_SIZE])
    assert magic == BRIDGE_MAGIC
    assert version == BRIDGE_VERSION
    return msg_type, data[HDR_SIZE : HDR_SIZE + payload_len]


def recv_frame(sock: socket.socket):
    hdr = b""
    while len(hdr) < HDR_SIZE:
        chunk = sock.recv(HDR_SIZE - len(hdr))
        if not chunk:
            raise EOFError("socket closed while reading header")
        hdr += chunk
    magic, version, msg_type, payload_len = struct.unpack(HDR_FMT, hdr)
    assert magic == BRIDGE_MAGIC
    assert version == BRIDGE_VERSION
    body = b""
    while len(body) < payload_len:
        chunk = sock.recv(payload_len - len(body))
        if not chunk:
            raise EOFError("socket closed while reading payload")
        body += chunk
    return msg_type, body


class TestBridgeWireProtocol(unittest.TestCase):
    def test_header_layout_matches_windows_bridge(self):
        self.assertEqual(HDR_SIZE, 12)
        payload = json.dumps({"token": "deadbeef"}).encode("utf-8")
        frame = encode_frame(MSG_HELLO, payload)
        msg_type, body = decode_frame(frame)
        self.assertEqual(msg_type, MSG_HELLO)
        self.assertEqual(json.loads(body.decode("utf-8"))["token"], "deadbeef")

    def test_screenshot_request_roundtrip_over_live_socket(self):
        sock_path = os.environ.get("GUPT_BRIDGE_SOCKET")
        token_path = os.environ.get("GUPT_TOKEN_PATH")
        if not sock_path or not token_path or not os.path.exists(sock_path):
            self.skipTest("Set GUPT_BRIDGE_SOCKET and GUPT_TOKEN_PATH to test against running Gupt Mac app")

        with open(token_path, "r", encoding="utf-8") as f:
            token = f.read().strip()

        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(3.0)
            s.connect(sock_path)
            s.sendall(encode_frame(MSG_HELLO, json.dumps({"token": token}).encode("utf-8")))
            msg_type, body = recv_frame(s)
            self.assertEqual(msg_type, MSG_HELLO)
            self.assertTrue(json.loads(body.decode("utf-8"))["ok"])

            s.sendall(encode_frame(MSG_HEALTH_CHECK, b"{}"))
            msg_type, body = recv_frame(s)
            self.assertEqual(msg_type, MSG_HEALTH_CHECK)
            hc = json.loads(body.decode("utf-8"))
            self.assertTrue(hc["ok"])

            req = {"request_id": "py-1", "format": "png", "mode": "full", "quality": 90}
            s.sendall(encode_frame(MSG_SCREENSHOT_REQUEST, json.dumps(req).encode("utf-8")))
            msg_type, body = recv_frame(s)
            if hc.get("has_frame"):
                self.assertEqual(msg_type, MSG_SCREENSHOT_RESPONSE)
                meta_len = struct.unpack("<I", body[:4])[0]
                meta = json.loads(body[4 : 4 + meta_len].decode("utf-8"))
                self.assertTrue(meta["ok"])
                self.assertEqual(body[4 + meta_len : 4 + meta_len + 8], b"\x89PNG\r\n\x1a\n")
            else:
                self.assertEqual(msg_type, MSG_ERROR)

            s.sendall(encode_frame(MSG_SHUTDOWN, b"{}"))
            msg_type, _ = recv_frame(s)
            self.assertEqual(msg_type, MSG_SHUTDOWN)


if __name__ == "__main__":
    unittest.main()
