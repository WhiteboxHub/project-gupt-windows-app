import "./styles.css";
import {
  MessageType,
  decodeFrame,
  decodeMessages,
  encodeMessage,
  encodeConnectRequest,
  encodeConnectResponse,
  encodeFrameAck,
  decodeClipboardText,
  encodeClipboardText,
  encodeKeyboard,
  encodeMouseButton,
  encodeMouseMove,
  encodeMouseWheel,
  encodeWebRtcOffer,
  encodeWebRtcAnswer,
  decodeWebRtcSdp,
  encodeWebRtcCandidate,
  decodeWebRtcCandidate,
  encodeRecordingState,
  decodeRecordingState,
  encodeAudioData,
  decodeAudioData,
  isV2ServerVersion,
} from "./protocol.js";

const DEFAULT_SIGNALING_HOST = "gupt-signal-server-v2-t2qsmk4yka-uc.a.run.app";
const urlParams = new URLSearchParams(window.location.search);
const envSignalingUrl = (typeof import.meta !== "undefined" && import.meta.env?.VITE_GUPT_SIGNALING_URL) || "";
let envSignalingHost = "";
let envSignalingScheme = "";
if (envSignalingUrl) {
  try {
    const parsedEnvUrl = new URL(envSignalingUrl.includes("://") ? envSignalingUrl : `https://${envSignalingUrl}`);
    envSignalingHost = parsedEnvUrl.host;
    envSignalingScheme = parsedEnvUrl.protocol.replace(":", "");
  } catch (e) {
    envSignalingHost = envSignalingUrl.replace(/^https?:\/\//i, "").replace(/\/+$/, "");
  }
}
const SIGNALING_HOST = urlParams.get("signalHost") || window.localStorage?.getItem("gupt.signalHost") || envSignalingHost || DEFAULT_SIGNALING_HOST;
const SIGNALING_SCHEME = urlParams.get("insecure") === "1" ? "http" : (envSignalingScheme || "https");
const WS_SCHEME = SIGNALING_SCHEME === "http" ? "ws" : "wss";
const HTTP_BASE = `${SIGNALING_SCHEME}://${SIGNALING_HOST}`;
const RELAY_BASE_V2 = `${WS_SCHEME}://${SIGNALING_HOST}/relay-v2`;
const RELAY_BASE_V1 = `${WS_SCHEME}://${SIGNALING_HOST}/relay`;
const FORCE_LEGACY_MODE = urlParams.get("legacy") === "1";
const EXPLICIT_RELAY_MODE = urlParams.get("relayMode") || (typeof import.meta !== "undefined" && import.meta.env?.VITE_GUPT_RELAY_MODE) || "";
const cachedRelayModeByHost = new Map();
const FRAME_INTERVAL_MS = 25; // ~40 FPS - fluid and responsive
const JPEG_QUALITY = 0.72; // Crisp text clarity while keeping frames compact
const MAX_RELAY_BUFFER_BYTES = 128_000; // Drop frames when relay socket buffer exceeds 128KB to guarantee low latency
const MAX_PENDING_FRAMES = 1; // Only render latest frame to stay strictly realtime

const statusMsg = document.getElementById("status");
const streamStatus = document.getElementById("streamStatus");
const canvas = document.getElementById("screen");
const ctx = canvas.getContext("2d", { alpha: false });

const fullScreenBtn = document.getElementById("fullScreenBtn");
const exitFullScreenBtn = document.getElementById("exitFullScreenBtn");
const viewModeSelect = document.getElementById("viewModeSelect");
const streamSizeSelect = document.getElementById("streamSizeSelect");
const clipboardSyncToggle = document.getElementById("clipboardSyncToggle");
const freezeBanner = document.getElementById("freezeBanner");
const freezeBannerText = document.getElementById("freezeBannerText");
const bannerReconnectBtn = document.getElementById("bannerReconnectBtn");
const refreshStreamBtn = document.getElementById("refreshStreamBtn");

let activeSessionId = "";
let lastFrameReceivedAt = 0;

let lastKnownSessionId = "";

function setTextIfChanged(el, text) {
  if (!el) return false;
  const next = String(text ?? "");
  if (el.textContent === next) return false;
  el.textContent = next;
  return true;
}

function setHiddenIfChanged(el, hidden) {
  if (!el) return false;
  const next = !!hidden;
  if (el.hidden === next) return false;
  el.hidden = next;
  return true;
}

function triggerManualReconnect() {
  const session = activeSessionId || lastKnownSessionId || sessionInput.value.trim();
  if (!session) return;
  console.log("[RECONNECT] User requested stream reconnect for session:", session);
  setHiddenIfChanged(freezeBanner, true);
  setTextIfChanged(streamStatus, "Reconnecting stream...");
  pendingFrames = [];
  if (webrtcPc && webrtcPc.connectionState !== "connected") {
    cleanupWebRtcPeerConnection("manual-reconnect");
  }
  if (relay && relay.readyState === WebSocket.CONNECTING && activeSessionId === session) {
    diagLog("INFO", "Relay-WS", `Skipping duplicate manual reconnect while socket CONNECTING (session=${session})`);
    return;
  }
  if (isSessionConnected && relayAuthenticated && relay?.readyState === WebSocket.OPEN) {
    sendControlPacket("refresh", encodeMessage(MessageType.RefreshRequest));
    relay.send(encodeConnectRequest(session, clientInstanceToken));
    return;
  }
  connectRelay("client", session);
}

bannerReconnectBtn?.addEventListener("click", triggerManualReconnect);
refreshStreamBtn?.addEventListener("click", triggerManualReconnect);

async function setKeepAwake(active) {
  if (!window.__TAURI__?.core?.invoke) return;
  try {
    await window.__TAURI__.core.invoke("set_keep_awake", { active: !!active });
  } catch (err) {
    diagLog("WARN", "Power", `set_keep_awake(${!!active}) failed: ${err?.message || err}`);
  }
}

async function setHostBackgroundMode(hidden) {
  if (!window.__TAURI__?.core?.invoke) return;
  try {
    await window.__TAURI__.core.invoke("set_host_background_mode", { hidden: !!hidden });
  } catch (err) {
    diagLog("WARN", "HostMode", `set_host_background_mode(${!!hidden}) failed: ${err?.message || err}`);
  }
}

if (window.__TAURI__?.event?.listen) {
  window.__TAURI__.event.listen("gupt-tray-stop-hosting", () => {
    disconnect("Stopped hosting from tray.");
  }).catch(() => {});
}

let isAppFullscreen = false;

function syncFullscreenButtons(active) {
  isAppFullscreen = !!active;
  if (fullScreenBtn && exitFullScreenBtn) {
    fullScreenBtn.hidden = isAppFullscreen;
    exitFullScreenBtn.hidden = !isAppFullscreen;
  }
}

async function setAppFullscreen(enable) {
  if (window.__TAURI__?.core?.invoke) {
    try {
      await window.__TAURI__.core.invoke("set_fullscreen", { fullscreen: enable });
      syncFullscreenButtons(enable);
      return;
    } catch (err) {
      console.warn("Tauri set_fullscreen error:", err);
    }
  }
  try {
    if (enable && !document.fullscreenElement) {
      await document.documentElement.requestFullscreen();
    } else if (!enable && document.fullscreenElement) {
      await document.exitFullscreen();
    }
    syncFullscreenButtons(!!document.fullscreenElement);
  } catch (err) {
    console.warn("Fullscreen error:", err);
  }
}

if (fullScreenBtn && exitFullScreenBtn) {
  fullScreenBtn.addEventListener("click", () => {
    setAppFullscreen(true);
  });

  exitFullScreenBtn.addEventListener("click", () => {
    setAppFullscreen(false);
  });

  document.addEventListener("fullscreenchange", () => {
    syncFullscreenButtons(!!document.fullscreenElement);
  });
}

let resizeRafPending = false;
let lastFullscreenCheckAt = 0;

function handleUnifiedResize() {
  if (resizeRafPending) return;
  resizeRafPending = true;
  const run = () => {
    resizeRafPending = false;
    resizeCanvas();
    if (aiPanelEnabled) {
      syncAiPanelLayout();
    }
    const now = performance.now();
    if (window.__TAURI__?.core?.invoke && now - lastFullscreenCheckAt >= 250) {
      lastFullscreenCheckAt = now;
      window.__TAURI__.core.invoke("is_fullscreen").then((fs) => {
        syncFullscreenButtons(!!fs);
      }).catch(() => { });
    }
  };
  if (typeof requestAnimationFrame === "function") requestAnimationFrame(run);
  else run();
}

window.addEventListener("resize", handleUnifiedResize);

const sidebarToggle = document.getElementById("sidebarToggle");
const sidebar = document.getElementById("sidebar");

if (sidebarToggle && sidebar) {
  sidebarToggle.addEventListener("click", () => {
    sidebar.classList.toggle("open");
  });
}

const launcher = document.querySelector("#launcher");
const viewer = document.querySelector("#viewer");
const statusEl = document.querySelector("#status");
const sessionInput = document.querySelector("#sessionInput");
const connectBtn = document.querySelector("#connectBtn");
const startHostBtn = document.querySelector("#startHostBtn");
const clientModeBtn = document.querySelector("#clientMode");
const hostModeBtn = document.querySelector("#hostMode");
const disconnectBtn = document.querySelector("#disconnectBtn");
const hostApprovalModal = document.querySelector("#hostApprovalModal");
const approveHostBtn = document.querySelector("#approveHostBtn");
const rejectHostBtn = document.querySelector("#rejectHostBtn");

let mode = "client";
let hostApproved = false;
let hostApprovalPending = false;
let relayAuthenticated = false;
let relayMode = "v2"; // "v2" (/relay-v2 + relay_auth) or "legacy" (/relay v1.2.0)
let activeHostSecret = "";
let approvedClientToken = "";
let pendingClientToken = "";
const clientInstanceToken = (
  typeof crypto !== "undefined" && crypto.randomUUID
    ? crypto.randomUUID().replace(/-/g, "").slice(0, 20)
    : `${Date.now().toString(36)}${Math.random().toString(36).slice(2, 10)}`
);

// ── Phase 2.2 Milestone C: WebRTC PeerConnection & SDP/ICE Signaling ─────────
let webrtcPc = null;
let webrtcDc = null;
let webrtcControlDc = null;
let webrtcVideoDc = null;
let webrtcGeneration = 0;
let webrtcRole = null;
let webrtcSelectedPairType = "unknown";
let webrtcDisconnectRecoveryTimer = null;

function isWebRtcTransportHealthy() {
  if (!webrtcPc) return false;
  const pcState = webrtcPc.connectionState;
  const iceState = webrtcPc.iceConnectionState;
  if (pcState === "disconnected" || pcState === "failed" || pcState === "closed") return false;
  if (iceState === "disconnected" || iceState === "failed" || iceState === "closed") return false;
  return pcState === "connected" || iceState === "connected" || iceState === "completed";
}

function clearWebRtcDisconnectRecoveryTimer() {
  if (webrtcDisconnectRecoveryTimer) {
    clearTimeout(webrtcDisconnectRecoveryTimer);
    webrtcDisconnectRecoveryTimer = null;
  }
}
let webrtcRemoteDescSet = false;
let webrtcRemoteCandidateQueue = [];

// Milestone C.1 / D: 5-second Diagnostic Telemetry Counters (Diagnostic-only)
let diagRecvFrames = 0;
let diagRenderedFrames = 0;
let diagDroppedFrames = 0;
let diagTotalBytes = 0;
let diagMaxBytes = 0;
let diagTotalDecodeMs = 0;
let diagTotalRenderMs = 0;

let diagCtrlWebRtcSent = 0;
let diagCtrlRelaySent = 0;
let diagCtrlSendFail = 0;
let diagCtrlWebRtcRecv = 0;
let diagCtrlRelayRecv = 0;
let diagKbdWebRtcSent = 0;
let diagKbdRelaySent = 0;
let diagMouseWebRtcSent = 0;
let diagMouseRelaySent = 0;
let diagAckWebRtcSent = 0;
let diagAckRelaySent = 0;
// Billing & request measurement counters (cumulative totals for window comparisons)
let diagHttpHealthTotal = 0;
let diagHttpRegisterTotal = 0;
let diagWsConnectTotal = 0;
let diagWsAuthTotal = 0;
let diagWsClose1008Total = 0;
let diagReconnectTotal = 0;

const DIAG_MAX_BUFFER = 100;
let diagLogQueue = [];
let diagFlushTimer = null;

function flushDiagLogs() {
  diagFlushTimer = null;
  if (diagLogQueue.length === 0) return;
  const batch = diagLogQueue.splice(0, diagLogQueue.length);
  if (window.__TAURI__?.core?.invoke) {
    window.__TAURI__.core.invoke("append_diag_logs", { entries: batch }).catch(() => { });
  }
}

function diagLog(level, tag, message, flushImmediately = false) {
  const ts = new Date().toISOString();
  const line = `[${ts}] [${level}] [${tag}] ${message}`;
  if (level === "ERROR") console.error(line);
  else if (level === "WARN") console.warn(line);
  else console.log(line);

  if (diagLogQueue.length >= DIAG_MAX_BUFFER) {
    diagLogQueue.shift();
  }
  diagLogQueue.push(line);

  if (flushImmediately) {
    if (diagFlushTimer) {
      clearTimeout(diagFlushTimer);
      diagFlushTimer = null;
    }
    flushDiagLogs();
  } else if (!diagFlushTimer) {
    diagFlushTimer = setTimeout(flushDiagLogs, 1000);
  }
}

diagLog("INFO", "Gupt-UI", `Initialized (RTCPeerConnection=${typeof RTCPeerConnection === "function"})`, true);

function cleanupWebRtcPeerConnection(caller = "unknown") {
  const prevPcState = webrtcPc?.connectionState || "none";
  const prevIceState = webrtcPc?.iceConnectionState || "none";
  const prevCtrlState = webrtcControlDc?.readyState || "none";
  const hadPc = !!webrtcPc || !!webrtcControlDc || !!webrtcVideoDc || !!webrtcDc;

  clearWebRtcDisconnectRecoveryTimer();
  webrtcGeneration += 1;
  webrtcRemoteCandidateQueue = [];
  webrtcRemoteDescSet = false;
  webrtcSelectedPairType = "unknown";
  webrtcRole = null;
  if (webrtcControlDc) {
    try { webrtcControlDc.close(); } catch (e) { }
    webrtcControlDc = null;
  }
  if (webrtcVideoDc) {
    try { webrtcVideoDc.close(); } catch (e) { }
    webrtcVideoDc = null;
  }
  if (webrtcDc) {
    try { webrtcDc.close(); } catch (e) { }
    webrtcDc = null;
  }
  if (webrtcPc) {
    try { webrtcPc.close(); } catch (e) { }
    webrtcPc = null;
  }
  if (hadPc) {
    diagLog(
      "INFO",
      "WebRTC",
      `PeerConnection closed and cleaned up (caller=${caller}, session=${activeSessionId || "none"}, pc=${prevPcState}, ice=${prevIceState}, ctrlDc=${prevCtrlState})`,
      true
    );
  }
}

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

const VIDEO_CHUNK_MAGIC = 0xFF;

function setupVideoDataChannel(ch, gen, localRole) {
  let videoChunkAsm = null;
  ch.binaryType = "arraybuffer";
  ch.onopen = () => {
    if (gen !== webrtcGeneration) return;
    diagLog("INFO", "WebRTC", `DataChannel OPEN: ${ch.label} (role=${localRole}, ordered=${ch.ordered})`, true);
    if (localRole === "host") {
      forceNextFrame = true;
    }
  };
  ch.onclose = () => {
    if (gen !== webrtcGeneration) return;
    videoChunkAsm = null;
    if (webrtcVideoDc === ch) {
      webrtcVideoDc = null;
    }
    diagLog("INFO", "WebRTC", `DataChannel CLOSED: ${ch.label}`, true);
  };
  ch.onerror = (err) => {
    if (gen !== webrtcGeneration) return;
    diagLog("WARN", "WebRTC", `DataChannel ERROR (${ch.label}): ${err?.message || err}`);
  };
  ch.onmessage = async (event) => {
    if (gen !== webrtcGeneration || localRole !== "controller") return;
    try {
      let buf = event.data;
      if (buf instanceof Blob) {
        buf = await buf.arrayBuffer();
      } else if (ArrayBuffer.isView(buf)) {
        buf = buf.buffer.slice(buf.byteOffset, buf.byteOffset + buf.byteLength);
      }
      if (!(buf instanceof ArrayBuffer) || buf.byteLength === 0) return;

      const bytes = new Uint8Array(buf);
      if (bytes[0] === VIDEO_CHUNK_MAGIC) {
        if (bytes.byteLength <= 5) return;
        const hdr = new DataView(bytes.buffer, bytes.byteOffset, 5);
        const frameId = hdr.getUint16(1, true);
        const chunkIdx = hdr.getUint8(3);
        const chunkCount = hdr.getUint8(4);
        if (chunkCount === 0 || chunkIdx >= chunkCount) {
          videoChunkAsm = null;
          return;
        }
        if (!videoChunkAsm || videoChunkAsm.frameId !== frameId || videoChunkAsm.count !== chunkCount) {
          videoChunkAsm = {
            frameId,
            count: chunkCount,
            received: 0,
            parts: new Array(chunkCount),
            totalBytes: 0,
          };
        }
        if (!videoChunkAsm.parts[chunkIdx]) {
          const part = bytes.subarray(5);
          videoChunkAsm.parts[chunkIdx] = part;
          videoChunkAsm.received += 1;
          videoChunkAsm.totalBytes += part.byteLength;
        }
        if (videoChunkAsm.received < videoChunkAsm.count) {
          return;
        }
        const merged = new Uint8Array(videoChunkAsm.totalBytes);
        let offset = 0;
        for (let i = 0; i < videoChunkAsm.count; i += 1) {
          const p = videoChunkAsm.parts[i];
          if (!p) {
            videoChunkAsm = null;
            return;
          }
          merged.set(p, offset);
          offset += p.byteLength;
        }
        videoChunkAsm = null;
        for (const msg of decodeMessages(merged.buffer)) {
          if (msg.type === MessageType.FrameData) {
            handleIncomingFramePayload(msg.payload);
          }
        }
        return;
      }

      videoChunkAsm = null;
      for (const msg of decodeMessages(buf)) {
        if (msg.type === MessageType.FrameData) {
          handleIncomingFramePayload(msg.payload);
        }
      }
    } catch (err) {
      videoChunkAsm = null;
      diagLog("WARN", "WebRTC", `gupt-video onmessage decode error: ${err?.message || err}`);
    }
  };
}

function setupControlDataChannel(ch, gen, localRole) {
  ch.binaryType = "arraybuffer";
  ch.onopen = () => {
    if (gen !== webrtcGeneration) return;
    diagLog("INFO", "WebRTC", `DataChannel OPEN: ${ch.label} (role=${localRole}, ordered=${ch.ordered})`, true);
  };
  ch.onclose = () => {
    if (gen !== webrtcGeneration) return;
    if (webrtcControlDc === ch) {
      webrtcControlDc = null;
    }
    diagLog("INFO", "WebRTC", `DataChannel CLOSED: ${ch.label}`, true);
  };
  ch.onerror = (err) => {
    if (gen !== webrtcGeneration) return;
    diagLog("ERROR", "WebRTC", `DataChannel ERROR (${ch.label}): ${err?.message || err}`, true);
  };
  ch.onmessage = async (event) => {
    if (gen !== webrtcGeneration) return;
    try {
      let buf = event.data;
      if (buf instanceof Blob) {
        buf = await buf.arrayBuffer();
      } else if (ArrayBuffer.isView(buf)) {
        buf = buf.buffer.slice(buf.byteOffset, buf.byteOffset + buf.byteLength);
      }
      if (!(buf instanceof ArrayBuffer)) return;

      const messages = decodeMessages(buf);
      for (const msg of messages) {
        if (localRole === "host") {
          if (!hostApproved) {
            continue;
          }
          if (msg.type === MessageType.MouseEvent) {
            diagCtrlWebRtcRecv += 1;
            injectHostMousePayload(msg.payload);
          } else if (msg.type === MessageType.KeyboardEvent) {
            diagCtrlWebRtcRecv += 1;
            injectHostKeyboardPayload(msg.payload);
          } else if (msg.type === MessageType.FrameAck) {
            diagCtrlWebRtcRecv += 1;
            noteFrameAck(msg.payload);
          } else if (msg.type === MessageType.RefreshRequest) {
            forceNextFrame = true;
          } else if (msg.type === MessageType.RecordingState) {
            const notice = decodeRecordingState(msg.payload);
            if (notice) setHostRecordingNotice(notice.recording);
          } else if (msg.type === MessageType.Heartbeat) {
            diagCtrlWebRtcRecv += 1;
          } else if (msg.type === MessageType.Disconnect) {
            handleHostPeerDisconnect();
          }
        } else if (localRole === "controller") {
          if (
            msg.type === MessageType.FrameAck ||
            msg.type === MessageType.MouseEvent ||
            msg.type === MessageType.KeyboardEvent ||
            msg.type === MessageType.Heartbeat
          ) {
            diagCtrlWebRtcRecv += 1;
          }
        }
      }
    } catch (err) {
      diagLog("WARN", "WebRTC", `gupt-control onmessage decode error: ${err?.message || err}`);
    }
  };
}

async function flushWebRtcCandidateQueue() {
  if (!webrtcPc || !webrtcRemoteDescSet) return;
  while (webrtcRemoteCandidateQueue.length > 0) {
    const item = webrtcRemoteCandidateQueue.shift();
    try {
      await webrtcPc.addIceCandidate(item);
      diagLog("INFO", "WebRTC", `Added queued remote ICE candidate (${item.candidate?.slice(0, 60) || ""})`);
    } catch (err) {
      diagLog("WARN", "WebRTC", `Failed to add queued ICE candidate: ${err?.message || err}`);
    }
  }
}

async function initWebRtcPeerConnection(localRole, sessionId, isOfferer) {
  cleanupWebRtcPeerConnection("initWebRtcPeerConnection");
  const gen = webrtcGeneration;
  webrtcRole = localRole;
  if (typeof RTCPeerConnection !== "function") {
    diagLog("ERROR", "WebRTC", "RTCPeerConnection is unavailable in this WebView runtime", true);
    return;
  }

  try {
    webrtcPc = new RTCPeerConnection({
      iceServers: [{ urls: "stun:stun.l.google.com:19302" }],
    });
    diagLog("INFO", "WebRTC", `PeerConnection created (role=${localRole}, session=${sessionId}, offerer=${isOfferer})`, true);
  } catch (err) {
    diagLog("ERROR", "WebRTC", `PeerConnection creation failed: ${err?.message || err}`, true);
    return;
  }

  webrtcPc.onicegatheringstatechange = () => {
    diagLog("INFO", "WebRTC", `iceGatheringState -> ${webrtcPc?.iceGatheringState || "closed"}`);
  };

  webrtcPc.onicecandidate = (event) => {
    if (event.candidate && event.candidate.candidate) {
      diagLog("INFO", "WebRTC", `Local ICE candidate (${localRole}): ${event.candidate.candidate}`);
      if (relay?.readyState === WebSocket.OPEN) {
        relay.send(
          encodeWebRtcCandidate(
            sessionId,
            localRole,
            event.candidate.sdpMid ?? "",
            typeof event.candidate.sdpMLineIndex === "number" ? event.candidate.sdpMLineIndex : 0,
            event.candidate.usernameFragment ?? "",
            event.candidate.candidate
          )
        );
      }
    } else if (!event.candidate) {
      diagLog("INFO", "WebRTC", `Local ICE gathering complete (${localRole})`);
    }
  };

  webrtcPc.onconnectionstatechange = () => {
    if (gen !== webrtcGeneration) return;
    const state = webrtcPc?.connectionState;
    const lvl = state === "failed" ? "ERROR" : "INFO";
    diagLog(lvl, "WebRTC", `connectionState -> ${state} (session=${sessionId})`, state === "connected" || state === "failed");
    if (state === "connected") {
      clearWebRtcDisconnectRecoveryTimer();
      forceNextFrame = true;
    } else if (state === "disconnected") {
      forceNextFrame = true;
      clearWebRtcDisconnectRecoveryTimer();
      webrtcDisconnectRecoveryTimer = setTimeout(() => {
        webrtcDisconnectRecoveryTimer = null;
        if (gen !== webrtcGeneration || !webrtcPc || webrtcPc.connectionState !== "disconnected") return;
        diagLog("WARN", "WebRTC", `PeerConnection stayed disconnected, recovering (session=${sessionId})`, true);
        cleanupWebRtcPeerConnection("pc-disconnected-timeout");
        if (
          localRole === "host" &&
          hostApproved &&
          !intentionalDisconnect &&
          activeSessionId === sessionId &&
          relayAuthenticated &&
          relay?.readyState === WebSocket.OPEN
        ) {
          initWebRtcPeerConnection("host", sessionId, true).catch((err) =>
            console.error("[WebRTC] Host disconnect recovery init error:", err)
          );
        }
      }, 4500);
    } else if (state === "failed") {
      clearWebRtcDisconnectRecoveryTimer();
      cleanupWebRtcPeerConnection("pc-connection-failed");
      if (localRole === "host" && hostApproved && !intentionalDisconnect) {
        forceNextFrame = true;
        setTimeout(() => {
          if (
            hostApproved &&
            !intentionalDisconnect &&
            activeSessionId === sessionId &&
            !webrtcPc &&
            relayAuthenticated &&
            relay?.readyState === WebSocket.OPEN
          ) {
            initWebRtcPeerConnection("host", sessionId, true).catch((err) =>
              console.error("[WebRTC] Host recovery init error:", err)
            );
          }
        }, 1500);
      }
    }
  };

  webrtcPc.oniceconnectionstatechange = () => {
    if (gen !== webrtcGeneration) return;
    const iceState = webrtcPc?.iceConnectionState;
    const lvl = iceState === "failed" ? "ERROR" : "INFO";
    diagLog(lvl, "WebRTC", `iceConnectionState -> ${iceState}`, iceState === "connected" || iceState === "failed");
    if (iceState === "connected" || iceState === "completed") {
      try {
        webrtcPc?.getStats?.().then((stats) => {
          if (gen !== webrtcGeneration) return;
          let selectedPairId = null;
          stats.forEach((report) => {
            if (report.type === "transport" && report.selectedCandidatePairId) {
              selectedPairId = report.selectedCandidatePairId;
            }
          });
          let selectedReport = selectedPairId ? stats.get(selectedPairId) : null;
          if (!selectedReport) {
            stats.forEach((report) => {
              if (!selectedReport && report.type === "candidate-pair" && report.nominated && report.state === "succeeded") {
                selectedReport = report;
              }
            });
          }
          if (selectedReport) {
            const local = stats.get(selectedReport.localCandidateId);
            const remote = stats.get(selectedReport.remoteCandidateId);
            const pairType = classifyIcePairType(local?.candidateType, remote?.candidateType);
            webrtcSelectedPairType = pairType;
            diagLog(
              "INFO",
              "WebRTC",
              `Selected ICE pair: type=${pairType} local=${local?.candidateType} remote=${remote?.candidateType} proto=${local?.protocol}`,
              true
            );
          }
        }).catch(() => { });
      } catch (e) { }
    }
  };

  webrtcPc.ondatachannel = (event) => {
    if (gen !== webrtcGeneration) return;
    const ch = event.channel;
    diagLog("INFO", "WebRTC", `Remote DataChannel received: ${ch.label}`, true);
    if (ch.label === "gupt-control") {
      webrtcControlDc = ch;
      setupControlDataChannel(ch, gen, localRole);
    } else if (ch.label === "gupt-video") {
      webrtcVideoDc = ch;
      setupVideoDataChannel(ch, gen, localRole);
    } else {
      webrtcDc = ch;
      webrtcDc.onopen = () => {
        if (gen !== webrtcGeneration) return;
        diagLog("INFO", "WebRTC", `DataChannel OPEN: ${webrtcDc?.label}`, true);
      };
      webrtcDc.onclose = () => {
        if (gen !== webrtcGeneration) return;
        diagLog("INFO", "WebRTC", `DataChannel CLOSED: ${webrtcDc?.label}`, true);
      };
      webrtcDc.onerror = (err) => {
        if (gen !== webrtcGeneration) return;
        diagLog("ERROR", "WebRTC", `DataChannel ERROR (${webrtcDc?.label}): ${err?.message || err}`, true);
      };
    }
  };

  if (isOfferer) {
    try {
      webrtcDc = webrtcPc.createDataChannel("gupt-probe");
      diagLog("INFO", "WebRTC", `Created DataChannel: ${webrtcDc.label}`, true);
      webrtcDc.onopen = () => {
        if (gen !== webrtcGeneration) return;
        diagLog("INFO", "WebRTC", `DataChannel OPEN: ${webrtcDc?.label}`, true);
      };
      webrtcDc.onclose = () => {
        if (gen !== webrtcGeneration) return;
        diagLog("INFO", "WebRTC", `DataChannel CLOSED: ${webrtcDc?.label}`, true);
      };
      webrtcDc.onerror = (err) => {
        if (gen !== webrtcGeneration) return;
        diagLog("ERROR", "WebRTC", `DataChannel ERROR (${webrtcDc?.label}): ${err?.message || err}`, true);
      };

      webrtcControlDc = webrtcPc.createDataChannel("gupt-control", { ordered: true });
      diagLog("INFO", "WebRTC", `Created DataChannel: gupt-control (ordered=${webrtcControlDc.ordered})`, true);
      setupControlDataChannel(webrtcControlDc, gen, localRole);

      webrtcVideoDc = webrtcPc.createDataChannel("gupt-video", { ordered: true });
      diagLog("INFO", "WebRTC", `Created DataChannel: gupt-video (ordered=${webrtcVideoDc.ordered})`, true);
      setupVideoDataChannel(webrtcVideoDc, gen, localRole);

      const offer = await webrtcPc.createOffer();
      await webrtcPc.setLocalDescription(offer);
      if (relay?.readyState === WebSocket.OPEN) {
        diagLog("INFO", "WebRTC", `Sending SDP Offer (role=${localRole}, len=${offer.sdp.length})`, true);
        relay.send(encodeWebRtcOffer(sessionId, localRole, offer.sdp));
      }
    } catch (err) {
      diagLog("ERROR", "WebRTC", `Offer creation/send failed: ${err?.message || err}`, true);
    }
  } else {
    diagLog("INFO", "WebRTC", `PeerConnection ready as Answerer (role=${localRole}, session=${sessionId})`, true);
  }
}

async function handleWebRtcSignaling(type, payload, localRole, expectedPeerRole, sessionId) {
  if (type === MessageType.WebRtcOffer || type === MessageType.WebRtcAnswer) {
    const parsed = decodeWebRtcSdp(payload);
    if (!parsed || parsed.sessionId !== sessionId || parsed.role !== expectedPeerRole || !parsed.sdp) {
      console.warn("[WebRTC] Rejected invalid/mismatched SDP message");
      return;
    }
    if (type === MessageType.WebRtcOffer) {
      diagLog("INFO", "WebRTC", `Received SDP Offer (role=${parsed.role}, len=${parsed.sdp.length})`, true);
      if (!webrtcPc) {
        await initWebRtcPeerConnection(localRole, sessionId, false);
      }
      if (!webrtcPc || webrtcRemoteDescSet) {
        diagLog("WARN", "WebRTC", "Ignoring duplicate SDP Offer");
        return;
      }
      try {
        await webrtcPc.setRemoteDescription({ type: "offer", sdp: parsed.sdp });
        webrtcRemoteDescSet = true;
        diagLog("INFO", "WebRTC", "Applied remote SDP Offer", true);
        await flushWebRtcCandidateQueue();
        const answer = await webrtcPc.createAnswer();
        await webrtcPc.setLocalDescription(answer);
        if (relay?.readyState === WebSocket.OPEN) {
          diagLog("INFO", "WebRTC", `Sending SDP Answer (role=${localRole}, len=${answer.sdp.length})`, true);
          relay.send(encodeWebRtcAnswer(sessionId, localRole, answer.sdp));
        }
      } catch (err) {
        diagLog("ERROR", "WebRTC", `Offer/Answer processing failed: ${err?.message || err}`, true);
      }
    } else {
      if (!webrtcPc || webrtcRemoteDescSet) {
        diagLog("WARN", "WebRTC", "Ignoring duplicate/unsolicited SDP Answer");
        return;
      }
      try {
        await webrtcPc.setRemoteDescription({ type: "answer", sdp: parsed.sdp });
        webrtcRemoteDescSet = true;
        diagLog("INFO", "WebRTC", "Applied remote SDP Answer", true);
        await flushWebRtcCandidateQueue();
      } catch (err) {
        diagLog("ERROR", "WebRTC", `setRemoteDescription(Answer) failed: ${err?.message || err}`, true);
      }
    }
  } else if (type === MessageType.WebRtcCandidate) {
    const parsed = decodeWebRtcCandidate(payload);
    if (!parsed || parsed.sessionId !== sessionId || parsed.role !== expectedPeerRole || !parsed.candidate) {
      return;
    }
    const candInit = {
      candidate: parsed.candidate,
      sdpMid: parsed.sdpMid || null,
      sdpMLineIndex: parsed.sdpMLineIndex >= 0 ? parsed.sdpMLineIndex : 0,
    };
    if (!webrtcPc || !webrtcRemoteDescSet) {
      webrtcRemoteCandidateQueue.push(candInit);
    } else {
      try {
        await webrtcPc.addIceCandidate(candInit);
        console.log("[WebRTC] Added remote ICE candidate");
      } catch (err) {
        console.warn("[WebRTC] addIceCandidate failed:", err);
      }
    }
  }
}
let relay = null;
let remoteWidth = 0;
let remoteHeight = 0;
let drawScale = 1;
let drawScaleX = 1;
let drawScaleY = 1;
let drawX = 0;
let drawY = 0;
let hostCapture = null;
let hostCanvas = null;
let useNativeMacCapture = false;
let intentionalDisconnect = false;
let reconnectAttempts = 0;
let reconnectTimer = null;
let viewMode = "contain";
let streamScale = 1;
let lastErrorReportAt = 0;
let clipboardSyncEnabled = true;
let lastLocalClipboardText = "";
let lastRemoteClipboardText = "";
let isPollingClipboard = false;
let isSessionConnected = false;

clientModeBtn.addEventListener("click", () => setMode("client"));
hostModeBtn.addEventListener("click", () => setMode("host"));
connectBtn.addEventListener("click", startClient);
startHostBtn.addEventListener("click", startHost);
disconnectBtn.addEventListener("click", () => disconnect("user-click"));
viewModeSelect?.addEventListener("change", () => {
  viewMode = viewModeSelect.value;
  resizeCanvas();
});
streamSizeSelect?.addEventListener("change", () => {
  streamScale = Number(streamSizeSelect.value) || 1;
  forceNextFrame = true;
});
clipboardSyncToggle?.addEventListener("change", () => {
  clipboardSyncEnabled = clipboardSyncToggle.checked;
  streamStatus.textContent = clipboardSyncEnabled ? "Clipboard sync on" : "Clipboard sync off";
  if (clipboardSyncEnabled) {
    pollClipboardSync({ reportBlocked: true });
  }
});

if (window.ResizeObserver) {
  const ro = new ResizeObserver(() => {
    handleUnifiedResize();
  });
  ro.observe(document.documentElement);
}
window.addEventListener("error", (event) => {
  reportError("window-error", event.error || event.message);
});
window.addEventListener("unhandledrejection", (event) => {
  reportError("unhandled-rejection", event.reason);
});

function setMode(nextMode) {
  mode = nextMode;
  clientModeBtn.classList.toggle("selected", mode === "client");
  hostModeBtn.classList.toggle("selected", mode === "host");
  connectBtn.hidden = mode !== "client";
  startHostBtn.hidden = mode !== "host";
  sessionInput.toggleAttribute("readonly", mode === "host");
  statusEl.textContent = mode === "client" ? "Enter a Windows or Mac host session ID." : "Start host to generate a session ID.";
}

function clearCanvas(message = "") {
  const dpr = window.devicePixelRatio || 1;
  canvas.width = Math.max(1, Math.floor(window.innerWidth * dpr));
  canvas.height = Math.max(1, Math.floor(window.innerHeight * dpr));
  ctx.fillStyle = "#0c0d14";
  ctx.fillRect(0, 0, canvas.width, canvas.height);
  remoteWidth = 0;
  remoteHeight = 0;

  if (message) {
    ctx.save();
    ctx.fillStyle = "#a0a5b8";
    ctx.font = "600 22px -apple-system, BlinkMacSystemFont, 'Segoe UI', Roboto, sans-serif";
    ctx.textAlign = "center";
    ctx.textBaseline = "middle";
    ctx.fillText(message, canvas.width / 2, canvas.height / 2);
    ctx.restore();
  }
}

async function detectClientRelayMode() {
  if (FORCE_LEGACY_MODE) {
    diagLog("INFO", "Relay-WS", "Explicit ?legacy=1 requested -> relayMode=legacy");
    return "legacy";
  }
  if (EXPLICIT_RELAY_MODE === "v2") {
    return "v2";
  }
  // Skip redundant /health billing probes for the known production V2 Cloud Run host
  if (SIGNALING_HOST === DEFAULT_SIGNALING_HOST && !EXPLICIT_RELAY_MODE) {
    cachedRelayModeByHost.set(SIGNALING_HOST, "v2");
    return "v2";
  }
  if (cachedRelayModeByHost.has(SIGNALING_HOST)) {
    return cachedRelayModeByHost.get(SIGNALING_HOST);
  }
  try {
    diagHttpHealthTotal += 1;
    const controller = typeof AbortController !== "undefined" ? new AbortController() : null;
    const timer = controller ? setTimeout(() => controller.abort(), 3000) : null;
    const res = await fetch(`${HTTP_BASE}/health`, controller ? { signal: controller.signal } : undefined);
    if (timer) clearTimeout(timer);
    if (!res.ok) return "v2";
    const data = await res.json();
    const isExplicitV1 = typeof data?.version === "string" && !isV2ServerVersion(data.version) && data?.relay !== "/relay-v2";
    const detected = isExplicitV1 ? "legacy" : "v2";
    cachedRelayModeByHost.set(SIGNALING_HOST, detected);
    diagLog("INFO", "Relay-WS", `Detected signaling server version=${data?.version || "unknown"} -> relayMode=${detected}`);
    return detected;
  } catch (err) {
    diagLog("WARN", "Relay-WS", `Health probe failed, defaulting to /relay-v2: ${err?.message || err}`);
    return "v2";
  }
}

let sessionAttemptGen = 0;
let connectInFlight = false;
let hostRegisterInFlight = false;

function extractConnectToken(payload) {
  if (!payload || payload.byteLength < 96) return "";
  let end = 32;
  while (end < 96 && payload[end] !== 0) end += 1;
  return new TextDecoder().decode(payload.subarray(32, end));
}

async function startClient() {
  const session = sessionInput.value.trim();
  if (!session) {
    setTextIfChanged(statusEl, "Enter a session ID.");
    return;
  }
  if (connectInFlight && activeSessionId === session) {
    diagLog("INFO", "Session", `Ignoring duplicate startClient while connect in flight (session=${session})`);
    return;
  }

  const attemptGen = ++sessionAttemptGen;
  connectInFlight = true;
  try {
    if (reconnectTimer) {
      clearTimeout(reconnectTimer);
      reconnectTimer = null;
      diagLog("INFO", "Relay-WS", "Cleared pending reconnect timer on startClient");
    }
    closeRelaySocket("start-client");
    intentionalDisconnect = false;
    isSessionConnected = false;
    setAiSessionStatus(false, "disconnected");
    relayAuthenticated = false;
    activeSessionId = session;
    reconnectAttempts = 0;
    lastFrameReceivedAt = 0;
    pendingFrames = [];

    clearCanvas(`Connecting to host (${session})...`);
    showViewer();
    setKeepAwake(true);
    setTextIfChanged(streamStatus, "Connecting to host...");
    relayMode = await detectClientRelayMode();
    if (attemptGen !== sessionAttemptGen || intentionalDisconnect || activeSessionId !== session) {
      diagLog("INFO", "Session", `Aborted superseded startClient attempt (session=${session})`);
      return;
    }
    diagLog("INFO", "Session", `Starting client session=${session} relayMode=${relayMode}`, true);
    connectRelay("client", session);
  } finally {
    if (attemptGen === sessionAttemptGen) {
      connectInFlight = false;
    }
  }
}

async function startHost() {
  if (hostRegisterInFlight) {
    diagLog("INFO", "Session", "Ignoring duplicate startHost while registration in flight");
    return;
  }
  const attemptGen = ++sessionAttemptGen;
  hostRegisterInFlight = true;
  try {
    if (reconnectTimer) {
      clearTimeout(reconnectTimer);
      reconnectTimer = null;
      diagLog("INFO", "Relay-WS", "Cleared pending reconnect timer on startHost");
    }
    closeRelaySocket("start-host");
    setTextIfChanged(statusEl, "Registering host...");
    diagHttpRegisterTotal += 1;
    const register = await fetch(`${HTTP_BASE}/register`);
    if (attemptGen !== sessionAttemptGen) {
      diagLog("INFO", "Session", "Aborted superseded startHost registration");
      return;
    }
    if (!register.ok) {
      throw new Error(`Registration failed (${register.status})`);
    }
    const { sessionId, hostSecret } = await register.json();
    sessionInput.value = sessionId;
    activeSessionId = sessionId;
    activeHostSecret = hostSecret || "";
    relayMode = activeHostSecret ? "v2" : "legacy";
    diagLog("INFO", "Session", `Registered host session=${sessionId} relayMode=${relayMode}`, true);
    hostApproved = false;
    hostApprovalPending = false;
    relayAuthenticated = false;
    intentionalDisconnect = false;
    useNativeMacCapture = false;
    hostCapture = null;

    const caps = window.__TAURI__?.core?.invoke
      ? await window.__TAURI__.core.invoke("platform_capabilities").catch(() => null)
      : null;

    if (caps?.os_name === "macos" && window.__TAURI__?.core?.invoke) {
      let perms = await window.__TAURI__.core.invoke("check_macos_permissions").catch(() => null);
      if (perms && (!perms.screen_recording || !perms.accessibility)) {
        perms = await window.__TAURI__.core.invoke("request_macos_permissions").catch(() => perms);
      }
      if (perms && !perms.screen_recording) {
        throw new Error(
          "Mac Screen Recording permission is required. Enable Gupt in System Settings -> Privacy & Security -> Screen Recording."
        );
      }
      if (perms && !perms.accessibility) {
        diagLog("WARN", "MacHost", "Accessibility permission not granted yet; remote mouse/keyboard control will be ignored until enabled.", true);
      }
      useNativeMacCapture = true;
      diagLog("INFO", "MacHost", "Using native macOS CoreGraphics screen capture", true);
    } else {
      hostCapture = await navigator.mediaDevices.getDisplayMedia({
        video: {
          cursor: "always",
          frameRate: { ideal: 60, max: 60 },
          width: { ideal: 2560, max: 3840 },
          height: { ideal: 1600, max: 2160 }
        },
        audio: false,
      });
      const track = hostCapture.getVideoTracks()[0];
      if (track) {
        track.onended = () => {
          statusMsg.textContent = "Screen sharing stopped.";
          hostApproved = false;
          stopHostStreaming();
        };
      }
      hostCanvas = typeof OffscreenCanvas !== "undefined"
        ? new OffscreenCanvas(1920, 1080)
        : document.createElement("canvas");
    }

    statusEl.textContent = `Session ID: ${sessionId}`;
    setKeepAwake(true);
    connectRelay("host", sessionId);
  } catch (err) {
    console.error("Host Error:", err);
    reportError("host-start", err);
    setTextIfChanged(statusEl, `Host Error: ${err.message}`);
  } finally {
    if (attemptGen === sessionAttemptGen) {
      hostRegisterInFlight = false;
    }
  }
}

let relayGeneration = 0;

function closeRelaySocket(reason = "replaced", deferCloseMs = 0) {
  if (!relay) return;
  const old = relay;
  relay = null;
  relayGeneration += 1;
  try {
    old._guptStale = true;
    if (deferCloseMs > 0) {
      setTimeout(() => {
        try { old.close(); } catch (e) { }
      }, deferCloseMs);
    } else {
      old.close();
    }
    diagLog("INFO", "Relay-WS", `Closed previous relay socket (reason=${reason}, gen=${relayGeneration})`);
  } catch (e) { }
}

function openRelay(role, session) {
  const base = relayMode === "v2" ? RELAY_BASE_V2 : RELAY_BASE_V1;
  diagWsConnectTotal += 1;
  const ws = new WebSocket(`${base}?role=${encodeURIComponent(role)}&session=${encodeURIComponent(session)}`);
  ws.binaryType = "arraybuffer";
  return ws;
}

function connectRelay(role, session) {
  if (reconnectTimer) {
    clearTimeout(reconnectTimer);
    reconnectTimer = null;
    diagLog("INFO", "Relay-WS", `Cancelled pending reconnect timer before connectRelay (session=${session})`);
  }
  relayAuthenticated = false;
  closeRelaySocket(`connect-${role}-${session}`);
  const gen = ++relayGeneration;
  const ws = openRelay(role, session);
  relay = ws;
  diagLog("INFO", "Relay-WS", `Created relay socket (role=${role}, session=${session}, gen=${gen})`);

  const isOwnedSocket = (evName) => {
    if (ws._guptStale || ws !== relay || gen !== relayGeneration || (activeSessionId && session !== activeSessionId)) {
      diagLog(
        "INFO",
        "Relay-WS",
        `Ignoring stale ${evName} event (role=${role}, socketSession=${session}, activeSession=${activeSessionId || "none"}, gen=${gen}/${relayGeneration})`
      );
      return false;
    }
    return true;
  };

  ws.addEventListener("open", () => {
    if (!isOwnedSocket("open")) return;
    diagLog("INFO", "Relay-WS", `WebSocket OPEN (role=${role}, mode=${relayMode}, session=${session}, gen=${gen})`, true);
    if (relayMode === "v2") {
      if (role === "host") {
        if (activeHostSecret) {
          diagWsAuthTotal += 1;
          ws.send(JSON.stringify({ type: "relay_auth", role: "host", sessionId: session, hostSecret: activeHostSecret }));
        }
        setTextIfChanged(statusEl, `Hosting. Session ID: ${session} (Authenticating...)`);
      } else {
        diagWsAuthTotal += 1;
        ws.send(JSON.stringify({ type: "relay_auth", role: "client", sessionId: session }));
        setTextIfChanged(streamStatus, "Authenticating with relay...");
      }
    } else {
      reconnectAttempts = 0;
      relayAuthenticated = true;
      if (role === "host") {
        statusEl.textContent = `Hosting. Session ID: ${session} — Waiting for controller...`;
      } else {
        ws.send(encodeConnectRequest(session, clientInstanceToken));
        streamStatus.textContent = "Waiting for host approval...";
      }
    }
  });

  ws.addEventListener("message", (event) => {
    if (!isOwnedSocket("message")) return;
    if (role === "client") handleClientMessage(event);
    else handleHostMessage(event);
  });
  ws.addEventListener("close", (ev) => {
    if (!isOwnedSocket("close")) return;
    diagLog("WARN", "Relay-WS", `WebSocket CLOSED (role=${role}, session=${session}, code=${ev?.code}, reason=${ev?.reason || ""})`, true);
    handleRelayClose(role, session, ws, gen, ev?.code, ev?.reason || "");
  });
  ws.addEventListener("error", () => {
    if (!isOwnedSocket("error")) return;
    diagLog("WARN", "Relay-WS", `WebSocket ERROR (role=${role}, session=${session})`, true);
  });
}

function computeReconnectDelayMs(attempt) {
  const base = Math.min(1000 * Math.pow(2, Math.max(0, attempt - 1)), 30000);
  const jitter = Math.round(base * (Math.random() * 0.25));
  return base + jitter;
}

function isPermanentRelayClose(role, closeCode, closeReason) {
  if (closeCode !== 1008) return false;
  // On V2 Cloud Run, a peer disconnect can close the Host socket with 1008 "Peer disconnected".
  // Keep the Host session alive so the client can reconnect without burning a new /register call.
  if (role === "host" && /peer disconnected/i.test(closeReason || "")) {
    return false;
  }
  return true;
}

function handleRelayClose(role, session, closedWs = null, closedGen = null, closeCode = 0, closeReason = "") {
  if (
    (closedWs && (closedWs._guptStale || closedWs !== relay)) ||
    (closedGen !== null && closedGen !== relayGeneration) ||
    (activeSessionId && session !== activeSessionId)
  ) {
    diagLog("INFO", "Relay-WS", `Ignoring stale handleRelayClose (role=${role}, socketSession=${session}, activeSession=${activeSessionId || "none"})`);
    return;
  }

  isSessionConnected = false;
  setAiSessionStatus(false, "disconnected");
  relayAuthenticated = false;

  const pcState = webrtcPc?.connectionState || "none";
  const webrtcConnected = !!(webrtcPc && pcState === "connected");
  if (webrtcConnected) {
    diagLog(
      "INFO",
      "WebRTC",
      `Preserving connected PeerConnection during temporary relay close (session=${session}, ctrlDc=${webrtcControlDc?.readyState || "none"}, videoDc=${webrtcVideoDc?.readyState || "none"})`,
      true
    );
    if (role === "client") {
      isSessionConnected = true;
      setAiSessionStatus(true, currentAiTransport());
    }
  } else if (webrtcPc) {
    cleanupWebRtcPeerConnection("relay-close-nonconnected");
  }

  if (intentionalDisconnect) {
    if (role === "host") {
      hostApproved = false;
      hostApprovalPending = false;
      approvedClientToken = "";
      pendingClientToken = "";
      if (hostApprovalModal) hostApprovalModal.hidden = true;
      stopHostStreaming();
    }
    if (role === "client") streamStatus.textContent = "Disconnected";
    return;
  }

  // Handle permanent 1008 rejections without retrying; allow Host recovery on "Peer disconnected"
  if (closeCode === 1008) {
    diagWsClose1008Total += 1;
    if (!isPermanentRelayClose(role, closeCode, closeReason)) {
      diagLog("INFO", "Relay-WS", `Transient host close (${closeCode}: ${closeReason}); keeping Host session=${session} alive for reconnect`, true);
      hostApproved = false;
      hostApprovalPending = false;
      approvedClientToken = "";
      pendingClientToken = "";
      if (hostApprovalModal) setHiddenIfChanged(hostApprovalModal, true);
      stopHostStreaming();
      setTextIfChanged(statusEl, `Controller disconnected. Waiting to reconnect (${session})...`);
    } else {
      diagLog("WARN", "Relay-WS", `Permanent relay close (${closeCode}: ${closeReason || "invalid/expired session"}); stopping reconnect retries`, true);
      if (webrtcPc) {
        cleanupWebRtcPeerConnection("relay-permanent-close");
      }
      if (role === "host") {
        hostApproved = false;
        hostApprovalPending = false;
        approvedClientToken = "";
        pendingClientToken = "";
        if (hostApprovalModal) setHiddenIfChanged(hostApprovalModal, true);
        stopHostStreaming();
        setTextIfChanged(statusEl, `Session expired or rejected (${closeReason || "1008"}). Start Host again for a new session.`);
      } else {
        setTextIfChanged(streamStatus, `Session expired or rejected (${closeReason || "1008"}).`);
        setTextIfChanged(statusEl, "Session expired or invalid. Enter a new Session ID.");
      }
      return;
    }
  }

  if (reconnectTimer) {
    clearTimeout(reconnectTimer);
    reconnectTimer = null;
  }
  reconnectAttempts += 1;
  diagReconnectTotal += 1;
  // Session persistence: exponential backoff with jitter (1s -> 30s cap + 0-25% jitter)
  const delay = computeReconnectDelayMs(reconnectAttempts);
  if (role === "host") {
    setTextIfChanged(statusEl, `Relay connection lost. Reconnecting in ${Math.round(delay / 1000)}s (attempt ${reconnectAttempts})...`);
  } else {
    setTextIfChanged(streamStatus, `Connection lost. Reconnecting (attempt ${reconnectAttempts})...`);
  }
  diagLog("INFO", "Relay-WS", `Scheduling reconnect timer (role=${role}, session=${session}, attempt=${reconnectAttempts}, delayMs=${delay})`);
  reconnectTimer = setTimeout(() => {
    reconnectTimer = null;
    if (intentionalDisconnect || (activeSessionId && session !== activeSessionId)) {
      diagLog("INFO", "Relay-WS", `Skipped stale reconnect timer execution (session=${session}, activeSession=${activeSessionId || "none"})`);
      return;
    }
    connectRelay(role, session);
  }, delay);
}

let pendingFrames = [];
let isRendering = false;

async function processFrames() {
  if (isRendering) return;
  isRendering = true;

  try {
    let frameCount = 0;
    while (pendingFrames.length > 0) {
      const payload = pendingFrames.shift();
      try {
        await renderFrame(payload);
      } catch (err) {
        console.error("Frame render error:", err);
        reportError("client-render-frame", err);
      }

      frameCount++;
      if (frameCount % 5 === 0) {
        await new Promise(r => setTimeout(r, 0)); // Batch yield to eliminate scroll latency
      }
    }
  } finally {
    isRendering = false;
  }
}

function handleIncomingFramePayload(payload) {
  isSessionConnected = true;
  if (streamStatus.textContent !== "Connected" && !streamStatus.textContent.startsWith("Connected (")) {
    streamStatus.textContent = "Connected";
  }
  lastFrameReceivedAt = Date.now();
  if (freezeBanner && !freezeBanner.hidden) freezeBanner.hidden = true;

  // Extract frame number immediately and ACK back to host with zero queue delay
  if (payload.byteLength >= 4) {
    const frameNumber = new DataView(payload.buffer, payload.byteOffset, 4).getUint32(0, true);
    sendControlPacket("ack", encodeFrameAck(frameNumber));
  }

  // Preserve strict FIFO frame sequence with bounded queue to prevent latency buildup
  diagRecvFrames += 1;
  diagTotalBytes += payload.byteLength;
  if (payload.byteLength > diagMaxBytes) diagMaxBytes = payload.byteLength;
  if (pendingFrames.length >= MAX_PENDING_FRAMES) {
    diagDroppedFrames += pendingFrames.length;
    pendingFrames.length = 0;
  }
  pendingFrames.push(payload);
  processFrames().catch(err => console.error("Render loop error:", err));
}

function handleClientMessage(event) {
  if (typeof event.data === "string") {
    try {
      const parsed = JSON.parse(event.data);
      if (parsed.type === "relay_auth_ok") {
        relayAuthenticated = true;
        reconnectAttempts = 0;
        relay?.send(encodeConnectRequest(activeSessionId, clientInstanceToken));
        streamStatus.textContent = "Waiting for host approval...";
      } else if (parsed.type === "error") {
        streamStatus.textContent = parsed.message || "Connection Error";
        statusEl.textContent = parsed.message || "Connection Error";
        clearCanvas(`Error: ${parsed.message || "Connection failed"}`);
      }
    } catch (e) { }
    return;
  }
  for (const msg of decodeMessages(event.data)) {
    if (msg.type === MessageType.ConnectResponse) {
      const accepted = !!msg.payload[0];
      if (!accepted && isSessionConnected) {
        diagLog("WARN", "Session", "Ignoring late ConnectResponse(false) on active session");
        continue;
      }
      isSessionConnected = accepted;
      setAiSessionStatus(accepted, accepted ? currentAiTransport() : "disconnected");
      streamStatus.textContent = accepted ? "Connected" : "Access Denied";
      if (!accepted) {
        statusEl.textContent = "Host denied connection or session is busy.";
        clearCanvas("Connection denied by host.");
        cleanupWebRtcPeerConnection("connect-denied");
        setTimeout(() => disconnect("connect-denied"), 2000);
      } else {
        lastFrameReceivedAt = Date.now();
        if (freezeBanner) freezeBanner.hidden = true;
        if (!webrtcPc || webrtcPc.connectionState === "closed" || webrtcPc.connectionState === "failed" || webrtcPc.connectionState === "disconnected") {
          if (webrtcPc && webrtcPc.connectionState === "disconnected") {
            cleanupWebRtcPeerConnection("client-reconnect-disconnected");
          }
          initWebRtcPeerConnection("controller", activeSessionId, false).catch((err) =>
            console.error("[WebRTC] Client init error:", err)
          );
        }
      }
    } else if (
      msg.type === MessageType.WebRtcOffer ||
      msg.type === MessageType.WebRtcAnswer ||
      msg.type === MessageType.WebRtcCandidate
    ) {
      if (!isSessionConnected) continue;
      handleWebRtcSignaling(msg.type, msg.payload, "controller", "host", activeSessionId).catch((err) =>
        console.error("[WebRTC] Client signaling error:", err)
      );
    } else if (msg.type === MessageType.FrameData) {
      handleIncomingFramePayload(msg.payload);
    } else if (msg.type === MessageType.Heartbeat) {
      continue;
    } else if (msg.type === MessageType.Disconnect) {
      disconnect("Host disconnected the session.");
    } else if (msg.type === MessageType.ClipboardText) {
      receiveClipboardText(msg.payload);
    } else if (msg.type === MessageType.AudioData) {
      handleIncomingAudioData(msg.payload);
    }
  }
}

let isInjectingMouse = false;
let pendingMouseMove = null;

function processMouseInjection(mouseData) {
  // Discard moves or coalesce if an IPC call is already in flight
  if (mouseData.button !== 255 || mouseData.wheelDelta !== 0) {
    window.__TAURI__.core.invoke("inject_mouse", mouseData).catch((err) => {
      console.error("Mouse click injection error:", err);
    });
    return;
  }

  if (isInjectingMouse) {
    pendingMouseMove = mouseData;
    return;
  }

  isInjectingMouse = true;
  window.__TAURI__.core.invoke("inject_mouse", mouseData)
    .catch((err) => console.error(err))
    .finally(() => {
      isInjectingMouse = false;
      if (pendingMouseMove) {
        const next = pendingMouseMove;
        pendingMouseMove = null;
        processMouseInjection(next);
      }
    });
}

function resolveHostApproval(approved) {
  hostApprovalPending = false;
  if (hostApprovalModal) hostApprovalModal.hidden = true;
  if (approved) {
    hostApproved = true;
    approvedClientToken = pendingClientToken;
    pendingClientToken = "";
    isSessionConnected = true;
    setAiSessionStatus(true, currentAiTransport());
    forceNextFrame = true;
    relay?.send(encodeConnectResponse(true, "OK"));
    statusMsg.textContent = `Client connected. Streaming active.`;
    if (useNativeMacCapture) {
      setHostBackgroundMode(true);
    }
    if (!hostActive && (useNativeMacCapture || hostCapture)) {
      startHostStreaming();
    }
    initWebRtcPeerConnection("host", activeSessionId, true).catch((err) =>
      console.error("[WebRTC] Host init error:", err)
    );
  } else {
    hostApproved = false;
    approvedClientToken = "";
    pendingClientToken = "";
    isSessionConnected = false;
    setAiSessionStatus(false, "disconnected");
    hostActive = false;
    setHostBackgroundMode(false);
    window.__TAURI__?.core?.invoke("reset_modifiers").catch(() => { });
    cleanupWebRtcPeerConnection("host-rejected");
    relay?.send(encodeConnectResponse(false, "Rejected by host"));
    statusMsg.textContent = `Connection rejected. Session ID: ${activeSessionId}`;
  }
}

approveHostBtn?.addEventListener("click", () => resolveHostApproval(true));
rejectHostBtn?.addEventListener("click", () => resolveHostApproval(false));

function injectHostMousePayload(payload) {
  if (!window.__TAURI__ || !window.__TAURI__.core || payload.byteLength < 14) return;
  const view = new DataView(payload.buffer, payload.byteOffset, payload.byteLength);
  const x = view.getFloat32(0, true);
  const y = view.getFloat32(4, true);
  const button = view.getUint8(8);
  const isDown = view.getUint8(9) !== 0;
  const wheelDelta = view.getInt32(10, true);
  processMouseInjection({
    x,
    y,
    button,
    is_down: isDown,
    isDown,
    wheel_delta: wheelDelta,
    wheelDelta,
  });
}

function injectHostKeyboardPayload(payload) {
  if (!window.__TAURI__ || !window.__TAURI__.core || payload.byteLength < 3) return;
  const view = new DataView(payload.buffer, payload.byteOffset, payload.byteLength);
  const keycode = view.getUint16(0, true);
  const isDown = view.getUint8(2) !== 0;
  window.__TAURI__.core.invoke("inject_keyboard", {
    keycode,
    is_down: isDown,
    isDown,
  }).catch((err) => {
    console.error(err);
    reportError("host-inject-keyboard", err);
  });
}

function handleHostPeerDisconnect() {
  hostApproved = false;
  hostApprovalPending = false;
  approvedClientToken = "";
  pendingClientToken = "";
  isSessionConnected = false;
  setAiSessionStatus(false, "disconnected");
  hostActive = false;
  window.__TAURI__?.core?.invoke("reset_modifiers").catch(() => { });
  cleanupWebRtcPeerConnection("host-peer-disconnect");
  setHostBackgroundMode(false);
  if (hostApprovalModal) hostApprovalModal.hidden = true;
  statusMsg.textContent = `Controller disconnected. Session ID: ${activeSessionId}`;
}

function handleHostMessage(event) {
  if (typeof event.data === "string") {
    try {
      const parsed = JSON.parse(event.data);
      if (parsed.type === "relay_auth_ok") {
        relayAuthenticated = true;
        reconnectAttempts = 0;
        statusMsg.textContent = `Hosting. Session ID: ${activeSessionId} — Waiting for controller...`;
      }
    } catch (e) { }
    return;
  }
  for (const msg of decodeMessages(event.data)) {
    if (msg.type === MessageType.ConnectRequest) {
      const reqToken = extractConnectToken(msg.payload);
      if (hostApproved) {
        if (reqToken && approvedClientToken && reqToken === approvedClientToken) {
          forceNextFrame = true;
          relay?.send(encodeConnectResponse(true, "OK"));
          if (!hostActive && (useNativeMacCapture || hostCapture)) {
            startHostStreaming();
          }
          if (!webrtcPc || webrtcPc.connectionState === "closed" || webrtcPc.connectionState === "failed" || webrtcPc.connectionState === "disconnected") {
            if (webrtcPc && webrtcPc.connectionState === "disconnected") {
              cleanupWebRtcPeerConnection("host-reconnect-disconnected");
            }
            initWebRtcPeerConnection("host", activeSessionId, true).catch((err) =>
              console.error("[WebRTC] Host reconnect init error:", err)
            );
          }
          continue;
        }
        if (webrtcPc && webrtcPc.connectionState === "connected") {
          relay?.send(encodeConnectResponse(false, "Session already active"));
          continue;
        }
        // Previous controller disappeared without delivering Disconnect -> reset cleanly for new approval
        hostApproved = false;
        hostActive = false;
        approvedClientToken = "";
        cleanupWebRtcPeerConnection("host-stale-session-reset");
      }
      if (hostApprovalPending) {
        if (reqToken && pendingClientToken && reqToken === pendingClientToken) {
          continue; // Retry from same controller while dialog is open
        }
        relay?.send(encodeConnectResponse(false, "Approval already pending"));
        continue;
      }
      pendingClientToken = reqToken;
      hostApprovalPending = true;
      if (hostApprovalModal) {
        hostApprovalModal.hidden = false;
      } else {
        resolveHostApproval(false);
      }
    } else if (msg.type === MessageType.Disconnect) {
      handleHostPeerDisconnect();
    } else if (!hostApproved) {
      // Strict authorization gate: reject MouseEvent, KeyboardEvent, ClipboardText before approval or after disconnect
      continue;
    } else if (msg.type === MessageType.RefreshRequest) {
      forceNextFrame = true;
    } else if (msg.type === MessageType.FrameAck) {
      diagCtrlRelayRecv += 1;
      noteFrameAck(msg.payload);
    } else if (msg.type === MessageType.Heartbeat) {
      continue;
    } else if (
      msg.type === MessageType.WebRtcOffer ||
      msg.type === MessageType.WebRtcAnswer ||
      msg.type === MessageType.WebRtcCandidate
    ) {
      handleWebRtcSignaling(msg.type, msg.payload, "host", "controller", activeSessionId).catch((err) =>
        console.error("[WebRTC] Host signaling error:", err)
      );
    } else if (msg.type === MessageType.MouseEvent) {
      diagCtrlRelayRecv += 1;
      injectHostMousePayload(msg.payload);
    } else if (msg.type === MessageType.KeyboardEvent) {
      diagCtrlRelayRecv += 1;
      injectHostKeyboardPayload(msg.payload);
    } else if (msg.type === MessageType.ClipboardText) {
      receiveClipboardText(msg.payload);
    } else if (msg.type === MessageType.RecordingState) {
      const notice = decodeRecordingState(msg.payload);
      if (notice) setHostRecordingNotice(notice.recording);
    }
  }
}

let metricsFrameCount = 0;
let metricsLastTime = performance.now();
let metricsBytes = 0;
let metricsFps = 0;
let metricsLatency = 0;
let metricsBitrate = "0.0";

function updateMetricsDisplay() {
  if (viewer.hidden || !streamStatus || !isSessionConnected) return;
  const latencyStr = metricsLatency > 0 && metricsLatency < 5000 ? `${metricsLatency}ms` : "<35ms";
  setTextIfChanged(streamStatus, `Connected (${metricsFps} FPS • ${latencyStr} • ${metricsBitrate} Mbps)`);
}

function resizeCanvas() {
  const fit = viewMode === "stretch" ? "fill" : (viewMode === "cover" ? "cover" : "contain");
  if (canvas.style.objectFit !== fit) {
    canvas.style.objectFit = fit;
  }
}

async function renderFrame(payload) {
  if (viewer.hidden || !isSessionConnected) return;
  try {
    const frame = decodeFrame(payload);
    if (!frame) return;

    metricsBytes += payload.byteLength;
    metricsFrameCount += 1;
    if (frame.timestampMs > 0) {
      const now = Date.now();
      if (now >= frame.timestampMs && now - frame.timestampMs < 10000) {
        metricsLatency = Math.round(now - frame.timestampMs);
      }
    }

    const decT0 = performance.now();
    const blob = new Blob([frame.jpeg], { type: "image/jpeg" });
    const bitmap = await createImageBitmap(blob);
    const decMs = performance.now() - decT0;
    diagTotalDecodeMs += decMs;

    if (viewer.hidden || !isSessionConnected) {
      bitmap.close();
      return;
    }

    const rendT0 = performance.now();
    // Resize ONLY after decoding so canvas.width/height reset and drawImage happen
    // in the same synchronous turn — prevents blank/black flash frames on ABR shifts.
    if (frame.totalWidth !== remoteWidth || frame.totalHeight !== remoteHeight) {
      const prevRes = remoteWidth && remoteHeight ? `${remoteWidth}x${remoteHeight}` : "none";
      remoteWidth = frame.totalWidth;
      remoteHeight = frame.totalHeight;
      canvas.width = remoteWidth;
      canvas.height = remoteHeight;
      ctx.imageSmoothingEnabled = true;
      ctx.imageSmoothingQuality = "high";
      resizeCanvas();
      diagLog("INFO", "VIDEO", `Remote frame resolution changed: ${prevRes} -> ${remoteWidth}x${remoteHeight}`);
    }

    // Blit frame directly onto canvas in one synchronous step with zero blank gap
    ctx.drawImage(
      bitmap,
      frame.targetX,
      frame.targetY,
      frame.updateWidth,
      frame.updateHeight
    );
    bitmap.close();
    diagTotalRenderMs += performance.now() - rendT0;
    diagRenderedFrames += 1;
    if (aiPanelEnabled || recEnabled || recActive) {
      maybePushAiFrameSnapshot(frame.jpeg, frame.totalWidth, frame.totalHeight);
    }
    if (recEnabled && !recActive) {
      maybeStartSessionRecording();
    }
  } catch (err) {
    console.error("RENDER ERROR:", err);
    throw err;
  }
}

function sendInput(bytes) {
  if (relayAuthenticated && relay?.readyState === WebSocket.OPEN) relay.send(bytes);
}

function sendControlPacket(kind, bytes) {
  const pcReady = !webrtcPc || (webrtcPc.connectionState !== "disconnected" && webrtcPc.connectionState !== "failed" && webrtcPc.connectionState !== "closed");
  if (pcReady && webrtcControlDc && webrtcControlDc.readyState === "open") {
    try {
      webrtcControlDc.send(bytes);
      diagCtrlWebRtcSent += 1;
      if (kind === "mouse") diagMouseWebRtcSent += 1;
      else if (kind === "keyboard") diagKbdWebRtcSent += 1;
      else if (kind === "ack") diagAckWebRtcSent += 1;
      return true;
    } catch (err) {
      diagCtrlSendFail += 1;
      diagLog("WARN", "WebRTC", `gupt-control send failed (${kind}), falling back to relay: ${err?.message || err}`);
    }
  }
  if (relayAuthenticated && relay?.readyState === WebSocket.OPEN) {
    try {
      relay.send(bytes);
      diagCtrlRelaySent += 1;
      if (kind === "mouse") diagMouseRelaySent += 1;
      else if (kind === "keyboard") diagKbdRelaySent += 1;
      else if (kind === "ack") diagAckRelaySent += 1;
      return true;
    } catch (err) {
      diagCtrlSendFail += 1;
      return false;
    }
  }
  diagCtrlSendFail += 1;
  return false;
}

let lastMouseTime = 0;
canvas.addEventListener("mousemove", (event) => {
  if (aiSplitterDragging || isAiPanelFocused()) return;
  const now = performance.now();
  const minMouseMs = webrtcControlDc?.readyState === "open" ? 8 : 16;
  if (now - lastMouseTime < minMouseMs) return;
  lastMouseTime = now;
  const pos = normalizedPosition(event);
  if (pos) sendControlPacket("mouse", encodeMouseMove(pos.x, pos.y));
});

window.addEventListener("contextmenu", (event) => {
  if (!viewer.hidden && !isTargetInsideAiPanel(event.target)) {
    event.preventDefault();
    event.stopPropagation();
  }
}, { capture: true });

canvas.addEventListener("contextmenu", (event) => {
  event.preventDefault();
  event.stopPropagation();
});

canvas.addEventListener("mousedown", (event) => {
  event.preventDefault();
  event.stopPropagation();
  aiPanelFocused = false;
  if (document.activeElement && isTargetInsideAiPanel(document.activeElement)) {
    document.activeElement.blur?.();
  }
  const pos = normalizedPosition(event);
  if (pos) {
    const buttonId = event.button === 2 ? 1 : (event.button === 1 ? 2 : 0);
    pressedRemoteButtons.add(buttonId);
    sendControlPacket("mouse", encodeMouseButton(pos.x, pos.y, buttonId, true));
  }
});

canvas.addEventListener("mouseup", (event) => {
  event.preventDefault();
  event.stopPropagation();
  const pos = normalizedPosition(event);
  if (pos) {
    const buttonId = event.button === 2 ? 1 : (event.button === 1 ? 2 : 0);
    pressedRemoteButtons.delete(buttonId);
    sendControlPacket("mouse", encodeMouseButton(pos.x, pos.y, buttonId, false));
  }
});

let lastWheelTime = 0;
canvas.addEventListener("wheel", (event) => {
  if (aiSplitterDragging || isAiPanelFocused()) return;
  const now = Date.now();
  if (now - lastWheelTime < 16) return;
  lastWheelTime = now;
  const pos = normalizedPosition(event);
  if (pos) sendControlPacket("mouse", encodeMouseWheel(pos.x, pos.y, -Math.trunc(event.deltaY)));
  event.preventDefault();
}, { passive: false });

window.addEventListener("keydown", (event) => {
  if (viewer.hidden) return;
  const tag = document.activeElement?.tagName;
  if (tag === "INPUT" || tag === "SELECT" || tag === "TEXTAREA" || isAiPanelFocused()) return;

  const keycode = event.keyCode || event.which;
  pressedRemoteKeys.add(keycode);
  sendControlPacket("keyboard", encodeKeyboard(keycode, true));
  event.preventDefault();
});

window.addEventListener("keyup", (event) => {
  if (viewer.hidden) return;
  const tag = document.activeElement?.tagName;
  if (tag === "INPUT" || tag === "SELECT" || tag === "TEXTAREA" || isAiPanelFocused()) return;

  const keycode = event.keyCode || event.which;
  pressedRemoteKeys.delete(keycode);
  sendControlPacket("keyboard", encodeKeyboard(keycode, false));
  event.preventDefault();
});

window.addEventListener("blur", () => {
  if (viewer.hidden || !isSessionConnected) return;
  releasePressedRemoteInputs();
  [16, 17, 18, 91, 93].forEach((vk) => {
    sendControlPacket("keyboard", encodeKeyboard(vk, false));
  });
});

function normalizedPosition(event) {
  if (!remoteWidth || !remoteHeight) return null;
  const rect = canvas.getBoundingClientRect();
  if (!rect.width || !rect.height) return null;

  if (viewMode === "stretch") {
    const x = (event.clientX - rect.left) / rect.width;
    const y = (event.clientY - rect.top) / rect.height;
    if (x < 0 || x > 1 || y < 0 || y > 1) return null;
    return { x, y };
  }

  const aspectContent = remoteWidth / remoteHeight;
  const aspectElem = rect.width / rect.height;

  let renderedW = rect.width;
  let renderedH = rect.height;
  let offsetX = 0;
  let offsetY = 0;

  if (viewMode === "cover") {
    if (aspectElem > aspectContent) {
      renderedW = rect.width;
      renderedH = rect.width / aspectContent;
      offsetY = (rect.height - renderedH) / 2;
    } else {
      renderedH = rect.height;
      renderedW = rect.height * aspectContent;
      offsetX = (rect.width - renderedW) / 2;
    }
  } else {
    // "contain" (Fit Screen)
    if (aspectElem > aspectContent) {
      renderedH = rect.height;
      renderedW = rect.height * aspectContent;
      offsetX = (rect.width - renderedW) / 2;
    } else {
      renderedW = rect.width;
      renderedH = rect.width / aspectContent;
      offsetY = (rect.height - renderedH) / 2;
    }
  }

  const clickX = event.clientX - rect.left - offsetX;
  const clickY = event.clientY - rect.top - offsetY;

  const x = clickX / renderedW;
  const y = clickY / renderedH;

  if (x < 0 || x > 1 || y < 0 || y > 1) return null;
  return { x, y };
}

function showViewer() {
  launcher.hidden = true;
  viewer.hidden = false;
  if (aiPanelEnabled) {
    syncAiPanelLayout();
    setAiSessionStatus(true, currentAiTransport());
  }
  resizeCanvas();
}

function disconnect(reason = "") {
  diagLog("INFO", "Session", `Disconnecting session=${activeSessionId || "none"} reason="${reason || "user"}"`, true);
  intentionalDisconnect = true;
  isSessionConnected = false;
  hostApproved = false;
  hostApprovalPending = false;
  approvedClientToken = "";
  pendingClientToken = "";
  relayAuthenticated = false;
  if (hostApprovalModal) hostApprovalModal.hidden = true;
  if (reconnectTimer) {
    clearTimeout(reconnectTimer);
    reconnectTimer = null;
  }
  reconnectAttempts = 0;

  // 1. Notify host/peer that we are intentionally disconnecting
  const discPkt = encodeMessage(MessageType.Disconnect);
  let sentDisconnect = false;
  if (webrtcControlDc && webrtcControlDc.readyState === "open") {
    try {
      webrtcControlDc.send(discPkt);
      sentDisconnect = true;
    } catch (e) { }
  }
  if (relay?.readyState === WebSocket.OPEN) {
    try {
      relay.send(discPkt);
      sentDisconnect = true;
    } catch (e) {
      console.warn("Failed to send disconnect packet:", e);
    }
  }

  // 2. Stop host streaming, release keep-awake, restore window & cleanup WebRTC if active
  stopHostStreaming();
  setKeepAwake(false);
  setHostBackgroundMode(false);
  cleanupWebRtcPeerConnection(`disconnect:${reason || "user"}`);

  // 3. Cleanly terminate WebSocket relay (briefly defer close so Disconnect frame flushes)
  closeRelaySocket(`disconnect:${reason || "user"}`, sentDisconnect ? 80 : 0);

  if (isAppFullscreen) {
    setAppFullscreen(false);
  }

  // 4. Reset session state (keep last Session ID in input for easy 1-click reconnect)
  if (activeSessionId) {
    lastKnownSessionId = activeSessionId;
    sessionInput.value = activeSessionId;
  }
  activeSessionId = "";
  activeHostSecret = "";
  lastFrameReceivedAt = 0;
  pendingFrames = [];
  metricsFrameCount = 0;
  metricsBytes = 0;

  // 5. Completely wipe canvas so previous system's screen never leaks
  clearCanvas();
  releasePressedRemoteInputs();
  stopSessionRecording(true);
  setHostRecordingNotice(false);
  stopRemoteAudio();
  if (aiPanelEnabled) {
    setAiSessionStatus(false, "disconnected");
  }

  // 6. Close sidebar & hide freeze alerts
  if (sidebar) sidebar.classList.remove("open");
  if (freezeBanner) freezeBanner.hidden = true;
  streamStatus.textContent = reason || "Disconnected";
  statusEl.textContent = reason || "Ready to connect. Enter a new session ID.";

  // 7. Return to launcher view
  viewer.hidden = true;
  launcher.hidden = false;
}

let hostActive = false;
let forceNextFrame = true;
let currentQuality = JPEG_QUALITY;

let webrtcVideoFrameId = 0;
let abrScore = 1.0;
let currentAbrTier = "high";
let lastAbrTierShiftAt = 0;
let lastAckedFrameSeq = 0;
let smoothedRttMs = 35;
const sentFrameTimes = new Map();

function noteSentFrame(seq) {
  sentFrameTimes.set(seq, performance.now());
  if (sentFrameTimes.size > 40) {
    const oldest = sentFrameTimes.keys().next().value;
    if (oldest !== undefined) sentFrameTimes.delete(oldest);
  }
}

function noteFrameAck(payload) {
  if (!payload || payload.byteLength < 4) return;
  const ackSeq = new DataView(payload.buffer, payload.byteOffset, 4).getUint32(0, true);
  if (ackSeq > lastAckedFrameSeq) {
    lastAckedFrameSeq = ackSeq;
  }
  const sentAt = sentFrameTimes.get(ackSeq);
  if (sentAt !== undefined) {
    const sampleRtt = Math.max(2, Math.min(2000, performance.now() - sentAt));
    smoothedRttMs = smoothedRttMs * 0.75 + sampleRtt * 0.25;
    sentFrameTimes.delete(ackSeq);
  }
}

function getAdaptiveProfile(usingWebRtc, txBuffered) {
  const inFlight = Math.max(0, hostFrameSeq - lastAckedFrameSeq);
  const now = performance.now();

  // Relay path stays conservative to stay within Cloud Run's 128KB video drop limit.
  if (!usingWebRtc) {
    if (txBuffered > 96_000 || inFlight >= 5 || smoothedRttMs > 240) {
      abrScore = Math.max(0.0, abrScore - 0.14);
    } else if (txBuffered > 48_000 || inFlight >= 3 || smoothedRttMs > 160) {
      abrScore = Math.max(0.0, abrScore - 0.05);
    } else if (txBuffered < 24_000 && inFlight <= 2 && smoothedRttMs < 130) {
      abrScore = Math.min(0.60, abrScore + 0.04);
    } else {
      abrScore = Math.min(0.60, abrScore);
    }
    const desired = abrScore >= 0.35 ? "relay-mid" : "relay-low";
    const dwellMs = desired === "relay-mid" ? 4000 : 2500;
    if (desired !== currentAbrTier && now - lastAbrTierShiftAt >= dwellMs) {
      diagLog("INFO", "ABR", `Tier ${currentAbrTier} -> ${desired} (relay, score=${abrScore.toFixed(2)}, buf=${txBuffered}, inFlight=${inFlight}, rtt=${Math.round(smoothedRttMs)}ms)`);
      currentAbrTier = desired;
      lastAbrTierShiftAt = now;
    }
    return currentAbrTier === "relay-mid"
      ? { maxDim: 1280, quality: 0.72, intervalMs: 24 }
      : { maxDim: 1080, quality: 0.64, intervalMs: 28 };
  }

  // P2P WebRTC path: thresholds are sized for multi-chunk crisp JPEG frames (~150-240KB)
  // so a single sharp frame does not self-throttle the stream down to blurry 51KB JPEGs.
  if (txBuffered > 320_000 || inFlight >= 6 || smoothedRttMs > 220) {
    abrScore = Math.max(0.0, abrScore - 0.14);
  } else if (txBuffered > 192_000 || inFlight >= 4 || smoothedRttMs > 140) {
    abrScore = Math.max(0.0, abrScore - 0.05);
  } else if (txBuffered < 128_000 && inFlight <= 3 && smoothedRttMs < 110) {
    abrScore = Math.min(1.0, abrScore + 0.05);
  }

  const desired = abrScore >= 0.65 ? "high" : (abrScore >= 0.30 ? "mid" : "low");
  const tierRank = { low: 0, mid: 1, high: 2 };
  const isUpgrade = (tierRank[desired] ?? 0) > (tierRank[currentAbrTier] ?? -1);
  const dwellMs = isUpgrade ? 4000 : 2500;
  if (desired !== currentAbrTier && (lastAbrTierShiftAt === 0 || now - lastAbrTierShiftAt >= dwellMs || !(currentAbrTier in tierRank))) {
    diagLog("INFO", "ABR", `Tier ${currentAbrTier} -> ${desired} (webrtc, score=${abrScore.toFixed(2)}, buf=${txBuffered}, inFlight=${inFlight}, rtt=${Math.round(smoothedRttMs)}ms)`);
    currentAbrTier = desired;
    lastAbrTierShiftAt = now;
  }

  if (currentAbrTier === "high") {
    return { maxDim: 1920, quality: 0.84, intervalMs: 18 };
  }
  if (currentAbrTier === "mid") {
    return { maxDim: 1440, quality: 0.78, intervalMs: 20 };
  }
  return { maxDim: 1280, quality: 0.70, intervalMs: 24 };
}

function getWebRtcVideoChunkLimit() {
  const maxMsgSize = webrtcPc?.sctp?.maxMessageSize || 65536;
  return Math.max(16_384, Math.min(maxMsgSize, 65_536) - 64);
}

function canSendVideoViaWebRtc(byteLen) {
  if (!isWebRtcTransportHealthy()) return false;
  if (!webrtcVideoDc || webrtcVideoDc.readyState !== "open") return false;
  if (webrtcVideoDc.bufferedAmount >= 384_000) return false;
  const maxPayloadPerChunk = getWebRtcVideoChunkLimit() - 5;
  return Math.ceil(byteLen / maxPayloadPerChunk) <= 255;
}

function sendVideoFrame(frameBytes) {
  if (canSendVideoViaWebRtc(frameBytes.byteLength)) {
    try {
      const maxSingle = getWebRtcVideoChunkLimit();
      if (frameBytes.byteLength <= maxSingle) {
        webrtcVideoDc.send(frameBytes);
        return true;
      }
      const chunkPayloadSize = maxSingle - 5;
      const chunkCount = Math.ceil(frameBytes.byteLength / chunkPayloadSize);
      const frameId = (webrtcVideoFrameId = (webrtcVideoFrameId + 1) & 0xFFFF);
      for (let i = 0; i < chunkCount; i += 1) {
        const start = i * chunkPayloadSize;
        const end = Math.min(frameBytes.byteLength, start + chunkPayloadSize);
        const pkt = new Uint8Array(5 + (end - start));
        const hdr = new DataView(pkt.buffer);
        hdr.setUint8(0, VIDEO_CHUNK_MAGIC);
        hdr.setUint16(1, frameId, true);
        hdr.setUint8(3, i);
        hdr.setUint8(4, chunkCount);
        pkt.set(frameBytes.subarray(start, end), 5);
        webrtcVideoDc.send(pkt);
      }
      return true;
    } catch (err) {
      diagLog("WARN", "WebRTC", `gupt-video send failed (${frameBytes.byteLength}B), falling back to relay: ${err?.message || err}`);
    }
  }
  if (relay && relayAuthenticated && relay.readyState === WebSocket.OPEN && relay.bufferedAmount <= MAX_RELAY_BUFFER_BYTES) {
    relay.send(frameBytes);
    return true;
  }
  return false;
}

async function hostLoop(video, hostCtx) {
  let isEncoding = false;

  const processFrame = async () => {
    if (!hostActive || !hostApproved) return;

    if (isEncoding) {
      scheduleNext();
      return;
    }

    if (!relay || relay.readyState !== WebSocket.OPEN || !video.videoWidth || !video.videoHeight) {
      scheduleNext();
      return;
    }

    // Adaptive Streaming: Skip encoding entirely if network is completely jammed
    if (relay.bufferedAmount > MAX_RELAY_BUFFER_BYTES) {
      scheduleNext();
      return;
    }

    // Quality adaptation
    if (relay.bufferedAmount > 32_000) {
      currentQuality = 0.65;
    } else {
      currentQuality = JPEG_QUALITY; // 0.76 - Crisp text clarity
    }

    isEncoding = true;
    try {
      const maxDim = 1920;
      let targetWidth = video.videoWidth * streamScale;
      let targetHeight = video.videoHeight * streamScale;
      if (targetWidth > maxDim || targetHeight > maxDim) {
        const factor = Math.min(maxDim / targetWidth, maxDim / targetHeight);
        targetWidth = Math.round(targetWidth * factor);
        targetHeight = Math.round(targetHeight * factor);
      } else {
        targetWidth = Math.max(1, Math.round(targetWidth));
        targetHeight = Math.max(1, Math.round(targetHeight));
      }
      if (hostCanvas.width !== targetWidth || hostCanvas.height !== targetHeight) {
        hostCanvas.width = targetWidth;
        hostCanvas.height = targetHeight;
      }
      hostCtx.drawImage(video, 0, 0, targetWidth, targetHeight);

      let blob;
      if (hostCanvas.convertToBlob) {
        blob = await hostCanvas.convertToBlob({ type: "image/jpeg", quality: currentQuality });
      } else {
        blob = await new Promise((resolve) => hostCanvas.toBlob(resolve, "image/jpeg", currentQuality));
      }

      if (blob && hostActive) {
        const jpeg = new Uint8Array(await blob.arrayBuffer());
        sendVideoFrame(encodeBrowserFrame(targetWidth, targetHeight, jpeg));
      }
    } catch (e) {
      console.error("Host encode error:", e);
      reportError("host-encode-frame", e);
    } finally {
      isEncoding = false;
      scheduleNext();
    }
  };

  const scheduleNext = () => {
    if (!hostActive) return;
    setTimeout(processFrame, FRAME_INTERVAL_MS);
  };

  scheduleNext();
}

let hostVideo = null;

async function nativeMacHostLoop() {
  let nextDelayMs = 0;

  while (hostActive && hostApproved && useNativeMacCapture) {
    const videoDcOpen = isWebRtcTransportHealthy() && !!(webrtcVideoDc && webrtcVideoDc.readyState === "open");
    const relayReady = !!(relay && relayAuthenticated && relay.readyState === WebSocket.OPEN);
    if (!videoDcOpen && !relayReady) {
      await new Promise((r) => setTimeout(r, 30));
      nextDelayMs = 0;
      continue;
    }

    const txBuffered = videoDcOpen ? webrtcVideoDc.bufferedAmount : relay.bufferedAmount;
    const pauseThreshold = videoDcOpen ? 384_000 : 160_000;
    if (txBuffered > pauseThreshold) {
      abrScore = Math.max(0.0, abrScore - 0.12);
      await new Promise((r) => setTimeout(r, 20));
      nextDelayMs = 0;
      continue;
    }

    const profile = getAdaptiveProfile(videoDcOpen, txBuffered);
    currentQuality = profile.quality;
    const capT0 = performance.now();
    try {
      const rawCap = await window.__TAURI__.core.invoke("capture_screen_jpeg", {
        scale: streamScale,
        quality: Math.round(profile.quality * 100),
        maxDim: profile.maxDim,
        force: forceNextFrame,
        delayMs: nextDelayMs,
      });
      const ab = rawCap instanceof ArrayBuffer
        ? rawCap
        : (ArrayBuffer.isView(rawCap) ? rawCap.buffer.slice(rawCap.byteOffset, rawCap.byteOffset + rawCap.byteLength) : null);
      if (ab && ab.byteLength > 8 && hostActive && hostApproved) {
        const view = new DataView(ab, 0, 8);
        const width = view.getUint32(0, true);
        const height = view.getUint32(4, true);
        const jpeg = new Uint8Array(ab, 8);
        if (width > 0 && height > 0 && jpeg.byteLength > 0) {
          const nextSeq = hostFrameSeq + 1;
          const pkt = encodeBrowserFrame(width, height, jpeg, nextSeq);
          if (sendVideoFrame(pkt)) {
            hostFrameSeq = nextSeq;
            noteSentFrame(nextSeq);
            forceNextFrame = false;
          }
        }
      }
    } catch (e) {
      console.error("Native Mac capture error:", e);
      reportError("host-native-capture", e);
    }
    const workMs = Math.max(0, Math.round(performance.now() - capT0) - nextDelayMs);
    nextDelayMs = Math.max(2, profile.intervalMs - workMs);
  }
}

function startHostStreaming() {
  forceNextFrame = true;
  abrScore = 1.0;
  currentAbrTier = "high";
  lastAbrTierShiftAt = 0;
  lastAckedFrameSeq = hostFrameSeq;
  sentFrameTimes.clear();
  if (useNativeMacCapture) {
    hostActive = true;
    nativeMacHostLoop();
    return;
  }

  if (!hostCapture) return;

  if (!hostVideo) {
    hostVideo = document.createElement("video");
    hostVideo.muted = true;
    hostVideo.playsInline = true;
    hostVideo.autoplay = true;
    hostVideo.setAttribute("playsinline", "");
    hostVideo.setAttribute("autoplay", "");
    hostVideo.style.cssText = "position:fixed;width:1px;height:1px;opacity:0.01;pointer-events:none;z-index:-1;";
    document.body.appendChild(hostVideo);
  }

  hostVideo.srcObject = hostCapture;
  hostVideo.play().catch((e) => console.warn("Video play error:", e));

  const hostCtx = hostCanvas.getContext("2d");
  hostCtx.imageSmoothingEnabled = true;
  hostCtx.imageSmoothingQuality = "high";

  hostActive = true;
  hostLoop(hostVideo, hostCtx);
}

function stopHostStreaming() {
  hostActive = false;
  useNativeMacCapture = false;
  setKeepAwake(false);
  setHostBackgroundMode(false);
  window.__TAURI__?.core?.invoke("reset_modifiers").catch(() => { });
  hostCapture?.getTracks().forEach((track) => track.stop());
  hostCapture = null;
}

let hostFrameSeq = 0;
function encodeBrowserFrame(width, height, jpeg, seq = null) {
  const frameSeq = seq !== null ? seq : ++hostFrameSeq;
  const frameHeaderSize = 41;
  const payload = new Uint8Array(frameHeaderSize + jpeg.byteLength);
  const view = new DataView(payload.buffer);
  view.setUint32(0, frameSeq, true);
  view.setUint32(4, width, true);
  view.setUint32(8, height, true);
  view.setUint32(12, width, true);
  view.setUint32(16, height, true);
  view.setUint32(20, 0, true);
  view.setUint32(24, 0, true);
  view.setUint32(28, 32, true);
  view.setUint8(32, 0);
  view.setBigUint64(33, BigInt(Date.now()), true);
  payload.set(jpeg, frameHeaderSize);
  return encodeMessage(MessageType.FrameData, payload);
}

async function readLocalClipboard() {
  if (window.__TAURI__?.core?.invoke) {
    try {
      return await window.__TAURI__.core.invoke("read_clipboard");
    } catch (e) {
      console.warn("Tauri read_clipboard failed:", e);
    }
  }
  if (navigator.clipboard?.readText) {
    try {
      return await navigator.clipboard.readText();
    } catch (e) {
      // ignore
    }
  }
  return null;
}

async function writeLocalClipboard(text) {
  if (window.__TAURI__?.core?.invoke) {
    try {
      await window.__TAURI__.core.invoke("write_clipboard", { text });
      return true;
    } catch (e) {
      console.warn("Tauri write_clipboard failed:", e);
    }
  }
  if (navigator.clipboard?.writeText) {
    try {
      await navigator.clipboard.writeText(text);
      return true;
    } catch (e) {
      console.warn("navigator.clipboard.writeText failed:", e);
    }
  }
  return false;
}

function sendClipboardTextValue(text) {
  lastLocalClipboardText = text;
  sendInput(encodeClipboardText(text));
}

async function receiveClipboardText(payload, options = {}) {
  try {
    const { text } = decodeClipboardText(payload);
    if (!clipboardSyncEnabled || !text) return;
    if (text === lastRemoteClipboardText || text === lastLocalClipboardText) return;

    lastRemoteClipboardText = text;
    lastLocalClipboardText = text;
    await writeLocalClipboard(text);
    console.log("[CLIPBOARD] Synced from remote, length:", text.length);
  } catch (err) {
    reportError("clipboard-receive", err);
  }
}

async function pollClipboardSync(options = {}) {
  if (!clipboardSyncEnabled || isPollingClipboard || !relayAuthenticated || !isSessionConnected || relay?.readyState !== WebSocket.OPEN) return;

  isPollingClipboard = true;
  try {
    const text = await readLocalClipboard();
    if (text !== null && text !== "" && text !== lastLocalClipboardText && text !== lastRemoteClipboardText) {
      lastLocalClipboardText = text;
      sendClipboardTextValue(text);
      console.log("[CLIPBOARD] Sent local clipboard to remote, length:", text.length);
    }
  } catch (err) {
    if (options.reportBlocked) {
      reportError("clipboard-sync-poll", err);
    }
  } finally {
    isPollingClipboard = false;
  }
}

async function reportError(context, err) {
  const now = Date.now();
  if (now - lastErrorReportAt < 1000) return;
  lastErrorReportAt = now;

  const message = errorMessage(err);
  const screenshotDataUrl = await captureErrorScreenshot().catch(() => null);
  if (window.__TAURI__?.core) {
    window.__TAURI__.core.invoke("save_error_report", {
      role: mode,
      context,
      message,
      screenshotDataUrl,
    }).catch((saveErr) => console.error("Error report save failed:", saveErr));
  } else {
    console.error(`[${context}] ${message}`);
  }
}

async function captureErrorScreenshot() {
  if (!viewer.hidden && canvas.width > 0 && canvas.height > 0) {
    return canvas.toDataURL("image/png");
  }
  if (hostCanvas?.convertToBlob) {
    const blob = await hostCanvas.convertToBlob({ type: "image/png" });
    return blobToDataUrl(blob);
  }
  if (hostCanvas?.toDataURL) {
    return hostCanvas.toDataURL("image/png");
  }
  return null;
}

function blobToDataUrl(blob) {
  return new Promise((resolve, reject) => {
    const reader = new FileReader();
    reader.onload = () => resolve(reader.result);
    reader.onerror = () => reject(reader.error);
    reader.readAsDataURL(blob);
  });
}

function errorMessage(err) {
  if (err instanceof Error) return `${err.name}: ${err.message}\n${err.stack || ""}`;
  if (typeof err === "string") return err;
  try {
    return JSON.stringify(err);
  } catch {
    return String(err);
  }
}

setMode("client");

setInterval(() => {
  const hb = encodeMessage(MessageType.Heartbeat);
  if (relayAuthenticated && relay?.readyState === WebSocket.OPEN) {
    sendInput(hb);
  }
  if ((isSessionConnected || hostApproved) && webrtcControlDc?.readyState === "open") {
    try {
      webrtcControlDc.send(hb);
    } catch (e) { }
  }
}, 2000);

setInterval(() => {
  pollClipboardSync();
}, 1000);

setInterval(() => {
  const now = performance.now();
  const elapsed = (now - metricsLastTime) / 1000;
  if (elapsed >= 0.8) {
    metricsFps = Math.round(metricsFrameCount / elapsed);
    metricsBitrate = ((metricsBytes * 8) / (elapsed * 1_000_000)).toFixed(1);
    metricsFrameCount = 0;
    metricsBytes = 0;
    metricsLastTime = now;
    if (relay?.readyState === WebSocket.OPEN && !viewer.hidden) {
      updateMetricsDisplay();
    }
  }
}, 1000);

// Watchdog to alert cleanly if stream stalls while transport is actually open
setInterval(() => {
  const hasTransport = relay?.readyState === WebSocket.OPEN || (isWebRtcTransportHealthy() && webrtcVideoDc?.readyState === "open");
  if (viewer.hidden || !isSessionConnected) {
    if (freezeBanner) freezeBanner.hidden = true;
    return;
  }
  if (!hasTransport) {
    setHiddenIfChanged(freezeBanner, true);
    if (streamStatus && !streamStatus.textContent.startsWith("Reconnecting")) {
      setTextIfChanged(streamStatus, "Network disconnected — reconnecting automatically...");
    }
    return;
  }
  const now = Date.now();
  if (lastFrameReceivedAt > 0 && now - lastFrameReceivedAt > 6500) {
    const elapsedSec = Math.round((now - lastFrameReceivedAt) / 1000);
    if (freezeBanner) {
      setTextIfChanged(freezeBannerText, `Stream paused — no video updates for ${elapsedSec}s`);
      setHiddenIfChanged(freezeBanner, false);
    }
  } else {
    setHiddenIfChanged(freezeBanner, true);
  }
}, 1000);

// Milestone C.1: 5-second diagnostic summary logger (always active across lifecycle)
setInterval(() => {
  const recv = diagRecvFrames;
  const rend = diagRenderedFrames;
  const drop = diagDroppedFrames;
  const bytes = diagTotalBytes;
  const maxB = diagMaxBytes;
  const decMs = diagTotalDecodeMs;
  const rendMs = diagTotalRenderMs;
  diagRecvFrames = 0;
  diagRenderedFrames = 0;
  diagDroppedFrames = 0;
  diagTotalBytes = 0;
  diagMaxBytes = 0;
  diagTotalDecodeMs = 0;
  diagTotalRenderMs = 0;

  const cWSent = diagCtrlWebRtcSent;
  const cRSent = diagCtrlRelaySent;
  const cFail = diagCtrlSendFail;
  const cWRecv = diagCtrlWebRtcRecv;
  const cRRecv = diagCtrlRelayRecv;
  const kbdW = diagKbdWebRtcSent;
  const kbdR = diagKbdRelaySent;
  const mW = diagMouseWebRtcSent;
  const mR = diagMouseRelaySent;
  const ackW = diagAckWebRtcSent;
  const ackR = diagAckRelaySent;

  diagCtrlWebRtcSent = 0;
  diagCtrlRelaySent = 0;
  diagCtrlSendFail = 0;
  diagCtrlWebRtcRecv = 0;
  diagCtrlRelayRecv = 0;
  diagKbdWebRtcSent = 0;
  diagKbdRelaySent = 0;
  diagMouseWebRtcSent = 0;
  diagMouseRelaySent = 0;
  diagAckWebRtcSent = 0;
  diagAckRelaySent = 0;

  const ctrlActive = webrtcControlDc?.readyState === "open" ? "webrtc" : "relay";
  const phase = isSessionConnected ? "connected" : (hostApproved ? "hosting" : (!viewer.hidden ? "connecting" : "idle"));
  diagLog(
    "INFO",
    "DIAG-CTRL 5s",
    `phase=${phase} ctrlTx=${ctrlActive} ctrlDc=${webrtcControlDc?.readyState || "none"} pair=${webrtcSelectedPairType} ` +
    `recv=${recv} (${(recv / 5).toFixed(1)} fps) rend=${rend} drop=${drop} ` +
    `avgKB=${recv ? (bytes / 1024 / recv).toFixed(1) : "0.0"} maxKB=${(maxB / 1024).toFixed(1)} ` +
    `avgDecMs=${rend ? (decMs / rend).toFixed(1) : "0.0"} avgRendMs=${rend ? (rendMs / rend).toFixed(1) : "0.0"} ` +
    `pendQ=${pendingFrames.length} ws=${relay ? relay.readyState : -1} wsBuf=${relay ? relay.bufferedAmount : 0} ` +
    `pc=${webrtcPc?.connectionState || "none"} ice=${webrtcPc?.iceConnectionState || "none"} gather=${webrtcPc?.iceGatheringState || "none"} dc=${webrtcDc?.readyState || "none"} ` +
    `ctrlW=${cWSent}/${cWRecv} ctrlR=${cRSent}/${cRRecv} kbd=${kbdW}/${kbdR} mouse=${mW}/${mR} ack=${ackW}/${ackR} ctrlFail=${cFail} ` +
    `httpH=${diagHttpHealthTotal} httpR=${diagHttpRegisterTotal} wsC=${diagWsConnectTotal} wsA=${diagWsAuthTotal} ws1008=${diagWsClose1008Total} reconn=${diagReconnectTotal}`
  );
}, 5000);

// ════════════════════════════════════════════════════════
//   Native Integrated AI Assistant Panel (Option A)
//   Strictly gated behind backend/CLI detection so
//   standalone Mac-to-Mac Gupt stays 100% unchanged.
// ════════════════════════════════════════════════════════
const aiSplitter = document.getElementById("aiSplitter");
const aiPanelToggle = document.getElementById("aiPanelToggle");
const aiPanel = document.getElementById("aiPanel");
const aiStatusDot = document.getElementById("aiStatusDot");
const aiStatusText = document.getElementById("aiStatusText");
const aiCaptureBtn = document.getElementById("aiCaptureBtn");
const aiRetryBackendBtn = document.getElementById("aiRetryBackendBtn");
const aiClearBtn = document.getElementById("aiClearBtn");
const aiSnapshotBar = document.getElementById("aiSnapshotBar");
const aiSnapshotPreview = document.getElementById("aiSnapshotPreview");
const aiSnapshotLabel = document.getElementById("aiSnapshotLabel");
const aiSnapshotRemove = document.getElementById("aiSnapshotRemove");
const aiMessages = document.getElementById("aiMessages");
const aiComposerForm = document.getElementById("aiComposerForm");
const aiPromptInput = document.getElementById("aiPromptInput");
const aiSendBtn = document.getElementById("aiSendBtn");
const openAiPanelBtn = document.getElementById("openAiPanelBtn");
const openAiPanelText = document.getElementById("openAiPanelText");

const AI_MIN_PANEL_WIDTH = 300;
const AI_MIN_VIEWER_WIDTH = 320;
let aiPanelEnabled = false;
let aiPanelVisible = true;
let aiPanelWidth = 400;
let aiPanelFocused = false;
let aiSplitterDragging = false;
let aiLastSnapshotPushAt = 0;
let aiSnapshotPushInFlight = false;
let aiAttachedSnapshot = null; // { format, width, height, data_base64 }
let aiStatusPollTimer = null;
const pressedRemoteKeys = new Set();
const pressedRemoteButtons = new Set();

function isTargetInsideAiPanel(target) {
  if (!target || typeof target.closest !== "function") return false;
  return Boolean(target.closest("#aiPanel") || target.closest("#aiSplitter"));
}

function isAiPanelFocused() {
  if (!aiPanelEnabled || !aiPanelVisible) return false;
  if (aiPanelFocused) return true;
  return isTargetInsideAiPanel(document.activeElement);
}

function releasePressedRemoteInputs() {
  for (const buttonId of pressedRemoteButtons) {
    if (isSessionConnected) {
      sendControlPacket("mouse", encodeMouseButton(0.5, 0.5, buttonId, false));
    }
  }
  pressedRemoteButtons.clear();

  for (const keycode of pressedRemoteKeys) {
    if (isSessionConnected) {
      sendControlPacket("keyboard", encodeKeyboard(keycode, false));
    }
  }
  pressedRemoteKeys.clear();
}

function currentAiTransport() {
  if (!isSessionConnected) return "disconnected";
  if (webrtcPc && webrtcPc.connectionState === "connected") return "webrtc";
  return "relay";
}

function bytesToBase64(bytes) {
  let binary = "";
  const chunkSize = 0x8000;
  for (let i = 0; i < bytes.length; i += chunkSize) {
    binary += String.fromCharCode(...bytes.subarray(i, i + chunkSize));
  }
  return btoa(binary);
}

function setAiSessionStatus(connected, transport) {
  if (!aiPanelEnabled || !window.__TAURI__?.core?.invoke) return;
  window.__TAURI__.core
    .invoke("set_ai_session_status", { connected: !!connected, transport: transport || "disconnected" })
    .catch(() => {});
}

function maybePushAiFrameSnapshot(jpegBytes, width, height) {
  if ((!aiPanelEnabled && !recEnabled && !recActive) || !window.__TAURI__?.core?.invoke) return;
  if (!jpegBytes || !jpegBytes.byteLength || aiSnapshotPushInFlight) return;
  const now = performance.now();
  const minIntervalMs = recActive ? 66 : 250;
  if (now - aiLastSnapshotPushAt < minIntervalMs) return;
  aiLastSnapshotPushAt = now;
  aiSnapshotPushInFlight = true;
  const jpegBase64 = bytesToBase64(jpegBytes);
  window.__TAURI__.core
    .invoke("update_remote_frame_snapshot", {
      jpegBase64,
      width,
      height,
      transport: currentAiTransport(),
    })
    .catch(() => {})
    .finally(() => {
      aiSnapshotPushInFlight = false;
    });
}

function syncAiPanelLayout() {
  if (!aiSplitter || !aiPanel) return;
  if (openAiPanelBtn) {
    openAiPanelBtn.classList.toggle("active", aiPanelEnabled && aiPanelVisible);
  }
  if (openAiPanelText) {
    openAiPanelText.textContent = (aiPanelEnabled && aiPanelVisible) ? "Hide AI Assistant" : "AI Assistant";
  }
  if (!aiPanelEnabled) {
    aiSplitter.hidden = true;
    aiPanel.hidden = true;
    return;
  }
  aiSplitter.hidden = false;
  aiPanel.hidden = !aiPanelVisible;
  if (aiPanelToggle) {
    aiPanelToggle.innerHTML = aiPanelVisible ? "&rsaquo;" : "&lsaquo;";
  }
  if (aiPanelVisible) {
    const maxW = Math.max(AI_MIN_PANEL_WIDTH, window.innerWidth - AI_MIN_VIEWER_WIDTH - 12);
    aiPanelWidth = Math.min(maxW, Math.max(AI_MIN_PANEL_WIDTH, aiPanelWidth));
    aiPanel.style.width = `${aiPanelWidth}px`;
    aiPanel.style.flexBasis = `${aiPanelWidth}px`;
  }
  resizeCanvas();
}

function appendAiMessage(role, text) {
  if (!aiMessages) return;
  const div = document.createElement("div");
  div.className = `ai-msg ${role}`;
  div.textContent = text;
  aiMessages.appendChild(div);
  aiMessages.scrollTop = aiMessages.scrollHeight;
}

let lastAiStateSig = "";

function renderAiBackendStatus(backend) {
  if (!aiStatusDot || !aiStatusText || !backend) return;
  const state = backend.state || "stopped";
  const nextLabel =
    (state === "ready_managed" || state === "ready_external")
      ? (state === "ready_external" ? `Ready (Ext :${backend.port})` : `Ready (:${backend.port})`)
      : (state === "starting" || state === "restarting")
        ? (state === "restarting" ? "Restarting..." : "Starting...")
        : state === "failed"
          ? "Offline"
          : "Stopped";
  const nextClass =
    (state === "ready_managed" || state === "ready_external")
      ? "ai-status-dot ready"
      : (state === "starting" || state === "restarting")
        ? "ai-status-dot starting"
        : state === "failed"
          ? "ai-status-dot failed"
          : "ai-status-dot";
  if (aiStatusDot.className !== nextClass) aiStatusDot.className = nextClass;
  setTextIfChanged(aiStatusText, nextLabel);
  if (aiStatusText.parentElement && backend.message && aiStatusText.parentElement.title !== backend.message) {
    aiStatusText.parentElement.title = backend.message;
  }
}

async function pollAiPanelState() {
  if (!window.__TAURI__?.core?.invoke) return;
  try {
    const info = await window.__TAURI__.core.invoke("get_ai_panel_state");
    const nextEnabled = Boolean(info?.enabled);
    const sig = `${nextEnabled}|${info?.backend?.state || ""}|${info?.backend?.message || ""}|${info?.backend?.port || ""}`;
    if (sig !== lastAiStateSig) {
      const enabledChanged = nextEnabled !== aiPanelEnabled;
      lastAiStateSig = sig;
      aiPanelEnabled = nextEnabled;
      if (enabledChanged) syncAiPanelLayout();
      renderAiBackendStatus(info?.backend);
    }
    if (aiPanelEnabled && !aiStatusPollTimer) {
      aiStatusPollTimer = setInterval(pollAiPanelState, 2500);
    } else if (!aiPanelEnabled && aiStatusPollTimer) {
      clearInterval(aiStatusPollTimer);
      aiStatusPollTimer = null;
    }
  } catch (err) {
    diagLog("WARN", "AI-Panel", `get_ai_panel_state failed: ${err?.message || err}`);
  }
}

if (aiPanel) {
  aiPanel.addEventListener("pointerdown", () => {
    aiPanelFocused = true;
    releasePressedRemoteInputs();
  });
  aiPanel.addEventListener("focusin", () => {
    aiPanelFocused = true;
    releasePressedRemoteInputs();
  });
  aiPanel.addEventListener("focusout", (event) => {
    if (!isTargetInsideAiPanel(event.relatedTarget)) {
      aiPanelFocused = false;
    }
  });
}

openAiPanelBtn?.addEventListener("click", async () => {
  releasePressedRemoteInputs();
  const nextShow = !(aiPanelEnabled && aiPanelVisible);
  if (!window.__TAURI__?.core?.invoke) return;
  try {
    if (nextShow) {
      const info = await window.__TAURI__.core.invoke("set_ai_panel_enabled", { enabled: true });
      aiPanelEnabled = Boolean(info?.enabled);
      aiPanelVisible = true;
      renderAiBackendStatus(info?.backend);
      setAiSessionStatus(isSessionConnected, currentAiTransport());
      if (aiPanelEnabled && !aiStatusPollTimer) {
        aiStatusPollTimer = setInterval(pollAiPanelState, 2500);
      }
    } else {
      aiPanelVisible = false;
      aiPanelFocused = false;
    }
    syncAiPanelLayout();
  } catch (err) {
    diagLog("WARN", "AI-Panel", `set_ai_panel_enabled failed: ${err?.message || err}`);
  }
});

aiPanelToggle?.addEventListener("click", (event) => {
  event.stopPropagation();
  releasePressedRemoteInputs();
  aiPanelVisible = !aiPanelVisible;
  if (!aiPanelVisible) aiPanelFocused = false;
  syncAiPanelLayout();
});

aiSplitter?.addEventListener("pointerdown", (event) => {
  if (event.target === aiPanelToggle || !aiPanelVisible) return;
  event.preventDefault();
  releasePressedRemoteInputs();
  aiSplitterDragging = true;
  aiPanelFocused = true;
  aiSplitter.setPointerCapture?.(event.pointerId);
});

window.addEventListener("pointermove", (event) => {
  if (!aiSplitterDragging || !aiPanelVisible) return;
  const maxW = Math.max(AI_MIN_PANEL_WIDTH, window.innerWidth - AI_MIN_VIEWER_WIDTH - 12);
  const proposed = window.innerWidth - event.clientX - 6;
  aiPanelWidth = Math.min(maxW, Math.max(AI_MIN_PANEL_WIDTH, proposed));
  syncAiPanelLayout();
});

window.addEventListener("pointerup", () => {
  if (!aiSplitterDragging) return;
  aiSplitterDragging = false;
  resizeCanvas();
});

aiRetryBackendBtn?.addEventListener("click", async () => {
  if (!window.__TAURI__?.core?.invoke) return;
  try {
    const st = await window.__TAURI__.core.invoke("start_ai_backend");
    renderAiBackendStatus(st);
    appendAiMessage("system", "Requested AI backend startup/reconnect.");
  } catch (err) {
    appendAiMessage("error", `Failed to start AI backend: ${err?.message || err}`);
  }
});

aiClearBtn?.addEventListener("click", () => {
  if (!aiMessages) return;
  aiMessages.innerHTML = "";
  appendAiMessage("system", "Conversation cleared.");
});

aiSnapshotRemove?.addEventListener("click", () => {
  aiAttachedSnapshot = null;
  if (aiSnapshotBar) aiSnapshotBar.hidden = true;
  if (aiSnapshotPreview) aiSnapshotPreview.removeAttribute("src");
});

aiCaptureBtn?.addEventListener("click", async () => {
  if (!window.__TAURI__?.core?.invoke) return;
  try {
    const res = await window.__TAURI__.core.invoke("capture_remote_screenshot", {
      format: "png",
      quality: 90,
    });
    if (!res?.ok) {
      appendAiMessage("error", res?.error_message || "Could not capture remote screen snapshot.");
      return;
    }
    aiAttachedSnapshot = res;
    if (aiSnapshotPreview) {
      aiSnapshotPreview.src = `data:image/${res.format};base64,${res.data_base64}`;
    }
    if (aiSnapshotLabel) {
      aiSnapshotLabel.textContent = `${res.width}×${res.height} ${res.format.toUpperCase()} attached`;
    }
    if (aiSnapshotBar) aiSnapshotBar.hidden = false;
  } catch (err) {
    appendAiMessage("error", `Screenshot error: ${err?.message || err}`);
  }
});

aiPromptInput?.addEventListener("keydown", (event) => {
  if (event.key === "Enter" && !event.shiftKey) {
    event.preventDefault();
    aiComposerForm?.requestSubmit?.();
  }
});

aiComposerForm?.addEventListener("submit", async (event) => {
  event.preventDefault();
  const prompt = aiPromptInput?.value?.trim() || "";
  if (!prompt && !aiAttachedSnapshot) return;

  if (prompt) {
    appendAiMessage("user", prompt);
    aiPromptInput.value = "";
  } else {
    appendAiMessage("user", "[Sent remote screenshot]");
  }

  const payload = {
    message: prompt,
    prompt,
    screenshot_base64: aiAttachedSnapshot?.data_base64 || null,
    screenshot_format: aiAttachedSnapshot?.format || null,
  };
  aiAttachedSnapshot = null;
  if (aiSnapshotBar) aiSnapshotBar.hidden = true;
  if (aiSnapshotPreview) aiSnapshotPreview.removeAttribute("src");

  if (!window.__TAURI__?.core?.invoke) {
    appendAiMessage("error", "Tauri bridge is unavailable.");
    return;
  }

  // Pending Phase 5: replace placeholder route/schema once ai-interview-assistant repo is provided.
  if (aiSendBtn) aiSendBtn.disabled = true;
  try {
    const resp = await window.__TAURI__.core.invoke("ai_backend_request", {
      method: "POST",
      path: "/api/chat",
      bodyJson: JSON.stringify(payload),
    });
    if (resp?.ok) {
      let replyText = resp.body || "(empty response)";
      try {
        const parsed = JSON.parse(resp.body);
        replyText = parsed.reply || parsed.response || parsed.answer || parsed.message || resp.body;
      } catch (_) {}
      appendAiMessage("assistant", String(replyText));
    } else {
      const detail = resp?.error || `HTTP ${resp?.status || 0}: ${resp?.body || "Backend unavailable"}`;
      appendAiMessage("error", `AI backend error: ${detail}`);
    }
  } catch (err) {
    appendAiMessage("error", `AI request failed: ${err?.message || err}`);
  } finally {
    if (aiSendBtn) aiSendBtn.disabled = false;
  }
});

pollAiPanelState();

// ════════════════════════════════════════════════════════
//   Session Recording (MP4 + Mic/System AAC), Host Red Dot
//   & Optional Remote Audio Streaming (AudioData: 12)
// ════════════════════════════════════════════════════════
const recordingToggleBtn = document.getElementById("recordingToggleBtn");
const recordingToggleText = document.getElementById("recordingToggleText");
const recAudioModeBtn = document.getElementById("recAudioModeBtn");
const recAudioModeText = document.getElementById("recAudioModeText");
const recStatusNote = document.getElementById("recStatusNote");
const recBadge = document.getElementById("recBadge");
const recBadgeText = document.getElementById("recBadgeText");
const remoteAudioToggle = document.getElementById("remoteAudioToggle");

const REC_AUDIO_CYCLE = [3, 1, 2, 0]; // Mic+System, Mic only, System only, Off
const REC_AUDIO_LABELS = {
  3: "Audio: Mic + System",
  1: "Audio: Mic only",
  2: "Audio: System only",
  0: "Audio: Off",
};

let recEnabled = false;
let recActive = false;
let recStarting = false;
let recAudioMode = 3;
let recNoticeTimer = null;
let recStatusTimer = null;
let remoteAudioEnabled = false;

function formatRecDuration(sec) {
  const s = Math.max(0, Math.floor(sec || 0));
  const m = Math.floor(s / 60);
  const r = s % 60;
  return `${String(m).padStart(2, "0")}:${String(r).padStart(2, "0")}`;
}

function setRecNote(text) {
  if (!recStatusNote) return;
  const trimmed = (text || "").trim();
  recStatusNote.textContent = trimmed;
  recStatusNote.hidden = !trimmed;
}

function updateRecUi(durationSec = 0) {
  if (recordingToggleBtn) {
    recordingToggleBtn.classList.toggle("active", recActive || recEnabled);
  }
  if (recordingToggleText) {
    recordingToggleText.textContent = recActive
      ? `Recording: ON (${formatRecDuration(durationSec)})`
      : recEnabled
        ? "Recording: Waiting..."
        : "Recording: OFF";
  }
  if (recAudioModeBtn) {
    recAudioModeBtn.disabled = recActive;
  }
  if (recAudioModeText) {
    recAudioModeText.textContent = REC_AUDIO_LABELS[recAudioMode] || "Audio: Mic + System";
  }
  if (recBadge) {
    recBadge.hidden = !recActive;
  }
  if (recBadgeText && recActive) {
    recBadgeText.textContent = `REC ${formatRecDuration(durationSec)}`;
  }
}

function setHostRecordingNotice(recording) {
  if (!window.__TAURI__?.core?.invoke) return;
  window.__TAURI__.core.invoke("set_recording_notice", { recording: !!recording }).catch(() => {});
}

function sendRecordingNoticeToHost(recording) {
  sendControlPacket("recording", encodeRecordingState(!!recording));
}

async function maybeStartSessionRecording() {
  if (!recEnabled || recActive || recStarting || !isSessionConnected || viewer.hidden) return;
  if (!window.__TAURI__?.core?.invoke) return;
  recStarting = true;
  try {
    await window.__TAURI__.core.invoke("set_recording_frame_cache_enabled", { enabled: true });
    if ((recAudioMode & 1) !== 0) {
      const micPerm = await window.__TAURI__.core.invoke("check_mic_permission").catch(() => "authorized");
      if (micPerm === "not_determined") {
        await window.__TAURI__.core.invoke("request_mic_permission").catch(() => {});
      }
    }
    const status = await window.__TAURI__.core.invoke("start_recording", { audioMode: recAudioMode });
    recActive = !!status?.active;
    if (recActive) {
      const noteParts = [];
      if (status.notes) noteParts.push(status.notes.trim());
      if ((recAudioMode & 2) !== 0 && status.has_audio) {
        noteParts.push("Use headphones to avoid recording call audio twice.");
      }
      setRecNote(noteParts.join(" "));
      sendRecordingNoticeToHost(true);
      clearInterval(recNoticeTimer);
      recNoticeTimer = setInterval(() => {
        if (recActive && isSessionConnected) sendRecordingNoticeToHost(true);
      }, 2000);
      clearInterval(recStatusTimer);
      recStatusTimer = setInterval(async () => {
        if (!recActive) return;
        const st = await window.__TAURI__.core.invoke("get_recording_status").catch(() => null);
        if (st) {
          recActive = !!st.active;
          updateRecUi(st.duration_sec);
          if (st.last_error) setRecNote(st.last_error);
        }
      }, 500);
    }
    updateRecUi(status?.duration_sec || 0);
  } catch (err) {
    recActive = false;
    setRecNote(err?.message || String(err));
    updateRecUi(0);
  } finally {
    recStarting = false;
  }
}

async function stopSessionRecording(keepToggle = false) {
  if (!keepToggle) recEnabled = false;
  clearInterval(recNoticeTimer);
  recNoticeTimer = null;
  clearInterval(recStatusTimer);
  recStatusTimer = null;
  const wasActive = recActive;
  recActive = false;
  if (wasActive) sendRecordingNoticeToHost(false);
  updateRecUi(0);
  if (!window.__TAURI__?.core?.invoke) return;
  try {
    const st = await window.__TAURI__.core.invoke("stop_recording");
    if (st?.video_frames > 0 && st?.path) {
      setRecNote(`Saved: ${st.path}`);
    } else if (st?.last_error) {
      setRecNote(st.last_error);
    }
  } catch (_) {}
}

recordingToggleBtn?.addEventListener("click", async () => {
  if (recEnabled || recActive) {
    await stopSessionRecording(false);
    return;
  }
  recEnabled = true;
  setRecNote("");
  if (window.__TAURI__?.core?.invoke) {
    await window.__TAURI__.core.invoke("set_recording_frame_cache_enabled", { enabled: true }).catch(() => {});
  }
  updateRecUi(0);
  await maybeStartSessionRecording();
});

recAudioModeBtn?.addEventListener("click", () => {
  if (recActive) return;
  const idx = REC_AUDIO_CYCLE.indexOf(recAudioMode);
  recAudioMode = REC_AUDIO_CYCLE[(idx + 1) % REC_AUDIO_CYCLE.length];
  updateRecUi(0);
});

function base64ToBytes(b64) {
  const bin = atob(b64);
  const out = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i += 1) out[i] = bin.charCodeAt(i);
  return out;
}

