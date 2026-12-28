use crate::ipc_bridge::{
    BridgeScreenshotRequest, BridgeScreenshotResult, BridgeStatusSnapshot,
};
use image::codecs::jpeg::JpegEncoder;
use image::{ColorType, ImageEncoder};
use std::io::Cursor;
use std::sync::{Arc, Mutex};
use std::time::{SystemTime, UNIX_EPOCH};

const MAX_SUPPORTED_DIMENSION: u32 = 7680;

fn crc32_ieee(data: &[u8]) -> u32 {
    let mut crc: u32 = 0xFFFF_FFFF;
    for &b in data {
        crc ^= b as u32;
        for _ in 0..8 {
            let mask = (crc & 1).wrapping_neg();
            crc = (crc >> 1) ^ (0xEDB8_8320 & mask);
        }
    }
    !crc
}

#[allow(dead_code)]
fn adler32(data: &[u8]) -> u32 {
    const MOD_ADLER: u32 = 65521;
    let mut a: u32 = 1;
    let mut b: u32 = 0;
    for &byte in data {
        a = (a + byte as u32) % MOD_ADLER;
        b = (b + a) % MOD_ADLER;
    }
    (b << 16) | a
}

fn write_png_chunk(out: &mut Vec<u8>, chunk_type: &[u8; 4], data: &[u8]) {
    out.extend_from_slice(&(data.len() as u32).to_be_bytes());
    out.extend_from_slice(chunk_type);
    out.extend_from_slice(data);
    let mut crc_input = Vec::with_capacity(4 + data.len());
    crc_input.extend_from_slice(chunk_type);
    crc_input.extend_from_slice(data);
    out.extend_from_slice(&crc32_ieee(&crc_input).to_be_bytes());
}

#[cfg(unix)]
#[link(name = "z")]
extern "C" {
    fn compressBound(source_len: usize) -> usize;
    fn compress2(
        dest: *mut u8,
        dest_len: *mut usize,
        source: *const u8,
        source_len: usize,
        level: i32,
    ) -> i32;
}

fn zlib_compress(raw: &[u8]) -> Option<Vec<u8>> {
    #[cfg(unix)]
    unsafe {
        let mut dest_len = compressBound(raw.len());
        let mut out = vec![0u8; dest_len];
        let rc = compress2(out.as_mut_ptr(), &mut dest_len, raw.as_ptr(), raw.len(), 6);
        if rc == 0 {
            out.truncate(dest_len);
            return Some(out);
        }
    }
    None
}

/// Valid RGB8 PNG encoder compressed with system zlib (fallback to stored deflate blocks).
fn encode_rgb8_png(rgb: &[u8], width: u32, height: u32) -> Result<Vec<u8>, String> {
    let row_bytes = (width as usize)
        .checked_mul(3)
        .ok_or_else(|| "PNG row size overflow".to_string())?;
    let expected = row_bytes
        .checked_mul(height as usize)
        .ok_or_else(|| "PNG buffer size overflow".to_string())?;
    if rgb.len() < expected {
        return Err("RGB buffer smaller than width * height * 3".to_string());
    }

    let mut raw = Vec::with_capacity((row_bytes + 1) * height as usize);
    for y in 0..height as usize {
        raw.push(0); // Filter type: None
        let start = y * row_bytes;
        raw.extend_from_slice(&rgb[start..start + row_bytes]);
    }

    let zlib = if let Some(compressed) = zlib_compress(&raw) {
        compressed
    } else {
        // Fallback: zlib stored deflate blocks (max 65535 bytes each).
        let mut stored = Vec::with_capacity(raw.len() + 64 + (raw.len() / 65535) * 5);
        stored.push(0x78); // CMF: deflate, 32K window
        stored.push(0x01); // FLG: no dict, check bits valid
        let chunks = raw.chunks(65535);
        let total_chunks = chunks.len();
        for (idx, chunk) in chunks.enumerate() {
            let is_final = idx + 1 == total_chunks;
            stored.push(if is_final { 0x01 } else { 0x00 });
            let len = chunk.len() as u16;
            stored.extend_from_slice(&len.to_le_bytes());
            stored.extend_from_slice(&(!len).to_le_bytes());
            stored.extend_from_slice(chunk);
        }
        stored.extend_from_slice(&adler32(&raw).to_be_bytes());
        stored
    };

    let mut out = Vec::with_capacity(8 + 25 + zlib.len() + 24);
    out.extend_from_slice(b"\x89PNG\r\n\x1a\n");

    let mut ihdr = [0u8; 13];
    ihdr[0..4].copy_from_slice(&width.to_be_bytes());
    ihdr[4..8].copy_from_slice(&height.to_be_bytes());
    ihdr[8] = 8; // bit depth
    ihdr[9] = 2; // color type: RGB
    ihdr[10] = 0; // compression
    ihdr[11] = 0; // filter
    ihdr[12] = 0; // interlace
    write_png_chunk(&mut out, b"IHDR", &ihdr);
    write_png_chunk(&mut out, b"IDAT", &zlib);
    write_png_chunk(&mut out, b"IEND", &[]);
    Ok(out)
}

