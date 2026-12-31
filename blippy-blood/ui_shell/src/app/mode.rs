//! Thin process-mode & tray IPC shim backed by C11 (`win_ui_bridge.c`).

use std::ffi::OsString;
use std::path::{Path, PathBuf};

use windows::core::{HSTRING, PCWSTR};
use windows::Win32::Foundation::{CloseHandle, HWND, LPARAM, WPARAM};
use windows::Win32::System::Threading::{OpenMutexW, SYNCHRONIZATION_SYNCHRONIZE};
use windows::Win32::UI::WindowsAndMessaging::{FindWindowW, PostMessageW, WM_APP, WM_CLOSE};

use crate::bridge;
use crate::i18n::{self, Lang};
use crate::ui_kit::window::find_own_window;

const APPLY_UPDATE: &str = "--apply-update";
const SETTINGS: &str = "--settings";
const EDITOR: &str = "--editor";
const BACKGROUND: &str = "--background";

pub enum Mode {
    Tray { background: bool },
    Settings,
    Editor(Option<PathBuf>),
    ApplyUpdate(PathBuf),
}

impl Mode {
    pub fn parse(args: &[String]) -> Mode {
        let after = |flag: &str| args.iter().position(|a| a == flag).map(|i| args.get(i + 1).map(PathBuf::from));
        if let Some(target) = after(APPLY_UPDATE) {
            Mode::ApplyUpdate(target.unwrap_or_default())
        } else if args.iter().any(|a| a == SETTINGS) {
            Mode::Settings
        } else if let Some(file) = after(EDITOR) {
            Mode::Editor(file)
        } else {
            Mode::Tray { background: args.iter().any(|a| a == BACKGROUND) }
        }
    }

    pub fn name(&self) -> &'static str {
        match self {
            Mode::Tray { .. } => "grabadora",
            Mode::Settings => "ajustes",
            Mode::Editor(_) => "editor",
            Mode::ApplyUpdate(_) => "actualizador",
        }
    }

    fn args(&self) -> Vec<OsString> {
        match self {
            Mode::Tray { background: false } => vec![],
            Mode::Tray { background: true } => vec![BACKGROUND.into()],
            Mode::Settings => vec![SETTINGS.into()],
            Mode::Editor(None) => vec![EDITOR.into()],
            Mode::Editor(Some(f)) => vec![EDITOR.into(), f.into()],
            Mode::ApplyUpdate(t) => vec![APPLY_UPDATE.into(), t.into()],
        }
    }

    pub fn spawn(&self, exe: &Path) -> std::io::Result<()> {
        use std::os::windows::process::CommandExt;
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        std::process::Command::new(exe)
            .args(self.args())
            .creation_flags(CREATE_NO_WINDOW)
            .spawn()
            .map(|_| ())
    }

    pub fn launch(&self) {
        let (code, arg) = match self {
            Mode::Tray { background: true } => (0, String::new()),
            Mode::Tray { background: false } => (3, String::new()),
            Mode::Settings => (1, String::new()),
            Mode::Editor(f) => (2, f.as_ref().map(|p| p.to_string_lossy().into_owned()).unwrap_or_default()),
            Mode::ApplyUpdate(t) => (4, t.to_string_lossy().into_owned()),
        };
        let ptr = if arg.is_empty() { std::ptr::null() } else { arg.as_ptr() };
        unsafe {
            let _ = bridge::bb_spawn_mode(code, ptr, arg.len());
        }
    }

    pub fn command_line(&self, exe: &Path) -> String {
        let mut s = format!("\"{}\"", exe.display());
        for a in self.args() {
            s.push(' ');
            s.push_str(&a.to_string_lossy());
        }
        s
    }
}

#[derive(Clone, Copy)]
pub enum Window {
    Settings,
    Editor,
}

impl Window {
    pub fn title(self) -> String {
        self.title_in(i18n::lang()).to_owned()
    }

    fn title_in(self, lang: Lang) -> &'static str {
        match (self, lang) {
            (Window::Settings, _) => "Blippy",
            (Window::Editor, Lang::Es) => "Editor de Blippy",
            (Window::Editor, Lang::En) => "Blippy Editor",
            (Window::Editor, Lang::Pt) => "Editor do Blippy",
        }
    }

    pub fn find(self) -> Option<HWND> {
        Lang::ALL.into_iter().find_map(|l| find_own_window(self.title_in(l)))
    }

    pub fn mutex(self) -> HSTRING {
        match self {
            Window::Settings => "Local\\Blippy.Settings".into(),
            Window::Editor => "Local\\Blippy.Editor".into(),
        }
    }

    pub fn running(self) -> bool {
        unsafe {
            match OpenMutexW(SYNCHRONIZATION_SYNCHRONIZE, false, &self.mutex()) {
                Ok(h) => {
                    let _ = CloseHandle(h);
                    true
                }
                Err(_) => false,
            }
        }
    }

    pub fn close(self) {
        if let Some(h) = self.find() {
            unsafe {
                let _ = PostMessageW(h, WM_CLOSE, WPARAM(0), LPARAM(0));
            }
        }
    }
}

pub const WM_TRAY: u32 = WM_APP + 1;
pub const WM_RELOAD: u32 = WM_APP + 2;
pub const WM_REC_EVENT: u32 = WM_APP + 3;
pub const WM_HOTKEY_SUSPEND: u32 = WM_APP + 5;
pub const WM_UPDATE: u32 = WM_APP + 6;

pub fn tray_mutex() -> HSTRING {
    "Local\\Blippy.Main".into()
}

pub fn tray_class() -> HSTRING {
    "BlippyHostWindow".into()
}

pub fn find_tray() -> Option<HWND> {
    unsafe { FindWindowW(&tray_class(), PCWSTR::null()).ok().filter(|h| !h.is_invalid()) }
}

pub fn tray_running() -> bool {
    unsafe { bridge::bb_tray_running() != 0 }
}

pub fn tray_pid() -> Option<u32> {
    let pid = unsafe { bridge::bb_tray_pid() };
    (pid != 0).then_some(pid)
}

pub fn post_tray(msg: u32, wp: usize) -> bool {
    unsafe { bridge::bb_post_tray(msg, wp as u64) != 0 }
}

pub fn close_tray() {
    post_tray(WM_CLOSE, 0);
}