function handleIncomingAudioData(payload) {
  if (!remoteAudioEnabled || !window.__TAURI__?.core?.invoke) return;
  const decoded = decodeAudioData(payload);
  if (!decoded || !decoded.pcm.byteLength) return;
  const pcmBase64 = bytesToBase64(decoded.pcm);
  window.__TAURI__.core
    .invoke("play_remote_audio_pcm", {
      sampleRate: decoded.sampleRate,
      channels: decoded.channels,
      bitsPerSample: decoded.bitsPerSample,
      pcmBase64,
    })
    .catch(() => {});
}

function stopRemoteAudio() {
  remoteAudioEnabled = false;
  if (remoteAudioToggle) remoteAudioToggle.checked = false;
  if (!window.__TAURI__?.core?.invoke) return;
  window.__TAURI__.core.invoke("set_remote_audio_streaming", { enabled: false }).catch(() => {});
  window.__TAURI__.core.invoke("stop_remote_audio_playback").catch(() => {});
}

remoteAudioToggle?.addEventListener("change", async () => {
  remoteAudioEnabled = !!remoteAudioToggle.checked;
  if (!window.__TAURI__?.core?.invoke) return;
  if (!remoteAudioEnabled) {
    window.__TAURI__.core.invoke("set_remote_audio_streaming", { enabled: false }).catch(() => {});
    window.__TAURI__.core.invoke("stop_remote_audio_playback").catch(() => {});
    return;
  }
  if (hostApproved) {
    try {
      const notes = await window.__TAURI__.core.invoke("set_remote_audio_streaming", {
        enabled: true,
        includeMic: false,
        includeSystem: true,
      });
      if (notes) setRecNote(notes);
    } catch (err) {
      remoteAudioEnabled = false;
      remoteAudioToggle.checked = false;
      setRecNote(err?.message || String(err));
    }
  }
});

if (window.__TAURI__?.event?.listen) {
  window.__TAURI__.event
    .listen("gupt-host-audio-chunk", (event) => {
      if (!remoteAudioEnabled || !hostApproved || !isSessionConnected) return;
      const d = event?.payload;
      if (!d?.pcm_base64) return;
      const pcmBytes = base64ToBytes(d.pcm_base64);
      const pkt = encodeAudioData(d.sample_rate || 48000, d.channels || 2, d.bits_per_sample || 16, pcmBytes);
      if (relayAuthenticated && relay?.readyState === WebSocket.OPEN) {
        try {
          relay.send(pkt);
        } catch (_) {}
      }
    })
    .catch(() => {});
}

updateRecUi(0);
