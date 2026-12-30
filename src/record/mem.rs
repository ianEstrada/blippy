//! Win32 memory trimming, EcoQoS power throttling, and DXGI GPU cache trim helpers.

use core::ffi::c_void;
use windows::core::Interface;
use windows::Win32::Graphics::Direct3D11::ID3D11Device;
use windows::Win32::Graphics::Dxgi::IDXGIDevice3;
use windows::Win32::System::Memory::{SetProcessWorkingSetSizeEx, SETPROCESSWORKINGSETSIZEEX_FLAGS};
use windows::Win32::System::Threading::{
    GetCurrentProcess, ProcessPowerThrottling, SetProcessInformation,
    PROCESS_POWER_THROTTLING_CURRENT_VERSION, PROCESS_POWER_THROTTLING_EXECUTION_SPEED,
    PROCESS_POWER_THROTTLING_STATE,
};

/// Asks Windows to trim unreferenced pages from the process working set.
pub fn trim_working_set() {
    unsafe {
        let _ = SetProcessWorkingSetSizeEx(
            GetCurrentProcess(),
            usize::MAX,
            usize::MAX,
            SETPROCESSWORKINGSETSIZEEX_FLAGS(0),
        );
    }
}

/// Enables or disables Windows EcoQoS (execution speed power throttling) for this process.
pub fn set_eco_qos(enable: bool) {
    let state = PROCESS_POWER_THROTTLING_STATE {
        Version: PROCESS_POWER_THROTTLING_CURRENT_VERSION,
        ControlMask: PROCESS_POWER_THROTTLING_EXECUTION_SPEED,
        StateMask: if enable { PROCESS_POWER_THROTTLING_EXECUTION_SPEED } else { 0 },
    };
    unsafe {
        let _ = SetProcessInformation(
            GetCurrentProcess(),
            ProcessPowerThrottling,
            &state as *const _ as *const c_void,
            std::mem::size_of::<PROCESS_POWER_THROTTLING_STATE>() as u32,
        );
    }
}

/// Hints the DXGI driver to trim temporary GPU memory owned by `device`.
// Wired in Wave 2.
#[allow(dead_code)]
pub fn trim_dxgi(device: &ID3D11Device) {
    if let Ok(dxgi) = device.cast::<IDXGIDevice3>() {
        unsafe {
            dxgi.Trim();
        }
    }
}

/// Reclaims freed heap pages and trims the process working set.
pub fn reclaim_all() {
    // `mimalloc` 0.1 does not expose `mi_collect`; rely on its default eager purge.
    trim_working_set();
}
