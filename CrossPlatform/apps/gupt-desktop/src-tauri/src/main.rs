#![allow(unused_imports, dead_code)]

use base64::{engine::general_purpose, Engine as _};
use enigo::{Axis, Button, Coordinate, Direction, Enigo, Key, Keyboard, Mouse, Settings};
use gupt_core::platform;
use gupt_core::platform::macos_input::MacModifierState;
use image::codecs::jpeg::JpegEncoder;
use image::{ExtendedColorType, ImageEncoder};
use lazy_static::lazy_static;
use serde::Serialize;
use std::{
    fs,
    path::PathBuf,
    sync::{
        atomic::{AtomicBool, Ordering},
        Mutex,
    },
    time::{Duration, SystemTime, UNIX_EPOCH},
};
use tauri::{
    menu::{Menu, MenuItem},
    tray::TrayIconBuilder,
    Emitter, Manager,
};

const MOUSE_BUTTON_MOVE_ONLY: u8 = 255;
static FORCE_CAPTURE_NEXT: AtomicBool = AtomicBool::new(false);

lazy_static! {
    static ref INPUT: Mutex<Option<Enigo>> = Mutex::new(None);
    static ref DIAG_LOG_MTX: Mutex<()> = Mutex::new(());
    static ref MAC_MODIFIERS: Mutex<MacModifierState> = Mutex::new(MacModifierState::default());
    static ref LAST_CAPTURE_SIG: Mutex<(u64, u32, u32, u128)> = Mutex::new((0, 0, 0, 0));
}

fn update_keep_awake(active: bool) -> Result<(), String> {
    #[cfg(target_os = "macos")]
    {
        return platform::macos::set_keep_awake(active);
    }
    #[cfg(not(target_os = "macos"))]
    {
        let _ = active;
        Ok(())
    }
}

#[tauri::command]
fn set_keep_awake(active: bool) -> Result<(), String> {
    update_keep_awake(active)
}

#[derive(Serialize)]
struct MacPermissionsDto {
    supported: bool,
    screen_recording: bool,
    accessibility: bool,
}

#[tauri::command]
fn check_macos_permissions() -> MacPermissionsDto {
    #[cfg(target_os = "macos")]
    {
        return MacPermissionsDto {
            supported: true,
            screen_recording: platform::macos::has_screen_capture_permission(),
            accessibility: platform::macos::has_accessibility_permission(false),
        };
    }

    #[cfg(not(target_os = "macos"))]
    {
        MacPermissionsDto {
            supported: false,
            screen_recording: true,
            accessibility: true,
        }
    }
}

#[tauri::command]
fn request_macos_permissions() -> MacPermissionsDto {
    #[cfg(target_os = "macos")]
    {
        let screen_recording = platform::macos::request_screen_capture_permission();
        let accessibility = platform::macos::has_accessibility_permission(true);
        return MacPermissionsDto {
            supported: true,
            screen_recording,
            accessibility,
        };
    }

    #[cfg(not(target_os = "macos"))]
    {
        MacPermissionsDto {
            supported: false,
            screen_recording: true,
            accessibility: true,
        }
    }
}

