use crate::screenshot_service::ScreenshotService;
use serde::Serialize;
use std::ffi::{CStr, CString};
use std::fs;
use std::path::PathBuf;
use std::sync::{
    atomic::{AtomicBool, Ordering},
    Arc, Mutex,
};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

const DEFAULT_REC_FPS: u32 = 15;
const SAMPLE_RATE: u64 = 48_000;

#[cfg(target_os = "macos")]
extern "C" {
    fn gupt_mic_permission_status() -> i32;
    fn gupt_mic_permission_request();
    fn gupt_rec_start(
        mp4_path: *const std::ffi::c_char,
        width: u32,
        height: u32,
        fps: u32,
        audio_mode: i32,
    ) -> bool;
    fn gupt_rec_write_bgra(bgra: *const u8, width: u32, height: u32) -> bool;
    fn gupt_rec_write_audio_pump(frames: u32) -> bool;
    fn gupt_rec_stop() -> bool;
    fn gupt_rec_has_audio() -> bool;
    fn gupt_rec_video_frames() -> u64;
    fn gupt_rec_audio_frames() -> u64;
    fn gupt_rec_last_error() -> *const std::ffi::c_char;
    fn gupt_rec_audio_notes() -> *const std::ffi::c_char;
    fn gupt_rec_banner_show(show: bool);
}

#[derive(Debug, Clone, Serialize)]
pub struct RecordingStatus {
    pub active: bool,
    pub path: String,
    pub width: u32,
    pub height: u32,
    pub duration_sec: f64,
    pub video_frames: u64,
    pub audio_frames: u64,
    pub audio_mode: i32,
    pub has_audio: bool,
    pub notes: String,
    pub last_error: String,
}

impl Default for RecordingStatus {
    fn default() -> Self {
        Self {
            active: false,
            path: String::new(),
            width: 0,
            height: 0,
            duration_sec: 0.0,
            video_frames: 0,
            audio_frames: 0,
            audio_mode: 3,
            has_audio: false,
            notes: String::new(),
            last_error: String::new(),
        }
    }
}

pub fn recordings_dir() -> PathBuf {
    if let Ok(home) = std::env::var("HOME") {
        let downloads = PathBuf::from(&home).join("Downloads").join("Gupt");
        if fs::create_dir_all(&downloads).is_ok() {
            return downloads;
        }
        let movies = PathBuf::from(&home).join("Movies").join("Gupt");
        if fs::create_dir_all(&movies).is_ok() {
            return movies;
        }
    }
    let tmp = std::env::temp_dir().join("Gupt");
    let _ = fs::create_dir_all(&tmp);
    tmp
}

pub fn timestamp_mp4_path() -> PathBuf {
    let secs = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    // Format YYYY-MM-DD HH-MM-SS via UTC-safe libc gmtime/localtime substitute
    let filename = format_local_timestamp(secs);
    recordings_dir().join(format!("{filename}.mp4"))
}

fn format_local_timestamp(epoch_secs: u64) -> String {
    #[cfg(unix)]
    {
        #[repr(C)]
        struct Tm {
            tm_sec: i32,
            tm_min: i32,
            tm_hour: i32,
            tm_mday: i32,
            tm_mon: i32,
            tm_year: i32,
            tm_wday: i32,
            tm_yday: i32,
            tm_isdst: i32,
            tm_gmtoff: isize,
            tm_zone: *const std::ffi::c_char,
        }
        extern "C" {
            fn localtime_r(timep: *const isize, result: *mut Tm) -> *mut Tm;
        }
        let t = epoch_secs as isize;
        let mut tm = Tm {
            tm_sec: 0,
            tm_min: 0,
            tm_hour: 0,
            tm_mday: 0,
            tm_mon: 0,
            tm_year: 0,
            tm_wday: 0,
            tm_yday: 0,
            tm_isdst: 0,
            tm_gmtoff: 0,
            tm_zone: std::ptr::null(),
        };
        unsafe {
            if !localtime_r(&t, &mut tm).is_null() {
                return format!(
                    "{:04}-{:02}-{:02} {:02}-{:02}-{:02}",
                    tm.tm_year + 1900,
                    tm.tm_mon + 1,
                    tm.tm_mday,
                    tm.tm_hour,
                    tm.tm_min,
                    tm.tm_sec
                );
            }
        }
    }
    format!("gupt-{epoch_secs}")
}

#[cfg(target_os = "macos")]
fn cstr_to_string(ptr: *const std::ffi::c_char) -> String {
    if ptr.is_null() {
        return String::new();
    }
    unsafe { CStr::from_ptr(ptr).to_string_lossy().into_owned() }
}

pub fn mic_permission_status() -> &'static str {
    #[cfg(target_os = "macos")]
    {
        match unsafe { gupt_mic_permission_status() } {
            3 => "authorized",
            2 => "denied",
            1 => "restricted",
            _ => "not_determined",
        }
    }
    #[cfg(not(target_os = "macos"))]
    {
        "authorized"
    }
}

