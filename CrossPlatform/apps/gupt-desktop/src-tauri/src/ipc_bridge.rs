use serde::{Deserialize, Serialize};
use std::fs;
use std::io::{self, Read, Write};
use std::path::{Path, PathBuf};
use std::sync::{
    atomic::{AtomicBool, Ordering},
    Arc, Mutex,
};
use std::thread::{self, JoinHandle};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

#[cfg(unix)]
use std::os::unix::fs::PermissionsExt;
#[cfg(unix)]
use std::os::unix::net::{UnixListener, UnixStream};

pub const BRIDGE_MAGIC: u32 = 0x4755_5054; // "GUPT"
pub const BRIDGE_PROTOCOL_VERSION: u16 = 1;
pub const MAX_BRIDGE_PAYLOAD_BYTES: u32 = 16 * 1024 * 1024; // 16 MB
pub const BRIDGE_HEADER_LEN: usize = 12;

#[repr(u16)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BridgeMessageType {
    Hello = 1,
    HealthCheck = 2,
    ScreenshotRequest = 3,
    ScreenshotResponse = 4,
    Error = 5,
    Shutdown = 6,
}

impl BridgeMessageType {
    pub fn from_u16(value: u16) -> Option<Self> {
        match value {
            1 => Some(Self::Hello),
            2 => Some(Self::HealthCheck),
            3 => Some(Self::ScreenshotRequest),
            4 => Some(Self::ScreenshotResponse),
            5 => Some(Self::Error),
            6 => Some(Self::Shutdown),
            _ => None,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct BridgeFrameHeader {
    pub magic: u32,
    pub version: u16,
    pub message_type: u16,
    pub payload_size: u32,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct BridgeStatusSnapshot {
    pub session_connected: bool,
    pub has_frame: bool,
    pub frame_width: u32,
    pub frame_height: u32,
    pub transport: String,
}

impl Default for BridgeStatusSnapshot {
    fn default() -> Self {
        Self {
            session_connected: false,
            has_frame: false,
            frame_width: 0,
            frame_height: 0,
            transport: "disconnected".to_string(),
        }
    }
}

#[derive(Debug, Clone, Deserialize)]
pub struct BridgeScreenshotRequest {
    #[serde(default)]
    pub request_id: String,
    #[serde(default = "default_format")]
    pub format: String,
    #[serde(default = "default_quality")]
    pub quality: i32,
    #[serde(default = "default_mode")]
    pub mode: String,
}

fn default_format() -> String {
    "png".to_string()
}
fn default_quality() -> i32 {
    90
}
fn default_mode() -> String {
    "full".to_string()
}

#[derive(Debug, Clone)]
pub struct BridgeScreenshotResult {
    pub ok: bool,
    pub error_code: String,
    pub error_message: String,
    pub format: String,
    pub width: u32,
    pub height: u32,
    pub timestamp_ms: u64,
    pub image_bytes: Vec<u8>,
}

impl BridgeScreenshotResult {
    pub fn err(code: &str, message: impl Into<String>, format: impl Into<String>) -> Self {
        Self {
            ok: false,
            error_code: code.to_string(),
            error_message: message.into(),
            format: format.into(),
            width: 0,
            height: 0,
            timestamp_ms: 0,
            image_bytes: Vec::new(),
        }
    }
}

pub type StatusCallback = Arc<dyn Fn() -> BridgeStatusSnapshot + Send + Sync>;
pub type ScreenshotCallback =
    Arc<dyn Fn(&BridgeScreenshotRequest) -> BridgeScreenshotResult + Send + Sync>;

#[derive(Clone)]
pub struct BridgeConfig {
    pub socket_path: PathBuf,
    pub token_file_path: PathBuf,
    pub fixed_token: Option<String>,
    pub io_timeout: Duration,
}

impl Default for BridgeConfig {
    fn default() -> Self {
        let base = gupt_support_dir();
        Self {
            socket_path: base.join("bridge.sock"),
            token_file_path: base.join("bridge.token"),
            fixed_token: None,
            io_timeout: Duration::from_secs(3),
        }
    }
}

pub fn gupt_support_dir() -> PathBuf {
    #[cfg(target_os = "macos")]
    if let Ok(home) = std::env::var("HOME") {
        return PathBuf::from(home)
            .join("Library")
            .join("Application Support")
            .join("Gupt");
    }
    if let Ok(home) = std::env::var("HOME") {
        return PathBuf::from(home).join(".local").join("share").join("Gupt");
    }
    std::env::temp_dir().join("gupt")
}

pub fn encode_bridge_frame(msg_type: BridgeMessageType, payload: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(BRIDGE_HEADER_LEN + payload.len());
    out.extend_from_slice(&BRIDGE_MAGIC.to_le_bytes());
    out.extend_from_slice(&BRIDGE_PROTOCOL_VERSION.to_le_bytes());
    out.extend_from_slice(&(msg_type as u16).to_le_bytes());
    out.extend_from_slice(&(payload.len() as u32).to_le_bytes());
    out.extend_from_slice(payload);
    out
}

pub fn decode_bridge_header(bytes: &[u8; BRIDGE_HEADER_LEN]) -> BridgeFrameHeader {
    BridgeFrameHeader {
        magic: u32::from_le_bytes([bytes[0], bytes[1], bytes[2], bytes[3]]),
        version: u16::from_le_bytes([bytes[4], bytes[5]]),
        message_type: u16::from_le_bytes([bytes[6], bytes[7]]),
        payload_size: u32::from_le_bytes([bytes[8], bytes[9], bytes[10], bytes[11]]),
    }
}

pub fn validate_bridge_header(hdr: &BridgeFrameHeader) -> Result<BridgeMessageType, String> {
    if hdr.magic != BRIDGE_MAGIC {
        return Err("Invalid bridge magic".to_string());
    }
    if hdr.version != BRIDGE_PROTOCOL_VERSION {
        return Err(format!("Unsupported bridge protocol version {}", hdr.version));
    }
    let msg_type = BridgeMessageType::from_u16(hdr.message_type)
        .ok_or_else(|| format!("Unknown bridge message type {}", hdr.message_type))?;
    if hdr.payload_size > MAX_BRIDGE_PAYLOAD_BYTES {
        return Err("Bridge payload exceeds maximum allowed size".to_string());
    }
    Ok(msg_type)
}

pub fn encode_screenshot_response_payload(
    request_id: &str,
    result: &BridgeScreenshotResult,
) -> Vec<u8> {
    let meta = serde_json::json!({
        "ok": result.ok,
        "request_id": request_id,
        "format": result.format,
        "width": result.width,
        "height": result.height,
        "timestamp_ms": result.timestamp_ms,
        "size": result.image_bytes.len(),
    })
    .to_string();
    let meta_bytes = meta.as_bytes();
    let mut out = Vec::with_capacity(4 + meta_bytes.len() + result.image_bytes.len());
    out.extend_from_slice(&(meta_bytes.len() as u32).to_le_bytes());
    out.extend_from_slice(meta_bytes);
    out.extend_from_slice(&result.image_bytes);
    out
}

pub fn constant_time_eq(a: &str, b: &str) -> bool {
    let ab = a.as_bytes();
    let bb = b.as_bytes();
    if ab.len() != bb.len() {
        return false;
    }
    let mut diff: u8 = 0;
    for (x, y) in ab.iter().zip(bb.iter()) {
        diff |= x ^ y;
    }
    diff == 0
}

pub fn generate_random_hex_token(num_bytes: usize) -> String {
    let mut buf = vec![0u8; num_bytes];
    let filled = fs::File::open("/dev/urandom")
        .and_then(|mut f| f.read_exact(&mut buf))
        .is_ok();
    if !filled {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_nanos())
            .unwrap_or(0);
        let pid = std::process::id() as u128;
        for (idx, b) in buf.iter_mut().enumerate() {
            let mixed = nanos ^ (pid.wrapping_mul((idx as u128) + 31));
            *b = ((mixed >> ((idx % 16) * 8)) & 0xFF) as u8;
        }
    }
    let mut hex = String::with_capacity(num_bytes * 2);
    const HEX: &[u8; 16] = b"0123456789abcdef";
    for b in buf {
        hex.push(HEX[(b >> 4) as usize] as char);
        hex.push(HEX[(b & 0x0F) as usize] as char);
    }
    hex
}

fn write_restricted_file(path: &Path, content: &str) -> io::Result<()> {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent)?;
    }
    fs::write(path, content)?;
    #[cfg(unix)]
    {
        let mut perms = fs::metadata(path)?.permissions();
        perms.set_mode(0o600);
        fs::set_permissions(path, perms)?;
    }
    Ok(())
}

pub struct UnixSocketBridge {
    config: BridgeConfig,
    token: String,
    running: Arc<AtomicBool>,
    status_cb: Arc<Mutex<Option<StatusCallback>>>,
    screenshot_cb: Arc<Mutex<Option<ScreenshotCallback>>>,
    worker: Option<JoinHandle<()>>,
}

impl UnixSocketBridge {
    pub fn new(config: BridgeConfig) -> Self {
        let token = config
            .fixed_token
            .clone()
            .unwrap_or_else(|| generate_random_hex_token(32));
        Self {
            config,
            token,
            running: Arc::new(AtomicBool::new(false)),
            status_cb: Arc::new(Mutex::new(None)),
            screenshot_cb: Arc::new(Mutex::new(None)),
            worker: None,
        }
    }

