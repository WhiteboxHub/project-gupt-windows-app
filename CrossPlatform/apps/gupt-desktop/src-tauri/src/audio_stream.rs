use base64::{engine::general_purpose, Engine as _};
use serde::Serialize;
use std::ffi::CStr;
use std::sync::{
    atomic::{AtomicBool, Ordering},
    Arc,
};
use std::thread::{self, JoinHandle};
use std::time::Duration;
use tauri::{AppHandle, Emitter};

#[cfg(target_os = "macos")]
extern "C" {
    fn gupt_audio_stream_start(include_mic: bool, include_system: bool) -> bool;
    fn gupt_audio_stream_stop();
    fn gupt_audio_stream_pull(out_pcm: *mut i16, max_frames: u32) -> u32;
    fn gupt_audio_stream_notes() -> *const std::ffi::c_char;
    fn gupt_audio_play_pcm(
        sample_rate: u32,
        channels: u16,
        bits_per_sample: u16,
        pcm_bytes: *const u8,
        byte_len: u32,
    ) -> bool;
    fn gupt_audio_play_stop();
}

#[derive(Clone, Serialize)]
pub struct HostAudioChunkEvent {
    pub sample_rate: u32,
    pub channels: u16,
    pub bits_per_sample: u16,
    pub pcm_base64: String,
}

pub struct RemoteAudioStreamer {
    running: Arc<AtomicBool>,
    worker: Option<JoinHandle<()>>,
}

impl Default for RemoteAudioStreamer {
    fn default() -> Self {
        Self::new()
    }
}

impl RemoteAudioStreamer {
    pub fn new() -> Self {
        Self {
            running: Arc::new(AtomicBool::new(false)),
            worker: None,
        }
    }

    #[cfg(target_os = "macos")]
    pub fn start(
        &mut self,
        app: AppHandle,
        include_mic: bool,
        include_system: bool,
    ) -> Result<String, String> {
        if self.running.load(Ordering::SeqCst) {
            return Ok(unsafe {
                let p = gupt_audio_stream_notes();
                if p.is_null() {
                    String::new()
                } else {
                    CStr::from_ptr(p).to_string_lossy().into_owned()
                }
            });
        }
        let ok = unsafe { gupt_audio_stream_start(include_mic, include_system) };
        let notes = unsafe {
            let p = gupt_audio_stream_notes();
            if p.is_null() {
                String::new()
            } else {
                CStr::from_ptr(p).to_string_lossy().into_owned()
            }
        };
        if !ok {
            return Err(if notes.is_empty() {
                "No audio capture source available for remote audio streaming.".to_string()
            } else {
                notes
            });
        }

        self.running.store(true, Ordering::SeqCst);
        let running = Arc::clone(&self.running);
        self.worker = Some(thread::spawn(move || {
            const CHUNK_FRAMES: u32 = 1920; // 40ms @ 48kHz
            let mut pcm = vec![0i16; (CHUNK_FRAMES * 2) as usize];
            while running.load(Ordering::SeqCst) {
                let got = unsafe { gupt_audio_stream_pull(pcm.as_mut_ptr(), CHUNK_FRAMES) };
                if got > 0 {
                    let sample_count = (got as usize) * 2;
                    let mut bytes = Vec::with_capacity(sample_count * 2);
                    for &s in &pcm[..sample_count] {
                        bytes.extend_from_slice(&s.to_le_bytes());
                    }
                    let _ = app.emit(
                        "gupt-host-audio-chunk",
                        HostAudioChunkEvent {
                            sample_rate: 48000,
                            channels: 2,
                            bits_per_sample: 16,
                            pcm_base64: general_purpose::STANDARD.encode(&bytes),
                        },
                    );
                }
                thread::sleep(Duration::from_millis(20));
            }
        }));
        Ok(notes)
    }

    #[cfg(not(target_os = "macos"))]
    pub fn start(
        &mut self,
        _app: AppHandle,
        _include_mic: bool,
        _include_system: bool,
    ) -> Result<String, String> {
        Err("Native macOS remote audio streaming is only supported on macOS.".to_string())
    }

    pub fn stop(&mut self) {
        self.running.store(false, Ordering::SeqCst);
        if let Some(handle) = self.worker.take() {
            let _ = handle.join();
        }
        #[cfg(target_os = "macos")]
        unsafe {
            gupt_audio_stream_stop();
        }
    }
}

impl Drop for RemoteAudioStreamer {
    fn drop(&mut self) {
        self.stop();
    }
}

pub fn play_pcm(sample_rate: u32, channels: u16, bits_per_sample: u16, pcm_bytes: &[u8]) -> bool {
    #[cfg(target_os = "macos")]
    unsafe {
        return gupt_audio_play_pcm(
            sample_rate,
            channels,
            bits_per_sample,
            pcm_bytes.as_ptr(),
            pcm_bytes.len() as u32,
        );
    }
    #[cfg(not(target_os = "macos"))]
    {
        let _ = (sample_rate, channels, bits_per_sample, pcm_bytes);
        false
    }
}

pub fn stop_playback() {
    #[cfg(target_os = "macos")]
    unsafe {
        gupt_audio_play_stop();
    }
}