#[tauri::command]
async fn capture_screen_jpeg(
    scale: Option<f32>,
    quality: Option<u8>,
    max_dim: Option<u32>,
    force: Option<bool>,
    delay_ms: Option<u64>,
) -> Result<tauri::ipc::Response, String> {
    #[cfg(target_os = "macos")]
    {
        let wait_ms = delay_ms.unwrap_or(0).min(100);
        let payload = tauri::async_runtime::spawn_blocking(move || -> Result<Vec<u8>, String> {
            if wait_ms > 0 {
                std::thread::sleep(Duration::from_millis(wait_ms));
            }
            let scale_clamped = scale.unwrap_or(1.0).clamp(0.25, 1.0);
            let quality_clamped = quality.unwrap_or(65).clamp(30, 95);
            let max_dim_clamped = max_dim.unwrap_or(1440).clamp(640, 1920);
            let (dst_w, dst_h, rgb) =
                platform::macos::capture_main_display_scaled_rgb(scale_clamped, max_dim_clamped)?;

            let now = unix_millis();
            let hash = fast_sample_hash(&rgb);
            let force_frame = force.unwrap_or(false) || FORCE_CAPTURE_NEXT.swap(false, Ordering::AcqRel);
            if !force_frame {
                if let Ok(mut last) = LAST_CAPTURE_SIG.lock() {
                    if last.0 == hash && last.1 == dst_w && last.2 == dst_h && now.saturating_sub(last.3) < 800 {
                        return Ok(Vec::new());
                    }
                    *last = (hash, dst_w, dst_h, now);
                }
            } else if let Ok(mut last) = LAST_CAPTURE_SIG.lock() {
                *last = (hash, dst_w, dst_h, now);
            }

            let mut payload = Vec::with_capacity(8 + (dst_w as usize * dst_h as usize) / 6);
            payload.extend_from_slice(&dst_w.to_le_bytes());
            payload.extend_from_slice(&dst_h.to_le_bytes());

            let encoder = JpegEncoder::new_with_quality(&mut payload, quality_clamped);
            encoder
                .write_image(&rgb, dst_w, dst_h, ExtendedColorType::Rgb8)
                .map_err(|e| format!("JPEG encode failed: {e}"))?;

            Ok(payload)
        })
        .await
        .map_err(|e| format!("Capture worker failed: {e}"))??;

        return Ok(tauri::ipc::Response::new(payload));
    }

    #[cfg(not(target_os = "macos"))]
    {
        let _ = (scale, quality, max_dim, force, delay_ms);
        Err("Native capture_screen_jpeg is only implemented for macOS".to_string())
    }
}

fn apply_host_background_mode(app: &tauri::AppHandle, hidden: bool) {
    if hidden {
        if let Some(win) = app.get_webview_window("main") {
            let _ = win.hide();
        }
        #[cfg(target_os = "macos")]
        {
            let _ = app.set_activation_policy(tauri::ActivationPolicy::Accessory);
        }
        if let Some(tray) = app.tray_by_id("gupt-tray") {
            let _ = tray.set_visible(true);
        }
    } else {
        #[cfg(target_os = "macos")]
        {
            let _ = app.set_activation_policy(tauri::ActivationPolicy::Regular);
        }
        if let Some(tray) = app.tray_by_id("gupt-tray") {
            let _ = tray.set_visible(false);
        }
        if let Some(win) = app.get_webview_window("main") {
            let _ = win.show();
            let _ = win.set_focus();
        }
    }
}

#[tauri::command]
fn set_host_background_mode(app: tauri::AppHandle, hidden: bool) -> Result<(), String> {
    apply_host_background_mode(&app, hidden);
    Ok(())
}

#[tauri::command]
fn set_fullscreen(window: tauri::Window, fullscreen: bool) -> Result<(), String> {
    window.set_fullscreen(fullscreen).map_err(|e| e.to_string())
}

#[tauri::command]
fn is_fullscreen(window: tauri::Window) -> Result<bool, String> {
    window.is_fullscreen().map_err(|e| e.to_string())
}

#[tauri::command]
fn reset_modifiers() -> Result<(), String> {
    if let Ok(mut mods) = MAC_MODIFIERS.lock() {
        mods.clear();
    }
    Ok(())
}

#[tauri::command]
fn platform_capabilities() -> PlatformCapabilitiesDto {
    platform::current_platform_capabilities().into()
}

#[tauri::command]
fn inject_input_preview(_event_json: String) -> Result<(), String> {
    // The frontend can run in a normal browser for viewer testing.
    // Packaged host builds will replace this preview command with platform-native
    // input injection calls.
    Ok(())
}

