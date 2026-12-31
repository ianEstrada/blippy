//! Thin updater shim backed by delay-loaded C11 WinHTTP (`bb_https_get`) and atomic writes (`log::write_file`).

use std::path::{Path, PathBuf};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use anyhow::{anyhow, bail, Result};
use serde::{Deserialize, Serialize};

use super::mode::{tray_running, Mode, Window};
use crate::bridge;
use crate::i18n::{tr, trf};
use crate::log::{app_dir, log, write_file};

pub const REPO: &str = "ianEstrada/blippy";
const HOUR: u64 = 60 * 60;
const DAY: u64 = 24 * HOUR;
const MAX_JSON_BYTES: usize = 512 * 1024;
const MAX_HTTP_BYTES: usize = 16 * 1024 * 1024;

#[derive(Serialize, Deserialize, Default, Clone)]
pub struct State {
    pub last_check: u64,
    #[serde(default)]
    pub last_try: u64,
    pub latest: Option<String>,
    pub url: Option<String>,
    #[serde(default)]
    pub notes: Option<String>,
    #[serde(default)]
    pub ran: Option<String>,
    #[serde(default)]
    pub news: Option<String>,
}

fn state_file() -> PathBuf {
    app_dir().join("update.json")
}

pub fn load() -> State {
    std::fs::read_to_string(state_file())
        .ok()
        .and_then(|s| serde_json::from_str(s.trim_start_matches('\u{feff}')).ok())
        .unwrap_or_default()
}

fn save(s: &State) {
    let _ = write_file("update.json", &serde_json::to_string_pretty(s).unwrap_or_default());
}

pub fn current() -> &'static str {
    env!("CARGO_PKG_VERSION")
}

fn parse(v: &str) -> (u32, u32, u32) {
    let mut it = v
        .trim_start_matches('v')
        .split('.')
        .map(|x| x.trim().parse::<u32>().unwrap_or(0));
    (it.next().unwrap_or(0), it.next().unwrap_or(0), it.next().unwrap_or(0))
}

pub fn available() -> Option<(String, String)> {
    let s = load();
    let (v, url) = (s.latest?, s.url?);
    (parse(&v) > parse(current())).then_some((v, url))
}

pub fn notes(v: &str) -> Option<String> {
    let s = load();
    if s.latest.as_deref() != Some(v) {
        return None;
    }
    s.notes.filter(|n| !n.trim().is_empty())
}

pub fn news() -> Option<(String, String)> {
    let v = load().news?;
    let text = notes(&v)?;
    Some((v, text))
}

pub fn news_seen() {
    let mut s = load();
    s.news = None;
    save(&s);
}

pub fn check_now() -> Result<Option<String>> {
    let mut s = load();
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    fetch_and_save(&mut s, now)?;
    Ok(available().map(|(v, _)| v))
}

fn fetch_and_save(s: &mut State, now: u64) -> Result<()> {
    s.last_try = now;
    let r = fetch_latest().map(|(tag, url, notes)| {
        s.latest = Some(tag.trim_start_matches('v').to_string());
        s.url = Some(url);
        s.notes = notes;
        s.last_check = now;
    });
    save(s);
    r
}

pub fn watch(notify: impl Fn() + Send + 'static) {
    std::thread::spawn(move || {
        let mut told: Option<String> = None;
        loop {
            let mut s = load();
            let now = SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .map(|d| d.as_secs())
                .unwrap_or(0);
            if now.saturating_sub(s.last_check) >= DAY && now.saturating_sub(s.last_try) >= HOUR {
                if let Err(e) = fetch_and_save(&mut s, now) {
                    log(&format!("actualizaciones: {e}"));
                }
            }
            if let Some((v, _)) = available() {
                if told.as_ref() != Some(&v) {
                    log(&format!("hay una versión nueva: {v}"));
                    notify();
                    told = Some(v);
                }
            }
            std::thread::sleep(Duration::from_secs(HOUR));
        }
    });
}

#[derive(Deserialize)]
struct Release {
    tag_name: String,
    #[serde(default)]
    body: Option<String>,
    assets: Vec<Asset>,
}

#[derive(Deserialize)]
struct Asset {
    name: String,
    browser_download_url: String,
}

