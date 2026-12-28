use crate::ipc_bridge::{generate_random_hex_token, gupt_support_dir};
use serde::Serialize;
use std::fs::{self, OpenOptions};
use std::io::{Read, Write};
use std::net::{SocketAddr, TcpStream};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::{
    atomic::{AtomicBool, AtomicU32, Ordering},
    Arc, Condvar, Mutex,
};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum BackendState {
    Stopped,
    Starting,
    ReadyManaged,
    ReadyExternal,
    Restarting,
    Failed,
}

#[derive(Debug, Clone, Serialize)]
pub struct BackendStatusInfo {
    pub state: BackendState,
    pub message: String,
    pub port: u16,
    pub owns_backend: bool,
    pub restart_count: u32,
}

#[derive(Debug, Clone)]
pub struct BackendManagerConfig {
    pub port: u16,
    pub startup_timeout: Duration,
    pub health_interval: Duration,
    pub shutdown_timeout: Duration,
    pub max_restarts: u32,
    pub command_override: Option<Vec<String>>,
    pub working_dir_override: Option<PathBuf>,
    pub log_file_path: Option<PathBuf>,
    pub token_file_path: Option<PathBuf>,
    pub socket_path: Option<PathBuf>,
}

impl Default for BackendManagerConfig {
    fn default() -> Self {
        let support = gupt_support_dir();
        Self {
            port: 8765,
            startup_timeout: Duration::from_secs(30),
            health_interval: Duration::from_millis(1500),
            shutdown_timeout: Duration::from_secs(3),
            max_restarts: 5,
            command_override: None,
            working_dir_override: None,
            log_file_path: Some(support.join("logs").join("ai_backend.log")),
            token_file_path: Some(support.join("bridge.token")),
            socket_path: Some(support.join("bridge.sock")),
        }
    }
}

pub struct BackendLaunchSpec {
    pub program: String,
    pub args: Vec<String>,
    pub work_dir: Option<PathBuf>,
}

pub fn discover_backend_launch_spec(port: u16) -> Option<BackendLaunchSpec> {
    if let Ok(raw) = std::env::var("GUPT_AI_BACKEND_CMD") {
        let parts: Vec<String> = raw
            .split_whitespace()
            .map(|s| s.to_string())
            .collect();
        if let Some((prog, rest)) = parts.split_first() {
            let mut args: Vec<String> = rest.to_vec();
            args.push("--backend-only".to_string());
            args.push("--port".to_string());
            args.push(port.to_string());
            return Some(BackendLaunchSpec {
                program: prog.clone(),
                args,
                work_dir: None,
            });
        }
    }

    let exe_dir = std::env::current_exe()
        .ok()
        .and_then(|p| p.parent().map(|d| d.to_path_buf()));

    if let Some(dir) = exe_dir.as_ref() {
        // Packaged macOS bundle layout: Gupt.app/Contents/Resources/AIInterviewAssistant/AIInterviewAssistant
        let bundle_bin = dir
            .parent()
            .map(|p| p.join("Resources").join("AIInterviewAssistant").join("AIInterviewAssistant"));
        if let Some(bin) = bundle_bin {
            if bin.is_file() {
                let work_dir = bin.parent().map(|d| d.to_path_buf());
                return Some(BackendLaunchSpec {
                    program: bin.to_string_lossy().to_string(),
                    args: vec!["--backend-only".to_string(), "--port".to_string(), port.to_string()],
                    work_dir,
                });
            }
        }

        let sidecar = dir.join("AIInterviewAssistant").join("AIInterviewAssistant");
        if sidecar.is_file() {
            let work_dir = sidecar.parent().map(|d| d.to_path_buf());
            return Some(BackendLaunchSpec {
                program: sidecar.to_string_lossy().to_string(),
                args: vec!["--backend-only".to_string(), "--port".to_string(), port.to_string()],
                work_dir,
            });
        }
    }

    // Walk up from current executable and cwd looking for ai-interview-assistant/.venv/bin/python
    let mut roots: Vec<PathBuf> = Vec::new();
    if let Some(dir) = exe_dir {
        roots.push(dir);
    }
    if let Ok(cwd) = std::env::current_dir() {
        roots.push(cwd);
    }
    for root in roots {
        let mut probe: Option<&Path> = Some(root.as_path());
        for _ in 0..8 {
            let Some(cur) = probe else { break };
            let candidate_dir = cur.join("ai-interview-assistant");
            for py_rel in [".venv/bin/python3", ".venv/bin/python"] {
                let py = candidate_dir.join(py_rel);
                if py.is_file() {
                    return Some(BackendLaunchSpec {
                        program: py.to_string_lossy().to_string(),
                        args: vec![
                            "-m".to_string(),
                            "desktop.main".to_string(),
                            "--backend-only".to_string(),
                            "--port".to_string(),
                            port.to_string(),
                        ],
                        work_dir: Some(candidate_dir),
                    });
                }
            }
            probe = cur.parent();
        }
    }
    None
}

