/// Pure-Rust macOS virtual key mapping and modifier flag state tracking.
///
/// Shared between `gupt-core` and the `gupt-desktop` Tauri shell so both
/// components map Windows-style virtual keycodes (sent by browsers/clients)
/// to macOS CGKeyCode values and maintain accurate `CGEventFlags` bitmasks.

pub const FLAG_ALPHA_SHIFT: u64 = 0x0001_0000; // Caps Lock
pub const FLAG_SHIFT: u64 = 0x0002_0000;
pub const FLAG_CONTROL: u64 = 0x0004_0000;
pub const FLAG_ALTERNATE: u64 = 0x0008_0000; // Option / Alt
pub const FLAG_COMMAND: u64 = 0x0010_0000; // Command / Meta

#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct MacModifierState {
    pub left_shift: bool,
    pub right_shift: bool,
    pub left_control: bool,
    pub right_control: bool,
    pub left_alternate: bool,
    pub right_alternate: bool,
    pub left_command: bool,
    pub right_command: bool,
    pub caps_lock: bool,
}

impl MacModifierState {
    pub fn update(&mut self, vk: u16, is_down: bool) -> bool {
        match vk {
            0x10 | 0xA0 => {
                self.left_shift = is_down;
                if vk == 0x10 && !is_down {
                    self.right_shift = false;
                }
                true
            }
            0xA1 => {
                self.right_shift = is_down;
                true
            }
            0x11 | 0xA2 => {
                self.left_control = is_down;
                if vk == 0x11 && !is_down {
                    self.right_control = false;
                }
                true
            }
            0xA3 => {
                self.right_control = is_down;
                true
            }
            0x12 | 0xA4 => {
                self.left_alternate = is_down;
                if vk == 0x12 && !is_down {
                    self.right_alternate = false;
                }
                true
            }
            0xA5 => {
                self.right_alternate = is_down;
                true
            }
            0x5B | 0xE0 => {
                self.left_command = is_down;
                true
            }
            0x5C | 0x5D | 0xE1 => {
                self.right_command = is_down;
                true
            }
            0x14 => {
                if is_down {
                    self.caps_lock = !self.caps_lock;
                }
                true
            }
            _ => false,
        }
    }

    pub fn clear(&mut self) {
        *self = Self::default();
    }

    pub fn flags_bits(&self) -> u64 {
        let mut bits = 0u64;
        if self.left_shift || self.right_shift {
            bits |= FLAG_SHIFT;
        }
        if self.left_control || self.right_control {
            bits |= FLAG_CONTROL;
        }
        if self.left_alternate || self.right_alternate {
            bits |= FLAG_ALTERNATE;
        }
        if self.left_command || self.right_command {
            bits |= FLAG_COMMAND;
        }
        if self.caps_lock {
            bits |= FLAG_ALPHA_SHIFT;
        }
        bits
    }
}