    pub fn set_status_callback(&self, cb: StatusCallback) {
        if let Ok(mut slot) = self.status_cb.lock() {
            *slot = Some(cb);
        }
    }

    pub fn set_screenshot_callback(&self, cb: ScreenshotCallback) {
        if let Ok(mut slot) = self.screenshot_cb.lock() {
            *slot = Some(cb);
        }
    }

    pub fn socket_path(&self) -> &Path {
        &self.config.socket_path
    }

    pub fn token_file_path(&self) -> &Path {
        &self.config.token_file_path
    }

    pub fn token(&self) -> &str {
        &self.token
    }

    #[cfg(unix)]
    pub fn start(&mut self) -> Result<(), String> {
        if self.running.load(Ordering::SeqCst) {
            return Ok(());
        }

        if let Some(parent) = self.config.socket_path.parent() {
            fs::create_dir_all(parent).map_err(|e| e.to_string())?;
        }
        if self.config.socket_path.exists() {
            let _ = fs::remove_file(&self.config.socket_path);
        }

        let listener = UnixListener::bind(&self.config.socket_path)
            .map_err(|e| format!("failed to bind bridge socket: {e}"))?;
        let mut perms = fs::metadata(&self.config.socket_path)
            .map_err(|e| e.to_string())?
            .permissions();
        perms.set_mode(0o600);
        fs::set_permissions(&self.config.socket_path, perms).map_err(|e| e.to_string())?;
        listener
            .set_nonblocking(true)
            .map_err(|e| e.to_string())?;

        write_restricted_file(&self.config.token_file_path, &self.token)
            .map_err(|e| format!("failed to write bridge token file: {e}"))?;

        self.running.store(true, Ordering::SeqCst);
        let running = Arc::clone(&self.running);
        let token = self.token.clone();
        let io_timeout = self.config.io_timeout;
        let status_cb = Arc::clone(&self.status_cb);
        let screenshot_cb = Arc::clone(&self.screenshot_cb);

        self.worker = Some(thread::spawn(move || {
            while running.load(Ordering::SeqCst) {
                match listener.accept() {
                    Ok((stream, _)) => {
                        let _ = stream.set_nonblocking(false);
                        let _ = stream.set_read_timeout(Some(io_timeout));
                        let _ = stream.set_write_timeout(Some(io_timeout));
                        handle_client_stream(
                            stream,
                            &running,
                            &token,
                            &status_cb,
                            &screenshot_cb,
                        );
                    }
                    Err(ref e) if e.kind() == io::ErrorKind::WouldBlock => {
                        thread::sleep(Duration::from_millis(35));
                    }
                    Err(_) => {
                        if !running.load(Ordering::SeqCst) {
                            break;
                        }
                        thread::sleep(Duration::from_millis(50));
                    }
                }
            }
        }));

        Ok(())
    }

