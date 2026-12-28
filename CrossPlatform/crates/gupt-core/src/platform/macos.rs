use crate::platform::macos_input::{windows_virtual_key_to_mac_key, MacModifierState};
use crate::platform::{PlatformBackend, PlatformCapabilities};
use crate::types::{DesktopFrame, DirtyRegion, InputEvent, MouseButton, PixelFormat};
use core_foundation::base::TCFType;
use core_foundation::boolean::CFBoolean;
use core_foundation::dictionary::CFDictionary;
use core_foundation::string::{CFString, CFStringRef};
use core_graphics::display::CGDisplay;
use core_graphics::event::{
    CGEvent, CGEventFlags, CGEventTapLocation, CGEventType, CGKeyCode, CGMouseButton, EventField,
};
use core_graphics::event_source::{CGEventSource, CGEventSourceStateID};
use core_graphics::geometry::CGPoint;
use std::ffi::c_void;
use std::sync::Mutex;
use std::time::{SystemTime, UNIX_EPOCH};

#[link(name = "CoreGraphics", kind = "framework")]
extern "C" {
    fn CGPreflightScreenCaptureAccess() -> bool;
    fn CGRequestScreenCaptureAccess() -> bool;
}

#[link(name = "ApplicationServices", kind = "framework")]
extern "C" {
    fn AXIsProcessTrusted() -> bool;
    fn AXIsProcessTrustedWithOptions(options: *const c_void) -> bool;
}

#[link(name = "IOKit", kind = "framework")]
extern "C" {
    fn IOPMAssertionCreateWithName(
        assertion_type: CFStringRef,
        assertion_level: u32,
        assertion_name: CFStringRef,
        assertion_id: *mut u32,
    ) -> i32;
    fn IOPMAssertionRelease(assertion_id: u32) -> i32;
}

static KEEP_AWAKE_ASSERTION: Mutex<Option<u32>> = Mutex::new(None);

/// Prevents macOS idle/display sleep while an active remote session is running.
pub fn set_keep_awake(active: bool) -> Result<(), String> {
    let mut guard = KEEP_AWAKE_ASSERTION
        .lock()
        .map_err(|_| "keep-awake lock was poisoned".to_string())?;
    if active {
        if guard.is_none() {
            let assertion_type = CFString::from_static_string("PreventUserIdleDisplaySleep");
            let assertion_name = CFString::from_static_string("Gupt Remote Desktop active session");
            let mut id: u32 = 0;
            let rc = unsafe {
                IOPMAssertionCreateWithName(
                    assertion_type.as_concrete_TypeRef(),
                    255, // kIOPMAssertionLevelOn
                    assertion_name.as_concrete_TypeRef(),
                    &mut id,
                )
            };
            if rc != 0 {
                return Err(format!("IOPMAssertionCreateWithName failed: {rc}"));
            }
            *guard = Some(id);
        }
    } else if let Some(id) = guard.take() {
        let _ = unsafe { IOPMAssertionRelease(id) };
    }
    Ok(())
}

pub fn has_screen_capture_permission() -> bool {
    unsafe { CGPreflightScreenCaptureAccess() }
}

pub fn request_screen_capture_permission() -> bool {
    unsafe {
        if CGPreflightScreenCaptureAccess() {
            true
        } else {
            CGRequestScreenCaptureAccess()
        }
    }
}

pub fn has_accessibility_permission(prompt: bool) -> bool {
    unsafe {
        if !prompt {
            return AXIsProcessTrusted();
        }
        let key = CFString::from_static_string("AXTrustedCheckOptionPrompt");
        let val = CFBoolean::true_value();
        let dict = CFDictionary::from_CFType_pairs(&[(key, val)]);
        AXIsProcessTrustedWithOptions(dict.as_concrete_TypeRef() as *const c_void)
    }
}

pub fn modifier_state_to_cg_flags(mods: &MacModifierState) -> CGEventFlags {
    let mut flags = CGEventFlags::CGEventFlagNull;
    if mods.left_shift || mods.right_shift {
        flags |= CGEventFlags::CGEventFlagShift;
    }
    if mods.left_control || mods.right_control {
        flags |= CGEventFlags::CGEventFlagControl;
    }
    if mods.left_alternate || mods.right_alternate {
        flags |= CGEventFlags::CGEventFlagAlternate;
    }
    if mods.left_command || mods.right_command {
        flags |= CGEventFlags::CGEventFlagCommand;
    }
    if mods.caps_lock {
        flags |= CGEventFlags::CGEventFlagAlphaShift;
    }
    flags
}

