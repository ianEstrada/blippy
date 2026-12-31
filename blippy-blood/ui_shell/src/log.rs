//! Thin app-dir / atomic-write / log shim backed by C11 (`win_ui_bridge.c`).

use std::path::PathBuf;

use crate::bridge;

pub fn app_dir() -> PathBuf {
    bridge::read_utf8_buf(1024, |p, c, l| unsafe { bridge::bb_app_dir(p, c, l) })
        .map(PathBuf::from)
        .unwrap_or_else(|| std::env::temp_dir().join("Blippy"))
}

pub fn write_file(name: &str, contents: &str) -> std::io::Result<()> {
    let full = app_dir().join(name).to_string_lossy().into_owned();
    let rc = unsafe {
        bridge::bb_atomic_write_file(
            full.as_ptr(),
            full.len(),
            contents.as_ptr(),
            contents.len(),
        )
    };
    if rc == 0 {
        Ok(())
    } else {
        Err(std::io::Error::new(
            std::io::ErrorKind::Other,
            format!("bb_atomic_write_file failed ({rc})"),
        ))
    }
}

pub fn file_stamp() -> String {
    bridge::read_utf8_buf(64, |p, c, l| unsafe { bridge::win_local_stamp(p, c, l) })
        .unwrap_or_else(|| "clip".into())
}

pub fn log(msg: &str) {
    unsafe {
        let _ = bridge::bb_log_append(msg.as_ptr(), msg.len());
    }
    #[cfg(debug_assertions)]
    eprintln!("{msg}");
}

pub fn keep_crashes(process: &'static str) {
    std::panic::set_hook(Box::new(move |info| {
        let thread = std::thread::current();
        let at = info
            .location()
            .map(|l| format!(" en {}:{}:{}", l.file(), l.line(), l.column()))
            .unwrap_or_default();
        let msg = info.payload_as_str().unwrap_or("(sin texto)");
        log(&format!(
            "pánico ({process}, hilo {}){at}: {msg}",
            thread.name().unwrap_or("sin nombre")
        ));
    }));
}