#[tauri::command]
fn inject_mouse(
    window: tauri::Window,
    x: f32,
    y: f32,
    button: u8,
    is_down: bool,
    wheel_delta: i32,
) -> Result<(), String> {
    #[cfg(target_os = "macos")]
    {
        use core_graphics::display::CGDisplay;
        use core_graphics::event::{
            CGEvent, CGEventTapLocation, CGEventType, CGMouseButton, EventField,
        };
        use core_graphics::event_source::{CGEventSource, CGEventSourceStateID};
        use core_graphics::geometry::CGPoint;

        let bounds = CGDisplay::main().bounds();
        let target_x = (x as f64 * bounds.size.width + bounds.origin.x)
            .clamp(bounds.origin.x, bounds.origin.x + bounds.size.width - 1.0);
        let target_y = (y as f64 * bounds.size.height + bounds.origin.y)
            .clamp(bounds.origin.y, bounds.origin.y + bounds.size.height - 1.0);
        let pt = CGPoint::new(target_x, target_y);

        if let Ok(source) = CGEventSource::new(CGEventSourceStateID::HIDSystemState) {
            let mod_flags = MAC_MODIFIERS
                .lock()
                .map(|m| platform::macos::modifier_state_to_cg_flags(&m))
                .unwrap_or(core_graphics::event::CGEventFlags::CGEventFlagNull);

            if wheel_delta != 0 {
                let scroll_lines = (wheel_delta / 120).clamp(-10, 10);
                let scroll_lines = if scroll_lines == 0 {
                    wheel_delta.signum()
                } else {
                    scroll_lines
                };
                if let Ok(ev) = CGEvent::new_scroll_event(source.clone(), 1, 1, scroll_lines, 0, 0) {
                    ev.set_flags(mod_flags);
                    ev.post(CGEventTapLocation::HID);
                }
            }

            if button == MOUSE_BUTTON_MOVE_ONLY {
                let move_type = if is_down {
                    CGEventType::LeftMouseDragged
                } else {
                    CGEventType::MouseMoved
                };
                if let Ok(ev) = CGEvent::new_mouse_event(source.clone(), move_type, pt, CGMouseButton::Left) {
                    ev.set_flags(mod_flags);
                    ev.post(CGEventTapLocation::HID);
                }
            } else {
                let (ev_type, btn) = match button {
                    0 => (
                        if is_down { CGEventType::LeftMouseDown } else { CGEventType::LeftMouseUp },
                        CGMouseButton::Left,
                    ),
                    1 => (
                        if is_down { CGEventType::RightMouseDown } else { CGEventType::RightMouseUp },
                        CGMouseButton::Right,
                    ),
                    2 => (
                        if is_down { CGEventType::OtherMouseDown } else { CGEventType::OtherMouseUp },
                        CGMouseButton::Center,
                    ),
                    _ => (
                        if is_down { CGEventType::LeftMouseDown } else { CGEventType::LeftMouseUp },
                        CGMouseButton::Left,
                    ),
                };

                if let Ok(click_ev) = CGEvent::new_mouse_event(source.clone(), ev_type, pt, btn) {
                    if button == 2 {
                        click_ev.set_integer_value_field(EventField::MOUSE_EVENT_BUTTON_NUMBER, 2);
                    }
                    if is_down {
                        click_ev.set_integer_value_field(EventField::MOUSE_EVENT_CLICK_STATE, 1);
                    }
                    click_ev.set_flags(mod_flags);
                    click_ev.post(CGEventTapLocation::HID);
                }
            }
            if button != MOUSE_BUTTON_MOVE_ONLY || wheel_delta != 0 {
                FORCE_CAPTURE_NEXT.store(true, Ordering::Release);
            }
        }
        let _ = window;
        return Ok(());
    }

    #[cfg(not(target_os = "macos"))]
    {
        let mut input_guard = input_controller()?;
        let input = input_guard
            .as_mut()
            .ok_or_else(|| "input controller was not initialized".to_string())?;

        let (width, height) = display_size_for_input(&window, input)?;
        let target_x = normalized_to_pixel(x, width);
        let target_y = normalized_to_pixel(y, height);

        input
            .move_mouse(target_x, target_y, Coordinate::Abs)
            .map_err(|err| err.to_string())?;

        if wheel_delta != 0 {
            let scroll_lines = (wheel_delta / 120).clamp(-10, 10);
            let scroll_lines = if scroll_lines == 0 {
                wheel_delta.signum()
            } else {
                scroll_lines
            };
            input
                .scroll(-scroll_lines, Axis::Vertical)
                .map_err(|err| err.to_string())?;
        }

        if button != MOUSE_BUTTON_MOVE_ONLY {
            input
                .button(mouse_button(button), key_direction(is_down))
                .map_err(|err| err.to_string())?;
        }

        Ok(())
    }
}