pub fn windows_virtual_key_to_mac_key(keycode: u16) -> Option<u16> {
    match keycode {
        // Letters (VK_A 0x41 ..= VK_Z 0x5A)
        0x41 => Some(0x00), // A
        0x42 => Some(0x0B), // B
        0x43 => Some(0x08), // C
        0x44 => Some(0x02), // D
        0x45 => Some(0x0E), // E
        0x46 => Some(0x03), // F
        0x47 => Some(0x05), // G
        0x48 => Some(0x04), // H
        0x49 => Some(0x22), // I
        0x4A => Some(0x26), // J
        0x4B => Some(0x28), // K
        0x4C => Some(0x25), // L
        0x4D => Some(0x2E), // M
        0x4E => Some(0x2D), // N
        0x4F => Some(0x1F), // O
        0x50 => Some(0x23), // P
        0x51 => Some(0x0C), // Q
        0x52 => Some(0x0F), // R
        0x53 => Some(0x01), // S
        0x54 => Some(0x11), // T
        0x55 => Some(0x20), // U
        0x56 => Some(0x09), // V
        0x57 => Some(0x0D), // W
        0x58 => Some(0x07), // X
        0x59 => Some(0x10), // Y
        0x5A => Some(0x06), // Z

        // Digits (0x30 ..= 0x39)
        0x30 => Some(0x1D), // 0
        0x31 => Some(0x12), // 1
        0x32 => Some(0x13), // 2
        0x33 => Some(0x14), // 3
        0x34 => Some(0x15), // 4
        0x35 => Some(0x17), // 5
        0x36 => Some(0x16), // 6
        0x37 => Some(0x1A), // 7
        0x38 => Some(0x1C), // 8
        0x39 => Some(0x19), // 9

        // Navigation & Control
        0x08 => Some(0x33), // Backspace / Delete
        0x09 => Some(0x30), // Tab
        0x0D => Some(0x24), // Return / Enter
        0x10 | 0xA0 => Some(0x38), // Left Shift
        0xA1 => Some(0x3C), // Right Shift
        0x11 | 0xA2 => Some(0x3B), // Left Control
        0xA3 => Some(0x3E), // Right Control
        0x12 | 0xA4 => Some(0x3A), // Left Option / Alt
        0xA5 => Some(0x3D), // Right Option / Alt
        0x14 => Some(0x39), // CapsLock
        0x1B => Some(0x35), // Escape
        0x20 => Some(0x31), // Space
        0x21 => Some(0x74), // PageUp
        0x22 => Some(0x79), // PageDown
        0x23 => Some(0x77), // End
        0x24 => Some(0x73), // Home
        0x25 => Some(0x7B), // Left Arrow
        0x26 => Some(0x7E), // Up Arrow
        0x27 => Some(0x7C), // Right Arrow
        0x28 => Some(0x7D), // Down Arrow
        0x2E => Some(0x75), // Forward Delete
        0x5B | 0xE0 => Some(0x37), // Left Command / Meta (Win)
        0x5C | 0x5D | 0xE1 => Some(0x36), // Right Command (WebKit keyCode 93 = 0x5D)

        // Punctuation & Symbols
        0xBA => Some(0x29), // ;
        0xBB => Some(0x18), // =
        0xBC => Some(0x2B), // ,
        0xBD => Some(0x1B), // -
        0xBE => Some(0x2F), // .
        0xBF => Some(0x2C), // /
        0xC0 => Some(0x32), // `
        0xDB => Some(0x21), // [
        0xDC => Some(0x2A), // \
        0xDD => Some(0x1E), // ]
        0xDE => Some(0x27), // '

        // Function keys F1 - F12
        0x70 => Some(0x7A), // F1
        0x71 => Some(0x78), // F2
        0x72 => Some(0x63), // F3
        0x73 => Some(0x76), // F4
        0x74 => Some(0x60), // F5
        0x75 => Some(0x61), // F6
        0x76 => Some(0x62), // F7
        0x77 => Some(0x64), // F8
        0x78 => Some(0x65), // F9
        0x79 => Some(0x6D), // F10
        0x7A => Some(0x67), // F11
        0x7B => Some(0x6F), // F12

        // Numpad (0x60 ..= 0x69)
        0x60 => Some(0x52), // Num 0
        0x61 => Some(0x53), // Num 1
        0x62 => Some(0x54), // Num 2
        0x63 => Some(0x55), // Num 3
        0x64 => Some(0x56), // Num 4
        0x65 => Some(0x57), // Num 5
        0x66 => Some(0x58), // Num 6
        0x67 => Some(0x59), // Num 7
        0x68 => Some(0x5B), // Num 8
        0x69 => Some(0x5C), // Num 9
        0x6A => Some(0x43), // Num *
        0x6B => Some(0x45), // Num +
        0x6D => Some(0x4E), // Num -
        0x6E => Some(0x41), // Num .
        0x6F => Some(0x4B), // Num /

        _ => None,
    }
}

#[cfg(test)]
mod tests {
    use super::{
        windows_virtual_key_to_mac_key, MacModifierState, FLAG_ALPHA_SHIFT, FLAG_ALTERNATE,
        FLAG_COMMAND, FLAG_CONTROL, FLAG_SHIFT,
    };

    #[test]
    fn maps_command_and_extended_modifiers() {
        assert_eq!(windows_virtual_key_to_mac_key(0x5B), Some(0x37)); // Left Cmd
        assert_eq!(windows_virtual_key_to_mac_key(0x5D), Some(0x36)); // Right Cmd (WebKit 93)
        assert_eq!(windows_virtual_key_to_mac_key(0xA1), Some(0x3C)); // Right Shift
        assert_eq!(windows_virtual_key_to_mac_key(0xA3), Some(0x3E)); // Right Ctrl
        assert_eq!(windows_virtual_key_to_mac_key(0xA5), Some(0x3D)); // Right Option
        assert_eq!(windows_virtual_key_to_mac_key(0x43), Some(0x08)); // C
    }

    #[test]
    fn tracks_modifier_flags_across_press_and_release() {
        let mut mods = MacModifierState::default();
        assert_eq!(mods.flags_bits(), 0);

        assert!(mods.update(0x5B, true)); // Left Cmd down
        assert!(mods.update(0x10, true)); // Shift down
        assert_eq!(mods.flags_bits(), FLAG_COMMAND | FLAG_SHIFT);

        assert!(!mods.update(0x43, true)); // 'C' is not a modifier
        assert_eq!(mods.flags_bits(), FLAG_COMMAND | FLAG_SHIFT);

        assert!(mods.update(0x5D, true)); // Right Cmd also down
        assert!(mods.update(0x5B, false)); // Left Cmd up -> Right Cmd still held
        assert_eq!(mods.flags_bits(), FLAG_COMMAND | FLAG_SHIFT);

        assert!(mods.update(0x5D, false)); // Right Cmd up
        assert!(mods.update(0x10, false)); // Shift up
        assert_eq!(mods.flags_bits(), 0);
    }

    #[test]
    fn tracks_control_alternate_and_caps_lock() {
        let mut mods = MacModifierState::default();
        mods.update(0x11, true);
        mods.update(0x12, true);
        mods.update(0x14, true); // CapsLock toggle ON
        assert_eq!(
            mods.flags_bits(),
            FLAG_CONTROL | FLAG_ALTERNATE | FLAG_ALPHA_SHIFT
        );
        mods.update(0x14, false); // KeyUp does not toggle CapsLock off
        assert_eq!(
            mods.flags_bits(),
            FLAG_CONTROL | FLAG_ALTERNATE | FLAG_ALPHA_SHIFT
        );
        mods.clear();
        assert_eq!(mods.flags_bits(), 0);
    }
}
