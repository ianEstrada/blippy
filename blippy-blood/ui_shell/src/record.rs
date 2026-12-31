//! Thin `crate::record` shim for the UI static library.
//! Blood/C11 owns all recording, capture, encoding, muxing, and WASAPI mic enumeration.

use serde::{Deserialize, Serialize};

#[derive(Clone, PartialEq, Debug, Serialize, Deserialize)]
pub enum Device {
    Gpu(Option<String>),
    Cpu,
}

pub const CPU_MAX_SHORT: u32 = 1080;
pub const CPU_MAX_FPS: u32 = 30;

pub mod audio {
    use serde::Deserialize;

    use crate::bridge;

    #[derive(Deserialize)]
    struct MicEntry {
        id: String,
        name: String,
    }

    pub fn capture_devices() -> Vec<(String, String)> {
        let Some(json) = bridge::read_utf8_buf(32 * 1024, |p, c, l| unsafe {
            bridge::bb_list_mics_json(p, c, l)
        }) else {
            return Vec::new();
        };
        serde_json::from_str::<Vec<MicEntry>>(&json)
            .unwrap_or_default()
            .into_iter()
            .map(|m| (m.id, m.name))
            .collect()
    }
}