#[tauri::command]
fn inject_keyboard(keycode: u16, is_down: bool) -> Result<(), String> {
    #[cfg(target_os = "macos")]
    {
        use core_graphics::event::{CGEvent, CGEventTapLocation, CGKeyCode};
        use core_graphics::event_source::{CGEventSource, CGEventSourceStateID};

        let mod_flags = {
            let mut mods = MAC_MODIFIERS
                .lock()
                .map_err(|_| "modifier lock was poisoned".to_string())?;
            mods.update(keycode, is_down);
            platform::macos::modifier_state_to_cg_flags(&mods)
        };

        if let Some(mac_code) = platform::macos_input::windows_virtual_key_to_mac_key(keycode) {
            if let Ok(source) = CGEventSource::new(CGEventSourceStateID::HIDSystemState) {
                if let Ok(ev) = CGEvent::new_keyboard_event(source, mac_code as CGKeyCode, is_down) {
                    ev.set_flags(mod_flags);
                    ev.post(CGEventTapLocation::HID);
                    FORCE_CAPTURE_NEXT.store(true, Ordering::Release);
                    return Ok(());
                }
            }
        }
        Ok(())
    }

    #[cfg(not(target_os = "macos"))]
    {
        let mut input_guard = input_controller()?;
        let input = input_guard
            .as_mut()
            .ok_or_else(|| "input controller was not initialized".to_string())?;
        let key = windows_virtual_key_to_enigo_key(keycode)
            .ok_or_else(|| format!("unsupported keyboard virtual key: {keycode}"))?;

        input
            .key(key, key_direction(is_down))
            .map_err(|err| err.to_string())
    }
}

#[tauri::command]
fn save_error_report(
    role: String,
    context: String,
    message: String,
    screenshot_data_url: Option<String>,
) -> Result<String, String> {
    let report_dir = gupt_report_dir()?;
    fs::create_dir_all(&report_dir).map_err(|err| err.to_string())?;

    let timestamp = unix_millis();
    let safe_context = sanitize_filename(&context);
    let base_name = format!("{timestamp}-{}-{safe_context}", sanitize_filename(&role));
    let log_path = report_dir.join(format!("{base_name}.log"));
    let screenshot_path = report_dir.join(format!("{base_name}.png"));

    let mut body = String::new();
    body.push_str("Gupt error report\n");
    body.push_str(&format!("timestamp_ms: {timestamp}\n"));
    body.push_str(&format!("role: {role}\n"));
    body.push_str(&format!("context: {context}\n"));
    body.push_str("message:\n");
    body.push_str(&message);
    body.push('\n');

    if let Some(data_url) = screenshot_data_url {
        if let Some(png) = decode_png_data_url(&data_url)? {
            fs::write(&screenshot_path, png).map_err(|err| err.to_string())?;
            body.push_str(&format!("screenshot: {}\n", screenshot_path.display()));
        }
    }

    fs::write(&log_path, body).map_err(|err| err.to_string())?;
    Ok(log_path.display().to_string())
}

#[tauri::command]
fn read_clipboard() -> Result<String, String> {
    #[cfg(target_os = "macos")]
    {
        use std::process::Command;
        let output = Command::new("pbpaste")
            .output()
            .map_err(|e| format!("Failed to run pbpaste: {e}"))?;
        if output.status.success() {
            return Ok(String::from_utf8_lossy(&output.stdout).to_string());
        }
        return Ok(String::new());
    }
    #[cfg(not(target_os = "macos"))]
    {
        Ok(String::new())
    }
}

