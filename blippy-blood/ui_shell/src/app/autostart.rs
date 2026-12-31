//! Thin autostart shim backed by C11 (`win_ui_bridge.c`).

use crate::bridge;

pub fn enabled() -> bool {
    unsafe { bridge::bb_autostart_enabled() != 0 }
}

pub fn set(on: bool) {
    unsafe {
        let _ = bridge::bb_autostart_set(if on { 1 } else { 0 });
    }
}

pub fn repair() {
    if enabled() {
        set(true);
    }
}