/// Captures the main display as a contiguous 32bpp BGRA buffer (`(width, height, bgra_bytes)`).
pub fn capture_main_display_bgra() -> Result<(u32, u32, Vec<u8>), String> {
    if !has_screen_capture_permission() {
        return Err(
            "Screen Recording permission is not granted. Enable Gupt in System Settings -> Privacy & Security -> Screen Recording."
                .to_string(),
        );
    }

    let display = CGDisplay::main();
    let img = display.image().ok_or_else(|| {
        "Failed to capture main display image (check Screen Recording permission)".to_string()
    })?;

    let width = img.width();
    let height = img.height();
    let bytes_per_row = img.bytes_per_row();
    let bits_per_pixel = img.bits_per_pixel();
    if width == 0 || height == 0 || bits_per_pixel < 24 {
        return Err(format!(
            "Unsupported captured frame dimensions or depth: {width}x{height} @ {bits_per_pixel}bpp"
        ));
    }

    let bytes_per_pixel = bits_per_pixel / 8;
    let cf_data = img.data();
    let src = cf_data.bytes();
    let row_bytes = width * 4;
    let required_src = (height.saturating_sub(1)) * bytes_per_row + width * bytes_per_pixel;
    if src.len() < required_src {
        return Err("Captured CGImage buffer was smaller than expected".to_string());
    }

    let mut out = vec![0u8; height * row_bytes];
    if bytes_per_pixel == 4 && bytes_per_row == row_bytes {
        out.copy_from_slice(&src[..height * row_bytes]);
    } else if bytes_per_pixel == 4 {
        for y in 0..height {
            let src_off = y * bytes_per_row;
            let dst_off = y * row_bytes;
            out[dst_off..dst_off + row_bytes]
                .copy_from_slice(&src[src_off..src_off + row_bytes]);
        }
    } else {
        for y in 0..height {
            let src_row = y * bytes_per_row;
            let dst_row = y * row_bytes;
            for x in 0..width {
                let s = src_row + x * bytes_per_pixel;
                let d = dst_row + x * 4;
                out[d] = src[s];
                out[d + 1] = src[s + 1];
                out[d + 2] = src[s + 2];
                out[d + 3] = 0xFF;
            }
        }
    }

    Ok((width as u32, height as u32, out))
}