#[tauri::command]
fn write_clipboard(text: String) -> Result<(), String> {
    #[cfg(target_os = "macos")]
    {
        use std::io::Write;
        use std::process::{Command, Stdio};
        let mut child = Command::new("pbcopy")
            .stdin(Stdio::piped())
            .spawn()
            .map_err(|e| format!("Failed to spawn pbcopy: {e}"))?;
        if let Some(mut stdin) = child.stdin.take() {
            let _ = stdin.write_all(text.as_bytes());
        }
        let _ = child.wait();
        return Ok(());
    }
    #[cfg(not(target_os = "macos"))]
    {
        Ok(())
    }
}

#[tauri::command]
fn append_diag_logs(entries: Vec<String>) -> Result<(), String> {
    if entries.is_empty() {
        return Ok(());
    }
    for line in &entries {
        println!("{line}");
    }
    if let Ok(log_dir) = gupt_log_dir() {
        let _guard = DIAG_LOG_MTX.lock();
        let _ = fs::create_dir_all(&log_dir);
        let log_path = log_dir.join("session.log");
        if let Ok(meta) = fs::metadata(&log_path) {
            if meta.len() >= 2 * 1024 * 1024 {
                let bak_path = log_dir.join("session.log.1");
                let _ = fs::rename(&log_path, bak_path);
            }
        }
        if let Ok(mut file) = fs::OpenOptions::new().create(true).append(true).open(&log_path) {
            use std::io::Write;
            for line in &entries {
                let _ = writeln!(file, "{line}");
            }
        }
    }
    Ok(())
}

fn main() {
    if let Ok(log_dir) = gupt_log_dir() {
        println!("[Gupt-Rust] Diagnostic log file: {}", log_dir.join("session.log").display());
    }
    tauri::Builder::default()
        .setup(|app| {
            let show_item = MenuItem::with_id(app, "show_gupt", "Show Gupt", true, None::<&str>)?;
            let stop_item = MenuItem::with_id(app, "stop_hosting", "Stop Hosting", true, None::<&str>)?;
            let quit_item = MenuItem::with_id(app, "quit_gupt", "Quit Gupt", true, None::<&str>)?;
            let tray_menu = Menu::with_items(app, &[&show_item, &stop_item, &quit_item])?;

            let mut builder = TrayIconBuilder::with_id("gupt-tray")
                .menu(&tray_menu)
                .tooltip("Gupt Remote Desktop")
                .on_menu_event(|app, event| match event.id.as_ref() {
                    "show_gupt" => apply_host_background_mode(app, false),
                    "stop_hosting" => {
                        apply_host_background_mode(app, false);
                        let _ = app.emit("gupt-tray-stop-hosting", ());
                    }
                    "quit_gupt" => {
                        let _ = update_keep_awake(false);
                        app.exit(0);
                    }
                    _ => {}
                });
            if let Some(icon) = app.default_window_icon().cloned() {
                builder = builder.icon(icon).icon_as_template(true);
            }
            let tray = builder.build(app)?;
            let _ = tray.set_visible(false);
            Ok(())
        })
        .invoke_handler(tauri::generate_handler![
            platform_capabilities,
            check_macos_permissions,
            request_macos_permissions,
            capture_screen_jpeg,
            reset_modifiers,
            inject_input_preview,
            inject_mouse,
            inject_keyboard,
            save_error_report,
            append_diag_logs,
            read_clipboard,
            write_clipboard,
            set_fullscreen,
            is_fullscreen,
            set_keep_awake,
            set_host_background_mode
        ])
        .on_window_event(|_window, event| {
            if matches!(event, tauri::WindowEvent::Destroyed) {
                let _ = update_keep_awake(false);
            }
        })
        .run(tauri::generate_context!())
        .expect("failed to run Gupt desktop app");
}

fn input_controller() -> Result<std::sync::MutexGuard<'static, Option<Enigo>>, String> {
    let mut input = INPUT
        .lock()
        .map_err(|_| "input controller lock was poisoned".to_string())?;

    if input.is_none() {
        *input = Some(
            Enigo::new(&Settings::default())
                .map_err(|err| format!("input injection is unavailable: {err}"))?,
        );
    }

    Ok(input)
}