pub fn request_mic_permission() {
    #[cfg(target_os = "macos")]
    unsafe {
        gupt_mic_permission_request();
    }
}

pub fn set_recording_notice(show: bool) {
    #[cfg(target_os = "macos")]
    unsafe {
        gupt_rec_banner_show(show);
    }
    #[cfg(not(target_os = "macos"))]
    {
        let _ = show;
    }
}

pub fn rgba_or_rgb_to_bgra(rgb: &[u8], width: u32, height: u32) -> Vec<u8> {
    let count = (width as usize) * (height as usize);
    let mut bgra = vec![0u8; count * 4];
    for i in 0..count {
        let s = i * 3;
        let d = i * 4;
        bgra[d] = rgb[s + 2];
        bgra[d + 1] = rgb[s + 1];
        bgra[d + 2] = rgb[s];
        bgra[d + 3] = 255;
    }
    bgra
}

pub struct SessionRecorder {
    active: Arc<AtomicBool>,
    status: Arc<Mutex<RecordingStatus>>,
    worker: Option<JoinHandle<()>>,
    audio_worker: Option<JoinHandle<()>>,
}

impl Default for SessionRecorder {
    fn default() -> Self {
        Self::new()
    }
}

impl SessionRecorder {
    pub fn new() -> Self {
        Self {
            active: Arc::new(AtomicBool::new(false)),
            status: Arc::new(Mutex::new(RecordingStatus::default())),
            worker: None,
            audio_worker: None,
        }
    }

    pub fn status(&self) -> RecordingStatus {
        self.status.lock().map(|s| s.clone()).unwrap_or_default()
    }

    #[cfg(target_os = "macos")]
    pub fn start(&mut self, screenshot_svc: ScreenshotService, audio_mode: i32) -> Result<RecordingStatus, String> {
        if self.active.load(Ordering::SeqCst) {
            return Ok(self.status());
        }

        let snap = screenshot_svc.status_snapshot();
        if !snap.session_connected || !snap.has_frame || snap.frame_width < 16 || snap.frame_height < 16 {
            return Err("Connect to a remote session with live video before recording.".to_string());
        }

        let width = snap.frame_width & !1;
        let height = snap.frame_height & !1;
        let path = timestamp_mp4_path();
        let path_str = path.to_string_lossy().to_string();
        let c_path = CString::new(path_str.as_str()).map_err(|e| e.to_string())?;

        let started = unsafe { gupt_rec_start(c_path.as_ptr(), width, height, DEFAULT_REC_FPS, audio_mode) };
        if !started {
            let err = unsafe { cstr_to_string(gupt_rec_last_error()) };
            if let Ok(mut st) = self.status.lock() {
                st.active = false;
                st.last_error = err.clone();
            }
            return Err(if err.is_empty() {
                "Failed to start native macOS MP4 recorder.".to_string()
            } else {
                err
            });
        }

        let has_audio = unsafe { gupt_rec_has_audio() };
        let notes = unsafe { cstr_to_string(gupt_rec_audio_notes()) };
        if let Ok(mut st) = self.status.lock() {
            *st = RecordingStatus {
                active: true,
                path: path_str,
                width,
                height,
                duration_sec: 0.0,
                video_frames: 0,
                audio_frames: 0,
                audio_mode,
                has_audio,
                notes,
                last_error: String::new(),
            };
        }

        self.active.store(true, Ordering::SeqCst);
        let rec_start = Instant::now();

        // Dedicated real-time audio pump thread (decoupled from 1920x1200 JPEG decode / video writes)
        // so audio NEVER falls behind or truncates even when video drops below 10 FPS.
        if has_audio {
            let active_audio = Arc::clone(&self.active);
            self.audio_worker = Some(thread::spawn(move || {
                let mut audio_pushed: u64 = 0;
                while active_audio.load(Ordering::SeqCst) {
                    let target_samples = (rec_start.elapsed().as_secs_f64() * SAMPLE_RATE as f64) as u64;
                    let mut attempts = 0;
                    while active_audio.load(Ordering::SeqCst) && target_samples.saturating_sub(audio_pushed) >= 480 && attempts < 10 {
                        let chunk = target_samples.saturating_sub(audio_pushed).min(4800) as u32;
                        let before = unsafe { gupt_rec_audio_frames() };
                        if !unsafe { gupt_rec_write_audio_pump(chunk) } {
                            break;
                        }
                        let after = unsafe { gupt_rec_audio_frames() };
                        if after > before {
                            audio_pushed += after - before;
                        } else {
                            // AVAssetWriter input temporarily backpressured; retry next tick
                            break;
                        }
                        attempts += 1;
                    }
                    thread::sleep(Duration::from_millis(20));
                }
            }));
        }

        let active_flag = Arc::clone(&self.active);
        let status_arc = Arc::clone(&self.status);

        self.worker = Some(thread::spawn(move || {
            let frame_interval = Duration::from_millis(1000 / DEFAULT_REC_FPS as u64);
            let mut next_tick = rec_start;
            let mut last_seq: u64 = 0;
            let mut cached_bgra: Option<(u32, u32, Vec<u8>)> = None;

            while active_flag.load(Ordering::SeqCst) {
                let elapsed = rec_start.elapsed();

                // Only decode JPEG when a new frame has arrived; reuse BGRA buffer on static frames
                if let Some((seq, fw, fh, bgra)) = screenshot_svc.latest_frame_bgra_if_newer(width, height, last_seq) {
                    last_seq = seq;
                    cached_bgra = Some((fw, fh, bgra));
                }
                if let Some((fw, fh, ref bgra)) = cached_bgra {
                    let _ = unsafe { gupt_rec_write_bgra(bgra.as_ptr(), fw, fh) };
                }

                if let Ok(mut st) = status_arc.lock() {
                    st.duration_sec = elapsed.as_secs_f64();
                    st.video_frames = unsafe { gupt_rec_video_frames() };
                    st.audio_frames = unsafe { gupt_rec_audio_frames() };
                    let err = unsafe { cstr_to_string(gupt_rec_last_error()) };
                    if !err.is_empty() {
                        st.last_error = err;
                    }
                }

                next_tick += frame_interval;
                let sleep_now = next_tick.saturating_duration_since(Instant::now());
                if !sleep_now.is_zero() {
                    thread::sleep(sleep_now);
                } else {
                    next_tick = Instant::now();
                }
            }
        }));

        Ok(self.status())
    }