/// Scales a raw CoreGraphics BGRA buffer directly to packed RGB:
/// - Uses an exact 2x2 box average for clean 2:1 Retina downscales.
/// - Uses fixed-point bilinear interpolation for fractional scales to avoid text aliasing/shimmer.
pub fn scale_raw_bgra_to_rgb(
    src: &[u8],
    src_w: usize,
    src_h: usize,
    bytes_per_row: usize,
    bytes_per_pixel: usize,
    scale: f32,
    max_dim: u32,
) -> Result<(u32, u32, Vec<u8>), String> {
    if src_w == 0 || src_h == 0 || bytes_per_pixel < 3 {
        return Err("Unsupported capture buffer dimensions".to_string());
    }
    let required_src = (src_h.saturating_sub(1)) * bytes_per_row + src_w * bytes_per_pixel;
    if src.len() < required_src {
        return Err("Captured CGImage buffer was smaller than expected".to_string());
    }

    let mut target_w = (src_w as f32 * scale).round().max(1.0);
    let mut target_h = (src_h as f32 * scale).round().max(1.0);
    if target_w > max_dim as f32 || target_h > max_dim as f32 {
        let factor = (max_dim as f32 / target_w).min(max_dim as f32 / target_h);
        target_w = (target_w * factor).round().max(1.0);
        target_h = (target_h * factor).round().max(1.0);
    }

    let dst_w = target_w as usize;
    let dst_h = target_h as usize;
    let mut rgb = vec![0u8; dst_w * dst_h * 3];

    if dst_w == src_w && dst_h == src_h {
        // 1:1 native copy (BGRA -> RGB)
        for y in 0..dst_h {
            let src_row = y * bytes_per_row;
            let dst_row = y * dst_w * 3;
            for x in 0..dst_w {
                let s = src_row + x * bytes_per_pixel;
                let d = dst_row + x * 3;
                rgb[d] = src[s + 2];
                rgb[d + 1] = src[s + 1];
                rgb[d + 2] = src[s];
            }
        }
        return Ok((dst_w as u32, dst_h as u32, rgb));
    }

    if dst_w * 2 == src_w && dst_h * 2 == src_h {
        // Exact 2:1 Retina box filter (sharpest & fastest path)
        for dy in 0..dst_h {
            let row0 = (dy * 2) * bytes_per_row;
            let row1 = row0 + bytes_per_row;
            let dst_row = dy * dst_w * 3;
            for dx in 0..dst_w {
                let ox0 = (dx * 2) * bytes_per_pixel;
                let ox1 = ox0 + bytes_per_pixel;
                let s00 = row0 + ox0;
                let s10 = row0 + ox1;
                let s01 = row1 + ox0;
                let s11 = row1 + ox1;
                let d = dst_row + dx * 3;
                rgb[d] = ((src[s00 + 2] as u16 + src[s10 + 2] as u16 + src[s01 + 2] as u16 + src[s11 + 2] as u16 + 2) >> 2) as u8;
                rgb[d + 1] = ((src[s00 + 1] as u16 + src[s10 + 1] as u16 + src[s01 + 1] as u16 + src[s11 + 1] as u16 + 2) >> 2) as u8;
                rgb[d + 2] = ((src[s00] as u16 + src[s10] as u16 + src[s01] as u16 + src[s11] as u16 + 2) >> 2) as u8;
            }
        }
        return Ok((dst_w as u32, dst_h as u32, rgb));
    }

    // Fixed-point bilinear interpolation (8-bit subpixel precision) for crisp text at any ratio
    let x_ratio = if dst_w > 1 {
        (((src_w - 1) as u64) << 8) / ((dst_w - 1) as u64)
    } else {
        0
    };
    let y_ratio = if dst_h > 1 {
        (((src_h - 1) as u64) << 8) / ((dst_h - 1) as u64)
    } else {
        0
    };

    let x_params: Vec<(usize, usize, u32, u32)> = (0..dst_w)
        .map(|dx| {
            let fx = dx as u64 * x_ratio;
            let sx0 = (fx >> 8).min((src_w - 1) as u64) as usize;
            let sx1 = (sx0 + 1).min(src_w - 1);
            let wx = (fx & 0xFF) as u32;
            (sx0 * bytes_per_pixel, sx1 * bytes_per_pixel, 256 - wx, wx)
        })
        .collect();

    for dy in 0..dst_h {
        let fy = dy as u64 * y_ratio;
        let sy0 = (fy >> 8).min((src_h - 1) as u64) as usize;
        let sy1 = (sy0 + 1).min(src_h - 1);
        let wy = (fy & 0xFF) as u32;
        let wy_inv = 256 - wy;
        let row0 = sy0 * bytes_per_row;
        let row1 = sy1 * bytes_per_row;
        let dst_row = dy * dst_w * 3;
        for (dx, &(ox0, ox1, wx_inv, wx)) in x_params.iter().enumerate() {
            let w00 = wx_inv * wy_inv;
            let w10 = wx * wy_inv;
            let w01 = wx_inv * wy;
            let w11 = wx * wy;
            let s00 = row0 + ox0;
            let s10 = row0 + ox1;
            let s01 = row1 + ox0;
            let s11 = row1 + ox1;
            let d = dst_row + dx * 3;
            rgb[d] = ((src[s00 + 2] as u32 * w00 + src[s10 + 2] as u32 * w10 + src[s01 + 2] as u32 * w01 + src[s11 + 2] as u32 * w11 + 32768) >> 16) as u8;
            rgb[d + 1] = ((src[s00 + 1] as u32 * w00 + src[s10 + 1] as u32 * w10 + src[s01 + 1] as u32 * w01 + src[s11 + 1] as u32 * w11 + 32768) >> 16) as u8;
            rgb[d + 2] = ((src[s00] as u32 * w00 + src[s10] as u32 * w10 + src[s01] as u32 * w01 + src[s11] as u32 * w11 + 32768) >> 16) as u8;
        }
    }

    Ok((dst_w as u32, dst_h as u32, rgb))
}