fn display_size_for_input(_window: &tauri::Window, _input: &Enigo) -> Result<(i32, i32), String> {
    #[cfg(target_os = "macos")]
    {
        use core_graphics::display::CGDisplay;
        let bounds = CGDisplay::main().bounds();
        return Ok((bounds.size.width as i32, bounds.size.height as i32));
    }

    #[cfg(not(target_os = "macos"))]
    {
        if let Some(monitor) = _window.current_monitor().map_err(|err| err.to_string())? {
            let size = monitor.size();
            let scale = monitor.scale_factor().max(1.0);
            return Ok((
                ((size.width as f64) / scale).round() as i32,
                ((size.height as f64) / scale).round() as i32,
            ));
        }
        _input.main_display().map_err(|err| err.to_string())
    }
}

fn normalized_to_pixel(value: f32, size: i32) -> i32 {
    let max = size.saturating_sub(1).max(0) as f32;
    (value.clamp(0.0, 1.0) * max).round() as i32
}

fn gupt_log_dir() -> Result<PathBuf, String> {
    #[cfg(target_os = "windows")]
    {
        if let Some(appdata) = std::env::var_os("LOCALAPPDATA") {
            return Ok(PathBuf::from(appdata).join("Gupt"));
        }
    }

    if let Some(home) = std::env::var_os("HOME") {
        return Ok(PathBuf::from(home).join("Library").join("Logs").join("Gupt"));
    }

    std::env::current_dir()
        .map(|path| path.join("gupt-logs"))
        .map_err(|err| err.to_string())
}

fn gupt_report_dir() -> Result<PathBuf, String> {
    #[cfg(target_os = "windows")]
    {
        if let Some(appdata) = std::env::var_os("APPDATA") {
            return Ok(PathBuf::from(appdata).join("Gupt").join("reports"));
        }
    }

    if let Some(home) = std::env::var_os("HOME") {
        return Ok(PathBuf::from(home)
            .join("Library")
            .join("Logs")
            .join("Gupt")
            .join("reports"));
    }

    std::env::current_dir()
        .map(|path| path.join("gupt-reports"))
        .map_err(|err| err.to_string())
}

fn unix_millis() -> u128 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|duration| duration.as_millis())
        .unwrap_or_default()
}

fn sanitize_filename(value: &str) -> String {
    let sanitized: String = value
        .chars()
        .map(|ch| {
            if ch.is_ascii_alphanumeric() || ch == '-' || ch == '_' {
                ch
            } else {
                '-'
            }
        })
        .collect();

    sanitized.trim_matches('-').chars().take(48).collect()
}

fn decode_png_data_url(data_url: &str) -> Result<Option<Vec<u8>>, String> {
    let Some(payload) = data_url.strip_prefix("data:image/png;base64,") else {
        return Ok(None);
    };
    general_purpose::STANDARD
        .decode(payload)
        .map(Some)
        .map_err(|err| err.to_string())
}

fn key_direction(is_down: bool) -> Direction {
    if is_down {
        Direction::Press
    } else {
        Direction::Release
    }
}

fn mouse_button(button: u8) -> Button {
    match button {
        1 => Button::Right,
        2 => Button::Middle,
        _ => Button::Left,
    }
}