#[derive(Clone, Default)]
struct CachedRemoteFrame {
    session_connected: bool,
    transport: String,
    width: u32,
    height: u32,
    frame_seq: u64,
    jpeg_bytes: Vec<u8>,
}

#[derive(Clone, Default)]
pub struct ScreenshotService {
    inner: Arc<Mutex<CachedRemoteFrame>>,
}

impl ScreenshotService {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn set_session_status(&self, connected: bool, transport: &str) {
        if let Ok(mut state) = self.inner.lock() {
            state.session_connected = connected;
            state.transport = if connected {
                if transport.is_empty() {
                    "relay".to_string()
                } else {
                    transport.to_string()
                }
            } else {
                state.width = 0;
                state.height = 0;
                state.jpeg_bytes.clear();
                "disconnected".to_string()
            };
        }
    }

    pub fn update_jpeg_frame(&self, jpeg_bytes: Vec<u8>, width: u32, height: u32, transport: &str) {
        if jpeg_bytes.is_empty()
            || width == 0
            || height == 0
            || width > MAX_SUPPORTED_DIMENSION
            || height > MAX_SUPPORTED_DIMENSION
        {
            return;
        }
        if let Ok(mut state) = self.inner.lock() {
            state.session_connected = true;
            state.width = width;
            state.height = height;
            state.frame_seq = state.frame_seq.wrapping_add(1);
            state.jpeg_bytes = jpeg_bytes;
            if !transport.is_empty() {
                state.transport = transport.to_string();
            } else if state.transport.is_empty() || state.transport == "disconnected" {
                state.transport = "relay".to_string();
            }
        }
    }

    pub fn status_snapshot(&self) -> BridgeStatusSnapshot {
        let Ok(state) = self.inner.lock() else {
            return BridgeStatusSnapshot::default();
        };
        if !state.session_connected {
            return BridgeStatusSnapshot::default();
        }
        let has_frame = !state.jpeg_bytes.is_empty() && state.width > 0 && state.height > 0;
        BridgeStatusSnapshot {
            session_connected: true,
            has_frame,
            frame_width: if has_frame { state.width } else { 0 },
            frame_height: if has_frame { state.height } else { 0 },
            transport: if state.transport.is_empty() {
                "relay".to_string()
            } else {
                state.transport.clone()
            },
        }
    }

    /// Decodes the latest cached remote JPEG into a top-down 32-bit BGRA buffer only when
    /// `frame_seq` has advanced past `last_seq`. If unchanged, returns `None` so callers reuse
    /// their previous BGRA buffer without wasting CPU re-decoding static frames.
    pub fn latest_frame_bgra_if_newer(
        &self,
        target_w: u32,
        target_h: u32,
        last_seq: u64,
    ) -> Option<(u64, u32, u32, Vec<u8>)> {
        let (seq, jpeg_bytes) = {
            let state = self.inner.lock().ok()?;
            if !state.session_connected || state.jpeg_bytes.is_empty() || state.frame_seq == last_seq {
                return None;
            }
            (state.frame_seq, state.jpeg_bytes.clone())
        };

        let img = image::load_from_memory_with_format(&jpeg_bytes, image::ImageFormat::Jpeg).ok()?;
        let rgb = if img.width() != target_w || img.height() != target_h {
            image::imageops::resize(
                &img.to_rgb8(),
                target_w,
                target_h,
                image::imageops::FilterType::Triangle,
            )
        } else {
            img.to_rgb8()
        };
        let raw = rgb.as_raw();
        let count = (target_w as usize) * (target_h as usize);
        let mut bgra = vec![0u8; count * 4];
        for i in 0..count {
            let s = i * 3;
            let d = i * 4;
            bgra[d] = raw[s + 2];
            bgra[d + 1] = raw[s + 1];
            bgra[d + 2] = raw[s];
            bgra[d + 3] = 255;
        }
        Some((seq, target_w, target_h, bgra))
    }