/// Captures and downscales the main display directly into packed RGB without full-frame intermediate copies.
pub fn capture_main_display_scaled_rgb(scale: f32, max_dim: u32) -> Result<(u32, u32, Vec<u8>), String> {
    if !has_screen_capture_permission() {
        return Err(
            "Screen Recording permission is not granted. Enable Gupt in System Settings -> Privacy & Security -> Screen Recording."
                .to_string(),
        );
    }

    let display = CGDisplay::main();
    let img = display.image().ok_or_else(|| {
        "Failed to capture main display image (check Screen Recording permission)".to_string()
    })?;

    let width = img.width();
    let height = img.height();
    let bytes_per_row = img.bytes_per_row();
    let bits_per_pixel = img.bits_per_pixel();
    if width == 0 || height == 0 || bits_per_pixel < 24 {
        return Err(format!(
            "Unsupported captured frame dimensions or depth: {width}x{height} @ {bits_per_pixel}bpp"
        ));
    }

    let cf_data = img.data();
    scale_raw_bgra_to_rgb(
        cf_data.bytes(),
        width,
        height,
        bytes_per_row,
        bits_per_pixel / 8,
        scale,
        max_dim,
    )
}

pub struct MacOsBackend {
    capture_started: bool,
    last_cursor: CGPoint,
    modifiers: MacModifierState,
}

impl MacOsBackend {
    pub fn new() -> Self {
        let bounds = CGDisplay::main().bounds();
        Self {
            capture_started: false,
            last_cursor: CGPoint::new(
                bounds.origin.x + bounds.size.width / 2.0,
                bounds.origin.y + bounds.size.height / 2.0,
            ),
            modifiers: MacModifierState::default(),
        }
    }
}

impl PlatformBackend for MacOsBackend {
    fn capabilities(&self) -> PlatformCapabilities {
        PlatformCapabilities {
            os_name: "macos",
            can_capture_screen: true,
            can_inject_input: true,
            requires_screen_permission: true,
            requires_accessibility_permission: true,
            supports_hardware_video: true,
        }
    }

    fn start_capture(&mut self) -> Result<(), String> {
        if !request_screen_capture_permission() {
            return Err(
                "Screen Recording permission required in System Settings -> Privacy & Security"
                    .to_string(),
            );
        }
        self.capture_started = true;
        Ok(())
    }

    fn next_frame(&mut self) -> Result<Option<DesktopFrame>, String> {
        if !self.capture_started {
            return Err("capture has not been started".to_string());
        }

        let (width, height, bytes) = capture_main_display_bgra()?;
        let timestamp_ms = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_millis() as u64)
            .unwrap_or_default();