pub fn has_backend_companion(port: u16) -> bool {
    discover_backend_launch_spec(port).is_some()
}

fn decode_chunked_body(raw: &str) -> String {
    let mut out = String::new();
    let bytes = raw.as_bytes();
    let mut pos = 0;
    while pos < bytes.len() {
        let Some(rel_end) = raw[pos..].find("\r\n") else {
            break;
        };
        let size_line = raw[pos..pos + rel_end].trim();
        let size_hex = size_line.split(';').next().unwrap_or("").trim();
        let Ok(chunk_len) = usize::from_str_radix(size_hex, 16) else {
            return raw.to_string();
        };
        pos += rel_end + 2;
        if chunk_len == 0 {
            break;
        }
        if pos + chunk_len > bytes.len() {
            out.push_str(&raw[pos..]);
            break;
        }
        out.push_str(&raw[pos..pos + chunk_len]);
        pos += chunk_len;
        if raw[pos..].starts_with("\r\n") {
            pos += 2;
        }
    }
    out
}

pub fn loopback_http_request(
    port: u16,
    method: &str,
    path: &str,
    extra_headers: &[(&str, &str)],
    body: Option<&[u8]>,
    timeout: Duration,
) -> Result<(u16, String), String> {
    let addr: SocketAddr = ([127, 0, 0, 1], port).into();
    let mut stream = TcpStream::connect_timeout(&addr, timeout)
        .map_err(|e| format!("failed to connect to AI backend on 127.0.0.1:{port}: {e}"))?;
    let _ = stream.set_read_timeout(Some(timeout));
    let _ = stream.set_write_timeout(Some(timeout));

    let payload = body.unwrap_or(&[]);
    let mut req = format!("{method} {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nConnection: close\r\n");
    for (k, v) in extra_headers {
        req.push_str(k);
        req.push_str(": ");
        req.push_str(v);
        req.push_str("\r\n");
    }
    if !payload.is_empty() {
        req.push_str(&format!("Content-Length: {}\r\n", payload.len()));
    }
    req.push_str("\r\n");

    stream
        .write_all(req.as_bytes())
        .map_err(|e| format!("HTTP request write failed: {e}"))?;
    if !payload.is_empty() {
        stream
            .write_all(payload)
            .map_err(|e| format!("HTTP body write failed: {e}"))?;
    }
    let _ = stream.flush();

    let mut raw = Vec::new();
    stream
        .read_to_end(&mut raw)
        .map_err(|e| format!("HTTP response read failed: {e}"))?;
    let text = String::from_utf8_lossy(&raw);
    let (head, resp_body) = text.split_once("\r\n\r\n").unwrap_or((text.as_ref(), ""));
    let status_line = head.lines().next().unwrap_or("");
    let status = status_line
        .split_whitespace()
        .nth(1)
        .and_then(|s| s.parse::<u16>().ok())
        .ok_or_else(|| format!("invalid HTTP status line: {status_line}"))?;

    let is_chunked = head.lines().any(|line| {
        if let Some((k, v)) = line.split_once(':') {
            k.trim().eq_ignore_ascii_case("transfer-encoding")
                && v.to_ascii_lowercase().contains("chunked")
        } else {
            false
        }
    });
    let final_body = if is_chunked {
        decode_chunked_body(resp_body)
    } else {
        resp_body.to_string()
    };

    Ok((status, final_body))
}

