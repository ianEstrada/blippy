//! Configuración persistente (%APPDATA%\Blippy\config.json).

use serde::{Deserialize, Serialize};
use std::path::PathBuf;

use crate::bridge;
use crate::i18n::{self, tr, Language};
use crate::log::app_dir;

/// Qué imagen se graba. En config.json se guarda como "pantalla" / "juegos".
#[derive(Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Debug, Default)]
#[serde(from = "String", into = "&'static str")]
pub enum CaptureMode {
    /// Todo el monitor del juego (sin juego, el de la ventana activa).
    #[default]
    Screen,
    /// Solo el juego en pantalla completa mientras se ve (si no, negro).
    GamesOnly,
}

impl From<String> for CaptureMode {
    fn from(s: String) -> Self {
        if s == "juegos" {
            CaptureMode::GamesOnly
        } else {
            CaptureMode::Screen
        }
    }
}

impl From<CaptureMode> for &'static str {
    fn from(m: CaptureMode) -> Self {
        match m {
            CaptureMode::Screen => "pantalla",
            CaptureMode::GamesOnly => "juegos",
        }
    }
}

/// Duración del clip que se puede elegir. El máximo real de cada PC sale de su RAM (`max_seconds`).
pub const MIN_SECONDS: u32 = 5;
pub const MAX_SECONDS: u32 = 600;
/// Calidad de video (Mbps) que se puede elegir a mano en "Personalizada".
pub const MIN_MBPS: u32 = 5;
pub const MAX_MBPS: u32 = 150;
/// Resoluciones del clip que se pueden elegir (lado corto en px; 0 = como el monitor).
pub const RESOLUTIONS: [u32; 4] = [0, 1440, 1080, 720];

#[derive(Clone, Serialize, Deserialize, Debug, PartialEq)]
#[serde(default)]
pub struct Config {
    pub enabled: bool,
    pub output_dir: PathBuf,
    pub seconds: u32,
    pub hotkey_vk: u32,
    /// MOD_ALT = 1, MOD_CONTROL = 2, MOD_SHIFT = 4
    pub hotkey_mods: u32,
    pub fps: u32,
    pub bitrate_mbps: u32,
    /// Lado corto del video en px (720, 1080, 1440), con la forma del monitor y sin pasar de su resolución; 0 = la del
    /// monitor.
    pub resolution: u32,
    /// Audio del juego (el proceso en pantalla completa que se detecta solo, ver `game`).
    pub game_audio: bool,
    pub game_volume: u32,
    /// Audio del escritorio (todo lo demás: Discord, música, etc.).
    pub desktop_audio: bool,
    pub desktop_volume: u32,
    /// Micrófono (apagado por defecto). `mic_device` vacío = el predeterminado de Windows.
    pub mic_audio: bool,
    pub mic_volume: u32,
    pub mic_device: String,
    pub capture_mode: CaptureMode,
    /// Dibujar el cursor del mouse en el video (apagado por defecto; ver `cursor_on`).
    pub cursor: bool,
    pub sound_on_save: bool,
    /// Atajo global para pausar/reanudar la grabación (vk 0 = sin asignar).
    pub toggle_vk: u32,
    pub toggle_mods: u32,
    /// Atajo global para abrir el editor (vk 0 = sin asignar).
    pub editor_vk: u32,
    pub editor_mods: u32,
    /// Atajo global para abrir la carpeta de clips (vk 0 = sin asignar).
    pub folder_vk: u32,
    pub folder_mods: u32,
    /// Idioma de la interfaz ("auto" = el de Windows).
    pub language: Language,
}

/// Atajos globales: funcionan en cualquier momento, incluso dentro del juego.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum GlobalAction {
    SaveClip,
    ToggleRecording,
    OpenEditor,
    OpenFolder,
}

impl GlobalAction {
    pub const ALL: [GlobalAction; 4] =
        [GlobalAction::SaveClip, GlobalAction::ToggleRecording, GlobalAction::OpenEditor, GlobalAction::OpenFolder];

    /// Id para RegisterHotKey / WM_HOTKEY.
    pub fn id(self) -> i32 {
        self as i32 + 1
    }

