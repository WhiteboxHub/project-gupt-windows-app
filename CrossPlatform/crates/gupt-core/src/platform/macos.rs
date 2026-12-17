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