        Ok(Some(DesktopFrame {
            width,
            height,
            format: PixelFormat::Bgra8,
            dirty: DirtyRegion::full(width, height),
            bytes,
            timestamp_ms,
        }))
    }

    fn inject_input(&mut self, event: InputEvent) -> Result<(), String> {
        let source = CGEventSource::new(CGEventSourceStateID::HIDSystemState)
            .map_err(|_| "Failed to create CGEventSource".to_string())?;
        let flags = modifier_state_to_cg_flags(&self.modifiers);

        match event {
            InputEvent::MouseMove {
                normalized_x,
                normalized_y,
            } => {
                let bounds = CGDisplay::main().bounds();
                let x = (normalized_x.clamp(0.0, 1.0) as f64 * bounds.size.width + bounds.origin.x)
                    .clamp(bounds.origin.x, bounds.origin.x + bounds.size.width - 1.0);
                let y = (normalized_y.clamp(0.0, 1.0) as f64 * bounds.size.height + bounds.origin.y)
                    .clamp(bounds.origin.y, bounds.origin.y + bounds.size.height - 1.0);
                self.last_cursor = CGPoint::new(x, y);
                let ev = CGEvent::new_mouse_event(
                    source,
                    CGEventType::MouseMoved,
                    self.last_cursor,
                    CGMouseButton::Left,
                )
                .map_err(|_| "Failed to create mouse move CGEvent".to_string())?;
                ev.set_flags(flags);
                ev.post(CGEventTapLocation::HID);
            }
            InputEvent::MouseButton { button, down } => {
                let (ev_type, cg_btn, btn_num) = match button {
                    MouseButton::Right => (
                        if down {
                            CGEventType::RightMouseDown
                        } else {
                            CGEventType::RightMouseUp
                        },
                        CGMouseButton::Right,
                        1,
                    ),
                    MouseButton::Middle => (
                        if down {
                            CGEventType::OtherMouseDown
                        } else {
                            CGEventType::OtherMouseUp
                        },
                        CGMouseButton::Center,
                        2,
                    ),
                    MouseButton::Left | MouseButton::Other(_) => (
                        if down {
                            CGEventType::LeftMouseDown
                        } else {
                            CGEventType::LeftMouseUp
                        },
                        CGMouseButton::Left,
                        0,
                    ),
                };
                let ev = CGEvent::new_mouse_event(source, ev_type, self.last_cursor, cg_btn)
                    .map_err(|_| "Failed to create mouse button CGEvent".to_string())?;
                if btn_num == 2 {
                    ev.set_integer_value_field(EventField::MOUSE_EVENT_BUTTON_NUMBER, 2);
                }
                if down {
                    ev.set_integer_value_field(EventField::MOUSE_EVENT_CLICK_STATE, 1);
                }
                ev.set_flags(flags);
                ev.post(CGEventTapLocation::HID);
            }
            InputEvent::MouseWheel { delta } => {
                let lines = (delta / 120).clamp(-10, 10);
                let lines = if lines == 0 { delta.signum() } else { lines };
                let ev = CGEvent::new_scroll_event(source, 1, 1, lines, 0, 0)
                    .map_err(|_| "Failed to create scroll CGEvent".to_string())?;
                ev.set_flags(flags);
                ev.post(CGEventTapLocation::HID);
            }
            InputEvent::Key { virtual_key, down } => {
                let vk = virtual_key as u16;
                self.modifiers.update(vk, down);
                let updated_flags = modifier_state_to_cg_flags(&self.modifiers);
                if let Some(mac_code) = windows_virtual_key_to_mac_key(vk) {
                    let ev = CGEvent::new_keyboard_event(source, mac_code as CGKeyCode, down)
                        .map_err(|_| "Failed to create keyboard CGEvent".to_string())?;
                    ev.set_flags(updated_flags);
                    ev.post(CGEventTapLocation::HID);
                }
            }
        }

        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::scale_raw_bgra_to_rgb;

    #[test]
    fn downscales_with_box_filter_and_swaps_bgra_to_rgb() {
        // 2x2 BGRA image -> 1x1 average RGB
        let bgra = vec![
            10, 20, 30, 255, // (0,0)
            30, 40, 50, 255, // (1,0)
            10, 20, 30, 255, // (0,1)
            30, 40, 50, 255, // (1,1)
        ];
        let (w, h, rgb) = scale_raw_bgra_to_rgb(&bgra, 2, 2, 8, 4, 0.5, 1920).unwrap();
        assert_eq!((w, h), (1, 1));
        assert_eq!(rgb, vec![40, 30, 20]);
    }

    #[test]
    fn downscales_fractional_ratio_with_bilinear_interpolation() {
        // 4x1 BGRA gradient: R=0, 100, 200, 255 -> 3x1 bilinear
        let bgra = vec![
            0, 0, 0, 255,
            0, 0, 100, 255,
            0, 0, 200, 255,
            0, 0, 255, 255,
        ];
        let (w, h, rgb) = scale_raw_bgra_to_rgb(&bgra, 4, 1, 16, 4, 0.75, 1920).unwrap();
        assert_eq!((w, h), (3, 1));
        // Edges preserved exactly; middle pixel smoothly interpolated between 100 and 200 (~150)
        assert_eq!(rgb[0], 0);
        assert!((145..=155).contains(&rgb[3]), "expected middle R ~150, got {}", rgb[3]);
        assert_eq!(rgb[6], 255);
    }
}