    pub fn from_id(id: i32) -> Option<Self> {
        Self::ALL.into_iter().find(|a| a.id() == id)
    }

    pub fn label(self) -> &'static str {
        match self {
            GlobalAction::SaveClip => tr!("Guardar clip", "Save clip", "Salvar clipe"),
            GlobalAction::ToggleRecording => tr!("Pausar / reanudar grabación", "Pause / resume recording", "Pausar / retomar gravação"),
            GlobalAction::OpenEditor => tr!("Abrir el editor", "Open the editor", "Abrir o editor"),
            GlobalAction::OpenFolder => tr!("Abrir la carpeta de clips", "Open the clips folder", "Abrir a pasta de clipes"),
        }
    }
}

impl Default for Config {
    fn default() -> Self {
        Self {
            enabled: true,
            output_dir: default_output_dir(),
            seconds: 30,
            hotkey_vk: 0x78, // F9
            hotkey_mods: 0,
            fps: 60,
            bitrate_mbps: 30, // "Media"
            resolution: 0,
            game_audio: true,
            game_volume: 100,
            desktop_audio: true,
            desktop_volume: 100,
            mic_audio: false,
            mic_volume: 100,
            mic_device: String::new(),
            capture_mode: CaptureMode::Screen,
            cursor: false,
            sound_on_save: true,
            toggle_vk: 0,
            toggle_mods: 0,
            editor_vk: 0,
            editor_mods: 0,
            folder_vk: 0,
            folder_mods: 0,
            language: Language::Auto,
        }
    }
}

/// `full` achicado sin deformar (en pares) para que el lado corto no pase de `short`.
pub fn fit_short(full: (u32, u32), short: u32) -> (u32, u32) {
    let s = full.0.min(full.1);
    if short >= s {
        return full;
    }
    let k = |x: u32| ((x as u64 * short as u64 / s as u64) as u32).max(2) & !1;
    (k(full.0), k(full.1))
}

impl Config {
    /// Valores que obligan a reiniciar la captura de video si cambian (se pierde el buffer).
    pub fn video_params(&self) -> (bool, u32, u32, u32) {
        (self.enabled, self.fps, self.bitrate_mbps, self.resolution)
    }

    /// Tamaño del video (pares) para un monitor que se grabaría a `full`, con la resolución elegida.
    pub fn video_size(&self, full: (u32, u32)) -> (u32, u32) {
        match self.resolution {
            0 => full,
            r => fit_short(full, r),
        }
    }

    /// El cursor va solo con "Toda la pantalla" ("Solo juegos" graba el juego); con un juego detectado, tampoco
    /// (lo decide la grabadora).
    pub fn cursor_on(&self) -> bool {
        self.cursor && self.capture_mode == CaptureMode::Screen
    }

    pub fn audio_on(&self) -> bool {
        self.game_audio || self.desktop_audio || self.mic_audio
    }

    pub fn sanitize(&mut self) {
        unsafe {
            self.fps = crate::bridge::bb_sanitize_fps(self.fps);
            self.bitrate_mbps = crate::bridge::bb_sanitize_mbps(self.bitrate_mbps);
            self.seconds = crate::bridge::bb_sanitize_secs(self.seconds).min(self.max_seconds());
            self.resolution = crate::bridge::bb_sanitize_res(self.resolution);
            self.game_volume = crate::bridge::bb_sanitize_vol(self.game_volume, 100);
            self.desktop_volume = crate::bridge::bb_sanitize_vol(self.desktop_volume, 100);
            self.mic_volume = crate::bridge::bb_sanitize_vol(self.mic_volume, 200);
            self.hotkey_vk = crate::bridge::bb_sanitize_vk(self.hotkey_vk);
            if self.hotkey_vk == 0 {
                self.hotkey_vk = 0x78;
            }
            self.hotkey_mods = crate::bridge::bb_sanitize_mods(self.hotkey_mods);
            for a in GlobalAction::ALL {
                if a == GlobalAction::SaveClip {
                    continue;
                }
                let (vk, mods) = self.hotkey_mut(a);
                *mods = crate::bridge::bb_sanitize_mods(*mods);
                *vk = crate::bridge::bb_sanitize_vk(*vk);
            }
        }
        if self.output_dir.as_os_str().is_empty() {
            self.output_dir = default_output_dir();
        }
    }