pub fn probe_health_loopback(port: u16, timeout: Duration) -> bool {
    matches!(
        loopback_http_request(port, "GET", "/health", &[], None, timeout),
        Ok((200, _))
    )
}

pub fn send_authorized_shutdown_loopback(port: u16, token: &str, timeout: Duration) -> bool {
    if token.is_empty() {
        return false;
    }
    matches!(
        loopback_http_request(
            port,
            "POST",
            "/api/system/shutdown",
            &[("X-Gupt-Shutdown-Token", token)],
            None,
            timeout,
        ),
        Ok((200, _))
    )
}

#[derive(Clone)]
struct SharedBackendState {
    state: BackendState,
    message: String,
    child: Option<Arc<Mutex<Option<Child>>>>,
    shutdown_token: String,
}

pub struct BackendProcessManager {
    config: BackendManagerConfig,
    shared: Arc<Mutex<SharedBackendState>>,
    stop_requested: Arc<AtomicBool>,
    wake_signal: Arc<(Mutex<bool>, Condvar)>,
    owns_backend: Arc<AtomicBool>,
    restart_count: Arc<AtomicU32>,
    worker: Option<JoinHandle<()>>,
}

impl BackendProcessManager {
    pub fn new(config: BackendManagerConfig) -> Self {
        Self {
            config,
            shared: Arc::new(Mutex::new(SharedBackendState {
                state: BackendState::Stopped,
                message: "Stopped".to_string(),
                child: None,
                shutdown_token: String::new(),
            })),
            stop_requested: Arc::new(AtomicBool::new(false)),
            wake_signal: Arc::new((Mutex::new(false), Condvar::new())),
            owns_backend: Arc::new(AtomicBool::new(false)),
            restart_count: Arc::new(AtomicU32::new(0)),
            worker: None,
        }
    }

    pub fn status(&self) -> BackendStatusInfo {
        let (state, message) = match self.shared.lock() {
            Ok(s) => (s.state, s.message.clone()),
            Err(_) => (BackendState::Failed, "Backend state lock poisoned".to_string()),
        };
        BackendStatusInfo {
            state,
            message,
            port: self.config.port,
            owns_backend: self.owns_backend.load(Ordering::SeqCst),
            restart_count: self.restart_count.load(Ordering::SeqCst),
        }
    }

    pub fn start(&mut self) {
        if self.worker.is_some() {
            return;
        }
        self.stop_requested.store(false, Ordering::SeqCst);
        if let Ok(mut flag) = self.wake_signal.0.lock() {
            *flag = false;
        }
        let cfg = self.config.clone();
        let shared = Arc::clone(&self.shared);
        let stop_req = Arc::clone(&self.stop_requested);
        let wake = Arc::clone(&self.wake_signal);
        let owns = Arc::clone(&self.owns_backend);
        let restarts = Arc::clone(&self.restart_count);

        self.worker = Some(thread::spawn(move || {
            monitor_loop(cfg, shared, stop_req, wake, owns, restarts);
        }));
    }

    pub fn stop(&mut self) {
        self.stop_requested.store(true, Ordering::SeqCst);
        if let Ok(mut flag) = self.wake_signal.0.lock() {
            *flag = true;
            self.wake_signal.1.notify_all();
        }
        if let Some(handle) = self.worker.take() {
            let _ = handle.join();
        }
        terminate_owned_child(&self.config, &self.shared, &self.owns_backend, true);
        set_state(&self.shared, &self.config.log_file_path, BackendState::Stopped, "Stopped");
    }
}