    #[cfg(not(unix))]
    pub fn start(&mut self) -> Result<(), String> {
        Err("Unix domain socket bridge is only supported on Unix/macOS".to_string())
    }

    pub fn stop(&mut self) {
        self.running.store(false, Ordering::SeqCst);
        if let Some(handle) = self.worker.take() {
            let _ = handle.join();
        }
        let _ = fs::remove_file(&self.config.socket_path);
        let _ = fs::remove_file(&self.config.token_file_path);
    }
}

impl Drop for UnixSocketBridge {
    fn drop(&mut self) {
        self.stop();
    }
}

#[cfg(unix)]
fn write_frame(stream: &mut UnixStream, msg_type: BridgeMessageType, payload: &[u8]) -> bool {
    let frame = encode_bridge_frame(msg_type, payload);
    stream.write_all(&frame).is_ok() && stream.flush().is_ok()
}

#[cfg(unix)]
fn send_error(stream: &mut UnixStream, request_id: &str, code: &str, message: &str) -> bool {
    let body = serde_json::json!({
        "request_id": request_id,
        "code": code,
        "message": message,
    })
    .to_string();
    write_frame(stream, BridgeMessageType::Error, body.as_bytes())
}

#[cfg(unix)]
fn get_unix_peer_pid(stream: &UnixStream) -> u32 {
    #[cfg(target_os = "macos")]
    {
        use std::os::unix::io::AsRawFd;
        extern "C" {
            fn getsockopt(
                socket: i32,
                level: i32,
                option_name: i32,
                option_value: *mut std::ffi::c_void,
                option_len: *mut u32,
            ) -> i32;
        }
        const SOL_LOCAL: i32 = 0;
        const LOCAL_PEERPID: i32 = 0x002;
        let mut pid: i32 = 0;
        let mut len: u32 = std::mem::size_of::<i32>() as u32;
        let rc = unsafe {
            getsockopt(
                stream.as_raw_fd(),
                SOL_LOCAL,
                LOCAL_PEERPID,
                (&mut pid as *mut i32).cast(),
                &mut len,
            )
        };
        if rc == 0 && pid > 0 {
            return pid as u32;
        }
    }
    0
}

#[cfg(unix)]
fn handle_client_stream(
    mut stream: UnixStream,
    running: &AtomicBool,
    expected_token: &str,
    status_cb: &Mutex<Option<StatusCallback>>,
    screenshot_cb: &Mutex<Option<ScreenshotCallback>>,
) {
    let client_pid = get_unix_peer_pid(&stream);
    let mut authenticated = false;
    let mut hdr_buf = [0u8; BRIDGE_HEADER_LEN];

    while running.load(Ordering::SeqCst) {
        if stream.read_exact(&mut hdr_buf).is_err() {
            break;
        }
        let hdr = decode_bridge_header(&hdr_buf);
        let msg_type = match validate_bridge_header(&hdr) {
            Ok(t) => t,
            Err(err) => {
                let _ = send_error(&mut stream, "", "INVALID_REQUEST", &err);
                break;
            }
        };

        let mut payload = vec![0u8; hdr.payload_size as usize];
        if hdr.payload_size > 0 && stream.read_exact(&mut payload).is_err() {
            break;
        }

        match msg_type {
            BridgeMessageType::Shutdown => {
                let _ = write_frame(&mut stream, BridgeMessageType::Shutdown, br#"{"ok":true}"#);
                break;
            }
            BridgeMessageType::Hello => {
                let parsed: serde_json::Value =
                    serde_json::from_slice(&payload).unwrap_or(serde_json::Value::Null);
                let client_token = parsed
                    .get("token")
                    .and_then(|v| v.as_str())
                    .unwrap_or("");
                if !constant_time_eq(client_token, expected_token) {
                    let _ = send_error(
                        &mut stream,
                        "",
                        "UNAUTHORIZED",
                        "Invalid bridge authentication token",
                    );
                    break;
                }
                authenticated = true;
                let snap = status_cb
                    .lock()
                    .ok()
                    .and_then(|g| g.clone())
                    .map(|cb| cb())
                    .unwrap_or_default();
                let reply = serde_json::json!({
                    "ok": true,
                    "gupt_version": "1.0",
                    "protocol_version": BRIDGE_PROTOCOL_VERSION,
                    "client_pid": client_pid,
                    "session_connected": snap.session_connected,
                })
                .to_string();
                if !write_frame(&mut stream, BridgeMessageType::Hello, reply.as_bytes()) {
                    break;
                }
            }
            BridgeMessageType::HealthCheck => {
                if !authenticated {
                    let _ = send_error(
                        &mut stream,
                        "",
                        "UNAUTHORIZED",
                        "HELLO authentication required before requests",
                    );
                    break;
                }
                let snap = status_cb
                    .lock()
                    .ok()
                    .and_then(|g| g.clone())
                    .map(|cb| cb())
                    .unwrap_or_default();
                let reply = serde_json::json!({
                    "ok": true,
                    "session_connected": snap.session_connected,
                    "has_frame": snap.has_frame,
                    "frame_width": snap.frame_width,
                    "frame_height": snap.frame_height,
                    "transport": snap.transport,
                })
                .to_string();
                if !write_frame(&mut stream, BridgeMessageType::HealthCheck, reply.as_bytes()) {
                    break;
                }
            }
            BridgeMessageType::ScreenshotRequest => {
                if !authenticated {
                    let _ = send_error(
                        &mut stream,
                        "",
                        "UNAUTHORIZED",
                        "HELLO authentication required before requests",
                    );
                    break;
                }
                let mut req: BridgeScreenshotRequest = match serde_json::from_slice(&payload) {
                    Ok(r) => r,
                    Err(_) => {
                        let _ = send_error(
                            &mut stream,
                            "",
                            "INVALID_REQUEST",
                            "Malformed screenshot request JSON",
                        );
                        continue;
                    }
                };
                if req.format != "png" && req.format != "jpeg" {
                    let _ = send_error(
                        &mut stream,
                        &req.request_id,
                        "INVALID_REQUEST",
                        "Unsupported screenshot format",
                    );
                    continue;
                }
                if req.mode != "full" {
                    let _ = send_error(
                        &mut stream,
                        &req.request_id,
                        "INVALID_REQUEST",
                        "Only full capture mode is currently enabled",
                    );
                    continue;
                }
                if !(10..=100).contains(&req.quality) {
                    req.quality = 90;
                }

                let cb = screenshot_cb.lock().ok().and_then(|g| g.clone());
                let Some(cb) = cb else {
                    let _ = send_error(
                        &mut stream,
                        &req.request_id,
                        "NOT_IMPLEMENTED",
                        "ScreenshotService is not attached",
                    );
                    continue;
                };

                let result = cb(&req);
                if !result.ok {
                    let code = if result.error_code.is_empty() {
                        "CAPTURE_FAILED"
                    } else {
                        &result.error_code
                    };
                    let msg = if result.error_message.is_empty() {
                        "Screenshot capture failed"
                    } else {
                        &result.error_message
                    };
                    let _ = send_error(&mut stream, &req.request_id, code, msg);
                    continue;
                }
                if result.image_bytes.is_empty()
                    || result.image_bytes.len() > (MAX_BRIDGE_PAYLOAD_BYTES as usize - 4096)
                {
                    let _ = send_error(
                        &mut stream,
                        &req.request_id,
                        "INVALID_IMAGE",
                        "Captured image payload is empty or oversized",
                    );
                    continue;
                }
                let resp = encode_screenshot_response_payload(&req.request_id, &result);
                if !write_frame(&mut stream, BridgeMessageType::ScreenshotResponse, &resp) {
                    break;
                }
            }
            _ => {
                let _ = send_error(
                    &mut stream,
                    "",
                    "INVALID_REQUEST",
                    "Unexpected message type from client",
                );
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn frame_roundtrip_and_header_validation() {
        let payload = br#"{"token":"abc"}"#;
        let frame = encode_bridge_frame(BridgeMessageType::Hello, payload);
        assert_eq!(frame.len(), BRIDGE_HEADER_LEN + payload.len());
        let hdr_bytes: [u8; BRIDGE_HEADER_LEN] = frame[..BRIDGE_HEADER_LEN].try_into().unwrap();
        let hdr = decode_bridge_header(&hdr_bytes);
        assert_eq!(validate_bridge_header(&hdr).unwrap(), BridgeMessageType::Hello);
        assert_eq!(&frame[BRIDGE_HEADER_LEN..], payload);
    }

    #[test]
    fn rejects_bad_magic_and_oversized_payload() {
        let bad_magic = BridgeFrameHeader {
            magic: 0xDEAD_BEEF,
            version: 1,
            message_type: 1,
            payload_size: 0,
        };
        assert!(validate_bridge_header(&bad_magic).is_err());

        let too_big = BridgeFrameHeader {
            magic: BRIDGE_MAGIC,
            version: 1,
            message_type: 3,
            payload_size: MAX_BRIDGE_PAYLOAD_BYTES + 1,
        };
        assert!(validate_bridge_header(&too_big).is_err());
    }

    #[test]
    fn constant_time_token_comparison() {
        assert!(constant_time_eq("secret123", "secret123"));
        assert!(!constant_time_eq("secret123", "secret124"));
        assert!(!constant_time_eq("short", "longer"));
    }

    #[cfg(unix)]
    #[test]
    fn unix_socket_auth_and_health_check() {
        let stamp = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let dir = std::env::temp_dir().join(format!("gupt_ipc_test_{stamp}"));
        let cfg = BridgeConfig {
            socket_path: dir.join("bridge.sock"),
            token_file_path: dir.join("bridge.token"),
            fixed_token: Some("test-token-42".to_string()),
            io_timeout: Duration::from_secs(2),
        };
        let mut bridge = UnixSocketBridge::new(cfg.clone());
        bridge.set_status_callback(Arc::new(|| BridgeStatusSnapshot {
            session_connected: true,
            has_frame: true,
            frame_width: 1440,
            frame_height: 900,
            transport: "webrtc".to_string(),
        }));
        bridge.start().unwrap();

        let mut client = UnixStream::connect(&cfg.socket_path).unwrap();
        let hello = encode_bridge_frame(BridgeMessageType::Hello, br#"{"token":"test-token-42"}"#);
        client.write_all(&hello).unwrap();
        let mut hdr = [0u8; BRIDGE_HEADER_LEN];
        client.read_exact(&mut hdr).unwrap();
        let parsed = decode_bridge_header(&hdr);
        assert_eq!(parsed.message_type, BridgeMessageType::Hello as u16);
        let mut body = vec![0u8; parsed.payload_size as usize];
        client.read_exact(&mut body).unwrap();
        let val: serde_json::Value = serde_json::from_slice(&body).unwrap();
        assert_eq!(val["ok"], true);
        assert_eq!(val["session_connected"], true);
        assert!(val["client_pid"].as_u64().unwrap_or(0) > 0);

        let hc = encode_bridge_frame(BridgeMessageType::HealthCheck, b"{}");
        client.write_all(&hc).unwrap();
        client.read_exact(&mut hdr).unwrap();
        let parsed = decode_bridge_header(&hdr);
        assert_eq!(parsed.message_type, BridgeMessageType::HealthCheck as u16);
        let mut body = vec![0u8; parsed.payload_size as usize];
        client.read_exact(&mut body).unwrap();
        let val: serde_json::Value = serde_json::from_slice(&body).unwrap();
        assert_eq!(val["transport"], "webrtc");
        assert_eq!(val["frame_width"], 1440);

        bridge.stop();
        let _ = fs::remove_dir_all(&dir);
    }
}