fn fetch_latest() -> Result<(String, String, Option<String>)> {
    let body = http_get(&format!("https://api.github.com/repos/{REPO}/releases/latest"), MAX_JSON_BYTES)?;
    let r: Release = serde_json::from_slice(&body)?;
    let a = r
        .assets
        .into_iter()
        .find(|a| a.name.eq_ignore_ascii_case("Blippy.exe"))
        .ok_or_else(|| anyhow!(tr!("la versión no tiene Blippy.exe", "the release has no Blippy.exe", "a versão não tem Blippy.exe")))?;
    Ok((r.tag_name, a.browser_download_url, r.body))
}

fn downloaded_path() -> PathBuf {
    std::env::temp_dir().join("Blippy-update.exe")
}

fn old_path(exe: &Path) -> PathBuf {
    exe.with_extension("old.exe")
}

pub fn download(url: &str) -> Result<PathBuf> {
    let data = http_get(url, MAX_HTTP_BYTES)?;
    if data.len() < 1_000_000 || &data[..2] != b"MZ" {
        bail!(tr!("la descarga no es un programa válido", "the download isn't a valid program", "o download não é um programa válido"));
    }
    let p = downloaded_path();
    std::fs::write(&p, data)?;
    Ok(p)
}

pub fn start_install(downloaded: &Path) -> Result<()> {
    let target = std::env::current_exe()?;
    Mode::ApplyUpdate(target).spawn(downloaded)?;
    Ok(())
}

pub fn apply(target: &Path) -> i32 {
    for _ in 0..100 {
        if !tray_running() && !Window::Settings.running() {
            break;
        }
        std::thread::sleep(Duration::from_millis(100));
    }
    let Ok(me) = std::env::current_exe() else {
        log("actualizar: no se encontró el programa descargado");
        return 1;
    };
    if let (Ok(me_c), Ok(target_c)) = (std::fs::canonicalize(&me), std::fs::canonicalize(target)) {
        if me_c == target_c {
            log("actualizar: origen y destino son el mismo archivo");
            return 1;
        }
    }
    let old = old_path(target);
    let _ = std::fs::remove_file(&old);
    if let Err(e) = std::fs::rename(target, &old) {
        log(&format!("actualizar: no se pudo mover la versión anterior: {e}"));
        return 1;
    }
    if let Err(e) = std::fs::copy(&me, target) {
        log(&format!("actualizar: no se pudo copiar la versión nueva: {e}"));
        let _ = std::fs::rename(&old, target);
        return 1;
    }
    log(&format!("Blippy actualizado a {}", current()));
    let _ = Mode::Tray { background: false }.spawn(target);
    0
}

pub fn cleanup() {
    let mut files = vec![downloaded_path()];
    if let Ok(me) = std::env::current_exe() {
        files.push(old_path(&me));
    }
    std::thread::spawn(move || {
        for _ in 0..30 {
            files.retain(|f| f.exists() && std::fs::remove_file(f).is_err());
            if files.is_empty() {
                return;
            }
            std::thread::sleep(Duration::from_secs(2));
        }
    });
}

fn http_get(url: &str, max_bytes: usize) -> Result<Vec<u8>> {
    if !url.starts_with("https://") {
        bail!("solo https");
    }
    let mut buf = vec![0u8; max_bytes];
    let mut out_len: u32 = 0;
    let rc = unsafe {
        bridge::bb_https_get(url.as_ptr(), url.len(), buf.as_mut_ptr(), buf.len(), &mut out_len)
    };
    if rc != 0 {
        if rc <= -1000 {
            let status = (-rc) - 1000;
            if status == 403 || status == 429 {
                bail!(tr!(
                    "GitHub está limitando las consultas desde tu conexión. Probá de nuevo en un rato",
                    "GitHub is rate-limiting requests from your connection. Try again in a while",
                    "O GitHub está limitando as consultas da sua conexão. Tente de novo daqui a pouco"
                ));
            }
            bail!(trf!("el servidor respondió {status}", "the server answered {status}", "o servidor respondeu {status}"));
        }
        bail!(trf!("error de red ({rc})", "network error ({rc})", "erro de rede ({rc})"));
    }
    if (out_len as usize) > buf.len() {
        bail!(tr!("respuesta inválida del servidor", "invalid server response", "resposta inválida do servidor"));
    }
    buf.truncate(out_len as usize);
    Ok(buf)
}