impl Drop for BackendProcessManager {
    fn drop(&mut self) {
        self.stop();
    }
}

fn append_log(log_path: &Option<PathBuf>, line: &str) {
    let Some(path) = log_path else { return };
    if let Some(parent) = path.parent() {
        let _ = fs::create_dir_all(parent);
    }
    if let Ok(mut f) = OpenOptions::new().create(true).append(true).open(path) {
        let ts = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);
        let _ = writeln!(f, "[{ts}] [GuptLifecycle] {line}");
    }
}

fn set_state(
    shared: &Mutex<SharedBackendState>,
    log_path: &Option<PathBuf>,
    state: BackendState,
    message: &str,
) {
    if let Ok(mut s) = shared.lock() {
        s.state = state;
        s.message = message.to_string();
    }
    append_log(log_path, message);
}

fn spawn_backend_child(
    cfg: &BackendManagerConfig,
    shared: &Mutex<SharedBackendState>,
) -> Result<Arc<Mutex<Option<Child>>>, String> {
    let spec = if let Some(ref custom) = cfg.command_override {
        let (prog, rest) = custom
            .split_first()
            .ok_or_else(|| "Empty backend command override".to_string())?;
        BackendLaunchSpec {
            program: prog.clone(),
            args: rest.to_vec(),
            work_dir: cfg.working_dir_override.clone(),
        }
    } else {
        discover_backend_launch_spec(cfg.port)
            .ok_or_else(|| "Could not locate AI backend executable or .venv Python.".to_string())?
    };

    let shutdown_token = generate_random_hex_token(32);
    let mut cmd = Command::new(&spec.program);
    cmd.args(&spec.args)
        .env("GUPT_BACKEND_SHUTDOWN_TOKEN", &shutdown_token)
        .env("AI_ASSISTANT_EXTERNAL_BACKEND", "0")
        .stdin(Stdio::null());

    if let Some(ref token_path) = cfg.token_file_path {
        cmd.env("GUPT_TOKEN_PATH", token_path);
    }
    if let Some(ref sock_path) = cfg.socket_path {
        cmd.env("GUPT_BRIDGE_SOCKET", sock_path);
    }
    if let Some(ref wd) = spec.work_dir {
        cmd.current_dir(wd);
    }

    if let Some(ref log_path) = cfg.log_file_path {
        if let Some(parent) = log_path.parent() {
            let _ = fs::create_dir_all(parent);
        }
        if let Ok(out_file) = OpenOptions::new().create(true).append(true).open(log_path) {
            if let Ok(err_file) = out_file.try_clone() {
                cmd.stdout(Stdio::from(out_file));
                cmd.stderr(Stdio::from(err_file));
            }
        }
    }

    #[cfg(unix)]
    {
        use std::os::unix::process::CommandExt;
        cmd.process_group(0);
    }

    let child = cmd
        .spawn()
        .map_err(|e| format!("Failed to spawn AI backend ({}): {e}", spec.program))?;
    let child_arc = Arc::new(Mutex::new(Some(child)));

    if let Ok(mut s) = shared.lock() {
        s.shutdown_token = shutdown_token;
        s.child = Some(Arc::clone(&child_arc));
    }
    Ok(child_arc)
}

fn child_has_exited(child_arc: &Arc<Mutex<Option<Child>>>) -> bool {
    let Ok(mut guard) = child_arc.lock() else {
        return true;
    };
    let Some(child) = guard.as_mut() else {
        return true;
    };
    matches!(child.try_wait(), Ok(Some(_)) | Err(_))
}

