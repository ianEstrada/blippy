//! C-ABI static library exposing the Blippy `eframe` Settings and Editor windows
//! so Blood `engine/main.blood` links them into a single `Blippy.exe`.

#![allow(dead_code)]

use std::path::PathBuf;

mod app;
mod bridge;
#[path = "../../../src/clipcache.rs"]
mod clipcache;
mod config;
#[path = "../../../src/editor/mod.rs"]
mod editor;
mod i18n;
mod log;
#[path = "../../../src/mf.rs"]
mod mf;
mod record;
#[path = "../../../src/settings/mod.rs"]
mod settings;
#[path = "../../../src/ui_kit/mod.rs"]
mod ui_kit;

/// Runs a Blippy UI window on the calling thread.
///
/// - `mode == 1`: Settings window (`settings::run()`). Returns `0`.
/// - `mode == 2`: Editor window (`editor::run(file)`), with optional UTF-8 path
///   slice `(path_ptr, path_len)`. Returns `0`.
/// - `mode == 4`: Apply update (`app::update::apply(target)`), with required UTF-8
///   target path slice `(path_ptr, path_len)`. Returns `0` on success, non-zero on error.
/// - Any other `mode`: Returns `-1` without side effects.
#[no_mangle]
pub extern "C" fn blippy_ui_run(mode: i32, path_ptr: *const u8, path_len: usize) -> i32 {
    match mode {
        1 => {
            app::update::cleanup();
            config::load();
            settings::run();
            0
        }
        2 => {
            let file = if !path_ptr.is_null() && path_len > 0 && path_len <= isize::MAX as usize {
                let bytes = unsafe { std::slice::from_raw_parts(path_ptr, path_len) };
                std::str::from_utf8(bytes).ok().map(PathBuf::from)
            } else {
                None
            };
            config::load();
            editor::run(file);
            0
        }
        4 => {
            if path_ptr.is_null() || path_len == 0 || path_len > isize::MAX as usize {
                return -1;
            }
            let bytes = unsafe { std::slice::from_raw_parts(path_ptr, path_len) };
            let Some(target) = std::str::from_utf8(bytes).ok().map(PathBuf::from) else {
                return -1;
            };
            app::update::apply(&target)
        }
        _ => -1,
    }
}