    pub fn capture_remote_frame(&self, request: &BridgeScreenshotRequest) -> BridgeScreenshotResult {
        let format = if request.format.is_empty() {
            "png".to_string()
        } else {
            request.format.to_lowercase()
        };
        if format != "png" && format != "jpeg" {
            return BridgeScreenshotResult::err(
                "INVALID_REQUEST",
                "Unsupported image format (expected png or jpeg)",
                format,
            );
        }
        if !request.mode.is_empty() && request.mode != "full" {
            return BridgeScreenshotResult::err(
                "INVALID_REQUEST",
                "Only full remote frame mode is supported",
                format,
            );
        }

        // Clone bytes under lock, then decode/encode strictly outside the lock.
        let copy = match self.inner.lock() {
            Ok(state) => state.clone(),
            Err(_) => {
                return BridgeScreenshotResult::err(
                    "CAPTURE_FAILED",
                    "Remote frame cache lock was poisoned",
                    format,
                );
            }
        };

        if !copy.session_connected {
            return BridgeScreenshotResult::err(
                "NOT_CONNECTED",
                "Gupt remote desktop session is not connected",
                format,
            );
        }
        if copy.jpeg_bytes.is_empty() || copy.width == 0 || copy.height == 0 {
            return BridgeScreenshotResult::err(
                "NO_FRAME",
                "No remote desktop frame has been received yet",
                format,
            );
        }

        let timestamp_ms = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_millis() as u64)
            .unwrap_or(0);

        let decoded = match image::load_from_memory_with_format(
            &copy.jpeg_bytes,
            image::ImageFormat::Jpeg,
        ) {
            Ok(img) => img.to_rgb8(),
            Err(err) => {
                return BridgeScreenshotResult::err(
                    "ENCODE_FAILED",
                    format!("Failed to decode cached remote JPEG: {err}"),
                    format,
                );
            }
        };

        let (w, h) = (decoded.width(), decoded.height());
        let mut encoded = Vec::new();
        let encode_res: Result<(), String> = if format == "png" {
            encode_rgb8_png(decoded.as_raw(), w, h).map(|bytes| {
                encoded = bytes;
            })
        } else {
            let quality = request.quality.clamp(10, 100) as u8;
            JpegEncoder::new_with_quality(Cursor::new(&mut encoded), quality)
                .write_image(decoded.as_raw(), w, h, ColorType::Rgb8.into())
                .map_err(|e| e.to_string())
        };

        if let Err(err) = encode_res {
            return BridgeScreenshotResult::err(
                "ENCODE_FAILED",
                format!("Failed to encode remote screenshot: {err}"),
                format,
            );
        }

        BridgeScreenshotResult {
            ok: true,
            error_code: String::new(),
            error_message: String::new(),
            format,
            width: w,
            height: h,
            timestamp_ms,
            image_bytes: encoded,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn make_sample_jpeg(w: u32, h: u32) -> Vec<u8> {
        let mut rgb = vec![0u8; (w * h * 3) as usize];
        for y in 0..h {
            for x in 0..w {
                let i = ((y * w + x) * 3) as usize;
                rgb[i] = (x * 16) as u8;
                rgb[i + 1] = (y * 16) as u8;
                rgb[i + 2] = 180;
            }
        }
        let mut out = Vec::new();
        JpegEncoder::new_with_quality(&mut out, 85)
            .write_image(&rgb, w, h, ColorType::Rgb8.into())
            .unwrap();
        out
    }

    #[test]
    fn reports_not_connected_and_no_frame() {
        let svc = ScreenshotService::new();
        let req = BridgeScreenshotRequest {
            request_id: "r1".to_string(),
            format: "png".to_string(),
            quality: 90,
            mode: "full".to_string(),
        };
        assert_eq!(svc.capture_remote_frame(&req).error_code, "NOT_CONNECTED");

        svc.set_session_status(true, "webrtc");
        assert_eq!(svc.capture_remote_frame(&req).error_code, "NO_FRAME");
    }

    #[test]
    fn encodes_png_and_jpeg_from_cached_frame() {
        let svc = ScreenshotService::new();
        let jpeg = make_sample_jpeg(16, 12);
        svc.update_jpeg_frame(jpeg, 16, 12, "webrtc");

        let snap = svc.status_snapshot();
        assert!(snap.session_connected);
        assert!(snap.has_frame);
        assert_eq!((snap.frame_width, snap.frame_height), (16, 12));
        assert_eq!(snap.transport, "webrtc");

        let png_res = svc.capture_remote_frame(&BridgeScreenshotRequest {
            request_id: "r2".to_string(),
            format: "png".to_string(),
            quality: 90,
            mode: "full".to_string(),
        });
        assert!(png_res.ok);
        assert_eq!(&png_res.image_bytes[..8], b"\x89PNG\r\n\x1a\n");

        let jpg_res = svc.capture_remote_frame(&BridgeScreenshotRequest {
            request_id: "r3".to_string(),
            format: "jpeg".to_string(),
            quality: 75,
            mode: "full".to_string(),
        });
        assert!(jpg_res.ok);
        assert_eq!(&jpg_res.image_bytes[..2], &[0xFF, 0xD8]);
    }
}