fn terminate_owned_child(
    cfg: &BackendManagerConfig,
    shared: &Mutex<SharedBackendState>,
    owns_backend: &AtomicBool,
    allow_graceful_http: bool,
) {
    if !owns_backend.load(Ordering::SeqCst) {
        return;
    }
    let (child_opt, token) = match shared.lock() {
        Ok(mut s) => (s.child.take(), std::mem::take(&mut s.shutdown_token)),
        Err(_) => (None, String::new()),
    };
    owns_backend.store(false, Ordering::SeqCst);

    let Some(child_arc) = child_opt else { return };
    if allow_graceful_http && !token.is_empty() {
        let _ = send_authorized_shutdown_loopback(cfg.port, &token, Duration::from_secs(2));
    }

    let deadline = Instant::now() + cfg.shutdown_timeout;
    let Ok(mut guard) = child_arc.lock() else { return };
    let Some(child) = guard.as_mut() else { return };

    while Instant::now() < deadline {
        if matches!(child.try_wait(), Ok(Some(_)) | Err(_)) {
            return;
        }
        thread::sleep(Duration::from_millis(50));
    }

    #[cfg(unix)]
    {
        extern "C" {
            fn kill(pid: i32, sig: i32) -> i32;
        }
        const SIGTERM: i32 = 15;
        const SIGKILL: i32 = 9;
        let pgid = -(child.id() as i32);
        unsafe {
            kill(pgid, SIGTERM);
        }
        thread::sleep(Duration::from_millis(150));
        if matches!(child.try_wait(), Ok(None)) {
            unsafe {
                kill(pgid, SIGKILL);
            }
        }
    }
    let _ = child.kill();
    let _ = child.wait();
}

fn wait_for_health(
    port: u16,
    timeout: Duration,
    stop_requested: &AtomicBool,
    child_opt: Option<&Arc<Mutex<Option<Child>>>>,
) -> bool {
    let deadline = Instant::now() + timeout;
    while Instant::now() < deadline && !stop_requested.load(Ordering::SeqCst) {
        if let Some(child_arc) = child_opt {
            if child_has_exited(child_arc) {
                return false;
            }
        }
        if probe_health_loopback(port, Duration::from_millis(800)) {
            return true;
        }
        thread::sleep(Duration::from_millis(250));
    }
    false
}