    #[cfg(not(target_os = "macos"))]
    pub fn start(&mut self, _screenshot_svc: ScreenshotService, _audio_mode: i32) -> Result<RecordingStatus, String> {
        Err("Native AVAssetWriter recording is only supported on macOS.".to_string())
    }

    pub fn stop(&mut self) -> RecordingStatus {
        self.active.store(false, Ordering::SeqCst);
        if let Some(handle) = self.audio_worker.take() {
            let _ = handle.join();
        }
        if let Some(handle) = self.worker.take() {
            let _ = handle.join();
        }
        #[cfg(target_os = "macos")]
        {
            let completed = unsafe { gupt_rec_stop() };
            if let Ok(mut st) = self.status.lock() {
                st.active = false;
                st.video_frames = unsafe { gupt_rec_video_frames() };
                st.audio_frames = unsafe { gupt_rec_audio_frames() };
                if !completed && st.video_frames == 0 {
                    st.last_error = "No video frames were captured; empty MP4 removed.".to_string();
                }
            }
        }
        self.status()
    }
}

impl Drop for SessionRecorder {
    fn drop(&mut self) {
        if self.active.load(Ordering::SeqCst) {
            let _ = self.stop();
        }
    }
}

#[cfg(all(test, target_os = "macos"))]
mod tests {
    use super::*;

    #[test]
    fn native_avassetwriter_writes_valid_mp4_and_removes_empty() {
        // 1. 0-frame recording must cancel and remove file cleanly
        let empty_path = std::env::temp_dir().join("gupt_test_empty.mp4");
        let c_empty = CString::new(empty_path.to_string_lossy().as_ref()).unwrap();
        assert!(unsafe { gupt_rec_start(c_empty.as_ptr(), 320, 240, 15, 0) });
        assert!(!unsafe { gupt_rec_stop() });
        assert!(!empty_path.exists());

        // 2. Multi-frame H.264 MP4 export must succeed and produce a playable non-empty MP4
        let out_path = std::env::temp_dir().join("gupt_test_video.mp4");
        let c_out = CString::new(out_path.to_string_lossy().as_ref()).unwrap();
        assert!(unsafe { gupt_rec_start(c_out.as_ptr(), 320, 240, 15, 0) });
        let mut bgra = vec![0u8; 320 * 240 * 4];
        for i in 0..8 {
            for px in bgra.chunks_exact_mut(4) {
                px[0] = (i * 30) as u8;
                px[1] = 100;
                px[2] = 200;
                px[3] = 255;
            }
            assert!(unsafe { gupt_rec_write_bgra(bgra.as_ptr(), 320, 240) });
            thread::sleep(Duration::from_millis(70));
        }
        assert!(unsafe { gupt_rec_stop() });
        let meta = fs::metadata(&out_path).unwrap();
        assert!(meta.len() > 1000, "MP4 too small: {} bytes", meta.len());
        let bytes = fs::read(&out_path).unwrap();
        assert_eq!(&bytes[4..8], b"ftyp");
        let _ = fs::remove_file(&out_path);
    }
}
