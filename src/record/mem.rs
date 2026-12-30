//! Win32 memory trimming and DXGI GPU cache trim helpers.

use windows::core::Interface;
use windows::Win32::Graphics::Direct3D11::ID3D11Device;
use windows::Win32::Graphics::Dxgi::IDXGIDevice3;
use windows::Win32::System::Memory::{SetProcessWorkingSetSizeEx, SETPROCESSWORKINGSETSIZEEX_FLAGS};
use windows::Win32::System::Threading::GetCurrentProcess;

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

/// Hints the DXGI driver to trim temporary GPU memory owned by `device`.
pub fn trim_dxgi(device: &ID3D11Device) {
    if let Ok(dxgi) = device.cast::<IDXGIDevice3>() {
        unsafe {
            dxgi.Trim();
        }
    }
}

/// Trims unreferenced pages from the process working set.
pub fn reclaim_all() {
    trim_working_set();
}