fn monitor_loop(
    cfg: BackendManagerConfig,
    shared: Arc<Mutex<SharedBackendState>>,
    stop_requested: Arc<AtomicBool>,
    wake_signal: Arc<(Mutex<bool>, Condvar)>,
    owns_backend: Arc<AtomicBool>,
    restart_count: Arc<AtomicU32>,
) {
    set_state(&shared, &cfg.log_file_path, BackendState::Starting, "Starting AI backend...");

    if probe_health_loopback(cfg.port, Duration::from_millis(800)) {
        owns_backend.store(false, Ordering::SeqCst);
        set_state(
            &shared,
            &cfg.log_file_path,
            BackendState::ReadyExternal,
            &format!("Connected to existing AI backend on 127.0.0.1:{}", cfg.port),
        );
    } else {
        match spawn_backend_child(&cfg, &shared) {
            Ok(child_arc) => {
                owns_backend.store(true, Ordering::SeqCst);
                if wait_for_health(cfg.port, cfg.startup_timeout, &stop_requested, Some(&child_arc)) {
                    set_state(
                        &shared,
                        &cfg.log_file_path,
                        BackendState::ReadyManaged,
                        &format!("AI backend ready on 127.0.0.1:{}", cfg.port),
                    );
                } else if !stop_requested.load(Ordering::SeqCst) {
                    terminate_owned_child(&cfg, &shared, &owns_backend, false);
                    set_state(
                        &shared,
                        &cfg.log_file_path,
                        BackendState::Failed,
                        "AI backend failed health check during startup.",
                    );
                    return;
                } else {
                    return;
                }
            }
            Err(err) => {
                set_state(&shared, &cfg.log_file_path, BackendState::Failed, &err);
                return;
            }
        }
    }

    while !stop_requested.load(Ordering::SeqCst) {
        if let Ok(guard) = wake_signal.0.lock() {
            if !*guard {
                let _ = wake_signal.1.wait_timeout(guard, cfg.health_interval);
            }
        }
        if stop_requested.load(Ordering::SeqCst) {
            break;
        }
        if probe_health_loopback(cfg.port, Duration::from_millis(1000)) {
            continue;
        }

        if !owns_backend.load(Ordering::SeqCst) {
            set_state(
                &shared,
                &cfg.log_file_path,
                BackendState::Failed,
                "External AI backend stopped responding.",
            );
            return;
        }

        let count = restart_count.fetch_add(1, Ordering::SeqCst) + 1;
        if count > cfg.max_restarts {
            set_state(
                &shared,
                &cfg.log_file_path,
                BackendState::Failed,
                &format!("AI backend exceeded max restarts ({}).", cfg.max_restarts),
            );
            return;
        }

        set_state(
            &shared,
            &cfg.log_file_path,
            BackendState::Restarting,
            &format!("Restarting AI backend ({count}/{})...", cfg.max_restarts),
        );
        terminate_owned_child(&cfg, &shared, &owns_backend, false);
        match spawn_backend_child(&cfg, &shared) {
            Ok(child_arc) => {
                owns_backend.store(true, Ordering::SeqCst);
                if wait_for_health(cfg.port, cfg.startup_timeout, &stop_requested, Some(&child_arc)) {
                    set_state(
                        &shared,
                        &cfg.log_file_path,
                        BackendState::ReadyManaged,
                        &format!("AI backend restarted on 127.0.0.1:{}", cfg.port),
                    );
                } else {
                    terminate_owned_child(&cfg, &shared, &owns_backend, false);
                }
            }
            Err(err) => {
                set_state(&shared, &cfg.log_file_path, BackendState::Failed, &err);
                return;
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::net::TcpListener;

    #[test]
    fn loopback_health_and_authorized_shutdown() {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();

        let server = thread::spawn(move || {
            // 1. Health check
            if let Ok((mut s, _)) = listener.accept() {
                let mut buf = [0u8; 512];
                let _ = s.read(&mut buf);
                let _ = s.write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
            }
            // 2. Unauthorized shutdown
            if let Ok((mut s, _)) = listener.accept() {
                let mut buf = [0u8; 512];
                let n = s.read(&mut buf).unwrap_or(0);
                let req = String::from_utf8_lossy(&buf[..n]);
                if req.contains("X-Gupt-Shutdown-Token: good-token") {
                    let _ = s.write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
                } else {
                    let _ = s.write_all(b"HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n");
                }
            }
            // 3. Authorized shutdown
            if let Ok((mut s, _)) = listener.accept() {
                let mut buf = [0u8; 512];
                let n = s.read(&mut buf).unwrap_or(0);
                let req = String::from_utf8_lossy(&buf[..n]);
                if req.contains("X-Gupt-Shutdown-Token: good-token") {
                    let _ = s.write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
                } else {
                    let _ = s.write_all(b"HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n");
                }
            }
        });

        assert!(probe_health_loopback(port, Duration::from_secs(1)));
        assert!(!send_authorized_shutdown_loopback(port, "wrong-token", Duration::from_secs(1)));
        assert!(send_authorized_shutdown_loopback(port, "good-token", Duration::from_secs(1)));
        server.join().unwrap();
    }

    #[test]
    fn decodes_chunked_http_responses() {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        let server = thread::spawn(move || {
            if let Ok((mut s, _)) = listener.accept() {
                let mut buf = [0u8; 512];
                let _ = s.read(&mut buf);
                let resp = b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n7\r\n{\"ok\": \r\n5\r\ntrue}\r\n0\r\n\r\n";
                let _ = s.write_all(resp);
            }
        });
        let (status, body) = loopback_http_request(port, "GET", "/test", &[], None, Duration::from_secs(1)).unwrap();
        assert_eq!(status, 200);
        assert_eq!(body, "{\"ok\": true}");
        server.join().unwrap();
    }
}