    /// Tecla (vk, mods) de un atajo global; vk 0 = sin asignar.
    pub fn hotkey(&self, a: GlobalAction) -> (u32, u32) {
        match a {
            GlobalAction::SaveClip => (self.hotkey_vk, self.hotkey_mods),
            GlobalAction::ToggleRecording => (self.toggle_vk, self.toggle_mods),
            GlobalAction::OpenEditor => (self.editor_vk, self.editor_mods),
            GlobalAction::OpenFolder => (self.folder_vk, self.folder_mods),
        }
    }

    pub fn active_base_ram_mb(&self) -> u32 {
        unsafe {
            bridge::bb_ram_active_base_mb(
                self.game_audio as i32,
                self.desktop_audio as i32,
                self.mic_audio as i32,
            )
        }
    }

    pub fn typical_ram_mb(&self) -> u32 {
        unsafe {
            bridge::bb_ram_typical_mb(
                self.seconds,
                self.bitrate_mbps,
                self.game_audio as i32,
                self.desktop_audio as i32,
                self.mic_audio as i32,
            )
        }
    }

    pub fn high_motion_ram_mb(&self) -> u32 {
        unsafe {
            bridge::bb_ram_high_motion_mb(
                self.seconds,
                self.bitrate_mbps,
                self.game_audio as i32,
                self.desktop_audio as i32,
                self.mic_audio as i32,
            )
        }
    }

    pub fn max_seconds(&self) -> u32 {
        unsafe {
            bridge::bb_ram_max_seconds(
                self.bitrate_mbps,
                self.game_audio as i32,
                self.desktop_audio as i32,
                self.mic_audio as i32,
                total_ram(),
            )
        }
    }

    pub fn hotkey_mut(&mut self, a: GlobalAction) -> (&mut u32, &mut u32) {
        match a {
            GlobalAction::SaveClip => (&mut self.hotkey_vk, &mut self.hotkey_mods),
            GlobalAction::ToggleRecording => (&mut self.toggle_vk, &mut self.toggle_mods),
            GlobalAction::OpenEditor => (&mut self.editor_vk, &mut self.editor_mods),
            GlobalAction::OpenFolder => (&mut self.folder_vk, &mut self.folder_mods),
        }
    }
}

fn total_ram() -> u64 {
    static RAM: std::sync::OnceLock<u64> = std::sync::OnceLock::new();
    *RAM.get_or_init(|| unsafe { bridge::bb_total_ram_bytes() })
}

const FILE: &str = "config.json";

pub fn config_path() -> PathBuf {
    app_dir().join(FILE)
}

pub fn exists() -> bool {
    config_path().exists()
}

/// Lee config.json y aplica su idioma a este proceso (así cada ventana y la bandeja lo siguen al recargar).
pub fn load() -> Config {
    let mut cfg: Config = std::fs::read_to_string(config_path())
        .ok()
        .and_then(|s| serde_json::from_str(s.trim_start_matches('\u{feff}')).ok())
        .unwrap_or_default();
    cfg.sanitize();
    i18n::set(cfg.language);
    cfg
}

pub fn save(cfg: &Config) -> std::io::Result<()> {
    crate::log::write_file(FILE, &serde_json::to_string_pretty(cfg).unwrap_or_default())
}

pub fn config_mtime() -> Option<std::time::SystemTime> {
    let p = config_path().to_string_lossy().into_owned();
    let mut sec: i64 = 0;
    let mut nsec: u32 = 0;
    if unsafe { bridge::bb_file_mtime_unix(p.as_ptr(), p.len(), &mut sec, &mut nsec) } != 0 || sec < 0 {
        return None;
    }
    Some(std::time::UNIX_EPOCH + std::time::Duration::new(sec as u64, nsec))
}

fn default_output_dir() -> PathBuf {
    bridge::read_utf8_buf(1024, |p, c, l| unsafe { bridge::bb_default_videos_dir(p, c, l) })
        .map(PathBuf::from)
        .unwrap_or_default()
}
