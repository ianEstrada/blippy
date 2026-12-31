//! Shared app submodules: migrated Blood/C11 shims for `autostart`, `keys`, `mode`, `status`, and `update`.
//! Zero WinHttp or Registry code left in Rust.

#[path = "app/autostart.rs"]
pub mod autostart;
#[path = "app/keys.rs"]
pub mod keys;
#[path = "app/mode.rs"]
pub mod mode;
#[path = "app/status.rs"]
pub mod status;
#[path = "app/update.rs"]
pub mod update;