fn scale_bgra_to_rgb(
    bgra: &[u8],
    src_w: u32,
    src_h: u32,
    scale: f32,
    max_dim: u32,
) -> (u32, u32, Vec<u8>) {
    if src_w == 0 || src_h == 0 || bgra.len() < (src_w as usize * src_h as usize * 4) {
        return (0, 0, Vec::new());
    }

    let mut target_w = (src_w as f32 * scale).round().max(1.0);
    let mut target_h = (src_h as f32 * scale).round().max(1.0);
    if target_w > max_dim as f32 || target_h > max_dim as f32 {
        let factor = (max_dim as f32 / target_w).min(max_dim as f32 / target_h);
        target_w = (target_w * factor).round().max(1.0);
        target_h = (target_h * factor).round().max(1.0);
    }

    let dst_w = target_w as u32;
    let dst_h = target_h as u32;
    let mut rgb = vec![0u8; dst_w as usize * dst_h as usize * 3];
    let sx_offsets: Vec<usize> = (0..dst_w)
        .map(|dx| (((dx as u64 * src_w as u64) / dst_w as u64).min(src_w as u64 - 1) as usize) * 4)
        .collect();

    for dy in 0..dst_h {
        let sy = ((dy as u64 * src_h as u64) / dst_h as u64).min(src_h as u64 - 1) as usize;
        let dst_row = dy as usize * dst_w as usize * 3;
        let src_row = sy * src_w as usize * 4;
        for (dx, &sx_off) in sx_offsets.iter().enumerate() {
            let s = src_row + sx_off;
            let d = dst_row + dx * 3;
            rgb[d] = bgra[s + 2];     // R
            rgb[d + 1] = bgra[s + 1]; // G
            rgb[d + 2] = bgra[s];     // B
        }
    }

    (dst_w, dst_h, rgb)
}

fn fast_sample_hash(bytes: &[u8]) -> u64 {
    let mut hash: u64 = 0xcbf29ce484222325;
    let step = 16;
    let mut i = 0;
    while i < bytes.len() {
        hash ^= bytes[i] as u64;
        hash = hash.wrapping_mul(0x100000001b3);
        i += step;
    }
    hash ^ (bytes.len() as u64)
}

fn windows_virtual_key_to_enigo_key(keycode: u16) -> Option<Key> {
    match keycode {
        0x08 => Some(Key::Backspace),
        0x09 => Some(Key::Tab),
        0x0D => Some(Key::Return),
        0x10 => Some(Key::Shift),
        0x11 => Some(Key::Control),
        0x12 => Some(Key::Option),
        0x14 => Some(Key::CapsLock),
        0x1B => Some(Key::Escape),
        0x20 => Some(Key::Space),
        0x21 => Some(Key::PageUp),
        0x22 => Some(Key::PageDown),
        0x23 => Some(Key::End),
        0x24 => Some(Key::Home),
        0x25 => Some(Key::LeftArrow),
        0x26 => Some(Key::UpArrow),
        0x27 => Some(Key::RightArrow),
        0x28 => Some(Key::DownArrow),
        0x2E => Some(Key::Delete),
        0x30..=0x39 => char::from_u32(keycode as u32).map(Key::Unicode),
        0x41..=0x5A => char::from_u32((keycode + 32) as u32).map(Key::Unicode),
        0x5B | 0x5C | 0xE0 | 0xE1 => Some(Key::Meta),
        0x60..=0x69 => Some(numpad_key(keycode - 0x60)),
        0x6A => Some(Key::Multiply),
        0x6B => Some(Key::Add),
        0x6D => Some(Key::Subtract),
        0x6E => Some(Key::Decimal),
        0x6F => Some(Key::Divide),
        0x70..=0x83 => function_key(keycode - 0x70 + 1),
        0xBA => Some(Key::Unicode(';')),
        0xBB => Some(Key::Unicode('=')),
        0xBC => Some(Key::Unicode(',')),
        0xBD => Some(Key::Unicode('-')),
        0xBE => Some(Key::Unicode('.')),
        0xBF => Some(Key::Unicode('/')),
        0xC0 => Some(Key::Unicode('`')),
        0xDB => Some(Key::Unicode('[')),
        0xDC => Some(Key::Unicode('\\')),
        0xDD => Some(Key::Unicode(']')),
        0xDE => Some(Key::Unicode('\'')),
        _ => None,
    }
}

fn numpad_key(index: u16) -> Key {
    match index {
        0 => Key::Numpad0,
        1 => Key::Numpad1,
        2 => Key::Numpad2,
        3 => Key::Numpad3,
        4 => Key::Numpad4,
        5 => Key::Numpad5,
        6 => Key::Numpad6,
        7 => Key::Numpad7,
        8 => Key::Numpad8,
        _ => Key::Numpad9,
    }
}

