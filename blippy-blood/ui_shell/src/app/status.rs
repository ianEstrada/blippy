//! Thin recorder-status shim writing atomically via C11 (`log::write_file` -> `bb_atomic_write_file`).

use std::path::PathBuf;

use serde::{Deserialize, Serialize};

use crate::log::{app_dir, write_file};
use crate::record::Device;

#[derive(Serialize, Deserialize, Default, Clone, PartialEq)]
pub struct Status {
    pub device: Option<Device>,
    pub error: Option<String>,
}

fn file() -> PathBuf {
    app_dir().join("recorder.json")
}

pub fn load() -> Status {
    std::fs::read_to_string(file())
        .ok()
        .and_then(|s| serde_json::from_str(&s).ok())
        .unwrap_or_default()
}

pub fn save(s: &Status) {
    let _ = write_file("recorder.json", &serde_json::to_string_pretty(s).unwrap_or_default());
}