fn function_key(index: u16) -> Option<Key> {
    match index {
        1 => Some(Key::F1),
        2 => Some(Key::F2),
        3 => Some(Key::F3),
        4 => Some(Key::F4),
        5 => Some(Key::F5),
        6 => Some(Key::F6),
        7 => Some(Key::F7),
        8 => Some(Key::F8),
        9 => Some(Key::F9),
        10 => Some(Key::F10),
        11 => Some(Key::F11),
        12 => Some(Key::F12),
        13 => Some(Key::F13),
        14 => Some(Key::F14),
        15 => Some(Key::F15),
        16 => Some(Key::F16),
        17 => Some(Key::F17),
        18 => Some(Key::F18),
        19 => Some(Key::F19),
        20 => Some(Key::F20),
        _ => None,
    }
}

#[derive(Serialize)]
struct PlatformCapabilitiesDto {
    os_name: &'static str,
    can_capture_screen: bool,
    can_inject_input: bool,
    requires_screen_permission: bool,
    requires_accessibility_permission: bool,
    supports_hardware_video: bool,
}

impl From<platform::PlatformCapabilities> for PlatformCapabilitiesDto {
    fn from(value: platform::PlatformCapabilities) -> Self {
        Self {
            os_name: value.os_name,
            can_capture_screen: value.can_capture_screen,
            can_inject_input: value.can_inject_input,
            requires_screen_permission: value.requires_screen_permission,
            requires_accessibility_permission: value.requires_accessibility_permission,
            supports_hardware_video: value.supports_hardware_video,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_scale_bgra_to_rgb_downscales_and_swaps_channels() {
        // 4x2 BGRA image with [B=10, G=20, R=30, A=255]
        let mut bgra = Vec::with_capacity(4 * 2 * 4);
        for _ in 0..(4 * 2) {
            bgra.extend_from_slice(&[10, 20, 30, 255]);
        }
        let (w, h, rgb) = scale_bgra_to_rgb(&bgra, 4, 2, 0.5, 1920);
        assert_eq!((w, h), (2, 1));
        assert_eq!(rgb, vec![30, 20, 10, 30, 20, 10]);
    }

    #[cfg(target_os = "macos")]
    #[test]
    fn test_cg_keyboard() {
        use core_graphics::event::{CGEvent, CGKeyCode};
        use core_graphics::event_source::{CGEventSource, CGEventSourceStateID};

        let source = CGEventSource::new(CGEventSourceStateID::HIDSystemState).unwrap();
        let key_ev = CGEvent::new_keyboard_event(source, 0x00 as CGKeyCode, true);
        println!("CGEvent keyboard event created: {:?}", key_ev.is_ok());
        assert!(key_ev.is_ok());
    }

    #[cfg(target_os = "macos")]
    #[test]
    fn test_cg_mouse_fields() {
        use core_graphics::event::{CGEvent, CGEventType, CGMouseButton, EventField};
        use core_graphics::event_source::{CGEventSource, CGEventSourceStateID};
        use core_graphics::geometry::CGPoint;

        let source = CGEventSource::new(CGEventSourceStateID::HIDSystemState).unwrap();
        let pt = CGPoint::new(500.0, 500.0);
        let left_ev = CGEvent::new_mouse_event(source.clone(), CGEventType::LeftMouseDown, pt, CGMouseButton::Left).unwrap();
        println!("LeftMouseDown default button number: {}", left_ev.get_integer_value_field(EventField::MOUSE_EVENT_BUTTON_NUMBER));
        println!("LeftMouseDown default click state: {}", left_ev.get_integer_value_field(EventField::MOUSE_EVENT_CLICK_STATE));

        let right_ev = CGEvent::new_mouse_event(source.clone(), CGEventType::RightMouseDown, pt, CGMouseButton::Right).unwrap();
        println!("RightMouseDown default button number: {}", right_ev.get_integer_value_field(EventField::MOUSE_EVENT_BUTTON_NUMBER));
    }
}

