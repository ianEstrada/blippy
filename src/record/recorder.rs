//! Hilo de grabación: captura -> NV12 -> encoder -> buffer en RAM. Guarda clips a pedido.
//! Se despierta exactamente `fps` veces por segundo con un temporizador de alta resolución (y cada 4 ms mientras haya
//! cuadros esperando al encoder, o hasta 50 ms en escritorio quieto sin juego).

use std::sync::mpsc::{self, Receiver, RecvTimeoutError, TryRecvError};
use std::sync::Arc;
use std::time::Duration;

use anyhow::Result;
use windows::core::Interface;
use windows::Win32::Graphics::Direct3D11::{
    ID3D11Device, ID3D11DeviceContext, ID3D11Texture2D, D3D11_BIND_RENDER_TARGET,
    D3D11_TEXTURE2D_DESC, D3D11_USAGE_DEFAULT,
};
use windows::Win32::Graphics::Dxgi::Common::{
    DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_MODE_ROTATION_IDENTITY, DXGI_MODE_ROTATION_UNSPECIFIED,
    DXGI_SAMPLE_DESC,
};
use windows::Win32::Graphics::Gdi::HMONITOR;
use windows::Win32::System::Threading::{GetCurrentThread, SetThreadPriority, THREAD_PRIORITY_ABOVE_NORMAL};

use super::audio::{self, Audio, AudioBuf, Source};
use super::capture::{Aim, Capture, DeviceLost, Frame};
use super::clock::{now_100ns, Timer};
use super::convert::Converter;
use super::encoder::{Device, Encoder};
use super::mem;
use super::qoa::{self, QoaRing};
use super::ring::VideoRing;
use super::{game, mux};
use crate::i18n::tr;
use crate::config::{CaptureMode, Config};
use crate::editor::library::clean_name;
use crate::log::{file_stamp, log};
use crate::mf::{frames_at, Mf};
use crate::ui_kit::sound;

pub enum Cmd {
    Save,
    /// Cambios que no necesitan reiniciar el video (duración, audio, sonido, carpeta).
    Update(Config),
    Stop,
}

/// La bandeja solo usa algunos datos; los modos de prueba (`devtools`) los imprimen todos.
#[cfg_attr(not(feature = "devtools"), allow(dead_code))]
pub enum Event {
    /// Empezó a grabar, codificando con esto.
    Started(Device),
    Saved(std::path::PathBuf),
    SaveFailed(String),
    Error(String),
    /// Cambió el juego detectado (nombre del ejecutable sin ".exe").
    Game(Option<String>),
}

pub type Notify = Arc<dyn Fn(Event) + Send + Sync>;

pub struct Recorder {
    tx: mpsc::Sender<Cmd>,
    handle: Option<std::thread::JoinHandle<()>>,
}

impl Recorder {
    pub fn start(cfg: Config, notify: Notify) -> Self {
        let (tx, rx) = mpsc::channel();
        let handle = std::thread::Builder::new()
            .name("blippy-rec".into())
            .spawn(move || thread_main(cfg, rx, notify))
            .ok();
        Self { tx, handle }
    }

    pub fn save(&self) {
        let _ = self.tx.send(Cmd::Save);
    }

    pub fn update(&self, cfg: Config) {
        let _ = self.tx.send(Cmd::Update(cfg));
    }
}

impl Drop for Recorder {
    fn drop(&mut self) {
        let _ = self.tx.send(Cmd::Stop);
        if let Some(h) = self.handle.take() {
            let _ = h.join();
        }
    }
}

enum End {
    Stop,
    /// En modo "Solo juegos" no hay juego hace `IDLE_GRACE`: soltar captura, encoder y audio hasta que aparezca uno.
    Idle,
    /// Volver a empezar grabando este monitor (el del juego).
    Restart(HMONITOR),
    /// Volver a empezar en NV12 porque la textura de captura no es compatible con NVENC directo (BGRA).
    RestartNv12(HMONITOR),
    /// Se perdió la placa al pasar a `on`: volver a empezar grabando `back` (el de antes) y no probar más `on`.
    Lost { on: HMONITOR, back: HMONITOR },
}

/// Qué monitor graba cada sesión al empezar.
#[derive(Default)]
struct Target {
    /// El del juego que pidió reiniciar (ya se graba a su resolución: no se vuelve a pedir) o el de antes de perder
    /// la placa. Si no hay, el del juego o el de la ventana activa.
    monitor: Option<HMONITOR>,
    /// Los que hicieron perder la placa al pasar a ellos: no se vuelven a probar.
    lost_on: Vec<HMONITOR>,
    /// Forzar ruta NV12 cuando la captura de este monitor no admite BGRA directo.
    force_nv12: bool,
}

/// Cada cuánto se vuelve a intentar grabar después de un error.
const RETRY: Duration = Duration::from_secs(3);

/// Tiempo sin juego en modo "Solo juegos" antes de soltar captura, encoder y audio (100 ns).
const IDLE_GRACE: i64 = 50_000_000;

/// Cada cuánto se vuelve a buscar un juego mientras la grabadora está en espera.
const IDLE_POLL: Duration = Duration::from_millis(1500);

fn should_idle(mode: CaptureMode, has_game: bool, no_game_elapsed: i64, grace: i64) -> bool {
    mode == CaptureMode::GamesOnly && !has_game && no_game_elapsed >= grace
}

/// En modo "Solo juegos" espera sin crear captura, encoder ni audio hasta que aparezca un juego
/// (o cambie el modo a "Pantalla"). Devuelve false si hay que terminar el hilo.
fn wait_for_game(cfg: &mut Config, rx: &Receiver<Cmd>, notify: &Notify) -> bool {
    if cfg.capture_mode != CaptureMode::GamesOnly {
        return true;
    }
    let mut detector = game::Detector::default();
    let t_idle = now_100ns();
    detector.poll(0);
    if detector.pid().is_some() {
        return true;
    }
    log("en espera: no hay juego detectado (modo \"Solo juegos\")");
    while cfg.capture_mode == CaptureMode::GamesOnly && detector.pid().is_none() {
        match rx.recv_timeout(IDLE_POLL) {
            Ok(Cmd::Stop) | Err(RecvTimeoutError::Disconnected) => return false,
            Ok(Cmd::Update(c)) => *cfg = c,
            Ok(Cmd::Save) => notify(Event::SaveFailed(
                tr!(
                    "Blippy no está grabando: no hay juego detectado",
                    "Blippy isn't recording: no game detected",
                    "O Blippy não está gravando: nenhum jogo detectado"
                )
                .into(),
            )),
            Err(RecvTimeoutError::Timeout) => {
                detector.poll(now_100ns() - t_idle);
            }
        }
    }
    true
}

fn thread_main(mut cfg: Config, rx: Receiver<Cmd>, notify: Notify) {
    let _mf = Mf::init();
    unsafe {
        let _ = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    }
    #[cfg(feature = "devtools")]
    crate::devtools::crash_at("grabadora");
    let mut target = Target::default();
    // El último error avisado: mientras se repita en cada reintento, no se vuelve a anotar ni avisar.
    let mut failing = None;
    // Una vez que el encoder rechazó un tamaño que no es múltiplo de 16, se graba siempre alineado.
    let mut align = false;
    loop {
        if !wait_for_game(&mut cfg, &rx, &notify) {
            break;
        }
        let mut untested = None;
        match session(&mut cfg, &rx, &notify, &target, &mut failing, align, &mut untested) {
            Ok(End::Stop) => break,
            Ok(End::Idle) => {
                target.monitor = None;
                target.force_nv12 = false;
                failing = None;
                notify(Event::Game(None));
            }
            Ok(End::Restart(m)) => {
                if target.monitor != Some(m) {
                    target.force_nv12 = false;
                }
                target.monitor = Some(m);
            }
            Ok(End::RestartNv12(m)) => {
                target.monitor = Some(m);
                target.force_nv12 = true;
            }
            Ok(End::Lost { on, back }) => {
                target.lost_on.push(on);
                target.monitor = Some(back);
                target.force_nv12 = false;
            }
            // Quick Sync acepta el tamaño al configurarse y falla con el primer cuadro si no está alineado: Intel pide
            // ancho múltiplo de 16 y algunos drivers de 2022 (HD 620) ancho y alto múltiplos de 4. 1366x768 no cumple
            // ninguno de los dos: se reintenta al toque, alineado a 16 (con el mismo monitor).
            Err(e) if !e.is::<DeviceLost>() && untested.is_some_and(|s| align16(s) != s) => {
                let (w, h) = untested.unwrap();
                let (aw, ah) = align16((w, h));
                log(&format!("el encoder no acepta {w}x{h} ({e:?}): se graba a {aw}x{ah}"));
                align = true;
            }
            Err(e) => {
                target.monitor = None;
                let msg = e.to_string();
                // Si se perdió la placa ya se anotó por qué: se vuelve a grabar con otro dispositivo sin avisar (si no
                // arranca, eso sí se avisa).
                if !e.is::<DeviceLost>() && failing.as_ref() != Some(&msg) {
                    log(&format!("error de captura: {e:?} (se reintenta cada {} s)", RETRY.as_secs()));
                    notify(Event::Error(msg.clone()));
                    failing = Some(msg);
                }
                match rx.recv_timeout(RETRY) {
                    Ok(Cmd::Stop) | Err(RecvTimeoutError::Disconnected) => break,
                    Ok(Cmd::Update(c)) => cfg = c,
                    Ok(Cmd::Save) => notify(Event::SaveFailed(tr!("Blippy no está grabando en este momento", "Blippy isn't recording right now", "O Blippy não está gravando agora").into())),
                    Err(RecvTimeoutError::Timeout) => {}
                }
            }
        }
    }
}

/// Lo que tarda el aviso de "clip guardado" en empezar a sonar y llegar a la captura (100 ns):
/// se silencia en el canal escritorio junto con el sonido.
const SOUND_LATENCY: i64 = 2_050_000;

/// Una fuente de audio que no se pudo abrir se reintenta cada 5 s.
const AUDIO_RETRY: i64 = 50_000_000;

/// Un canal de audio (juego, escritorio o micrófono) con su propio buffer.
#[derive(Default)]
struct Channel {
    audio: Option<Audio>,
    buf: AudioBuf,
    /// Fuentes que no se pudieron abrir y desde cuándo se pueden reintentar.
    failed: Vec<(Source, i64)>,
}

impl Channel {
    /// Deja abierta `want` o, si no se puede, `fallback`. La fuente nueva se abre antes de soltar
    /// la anterior: un reintento que falla no corta el audio que ya se estaba grabando.
    fn sync(&mut self, want: Option<Source>, fallback: Option<Source>, now: i64, name: &str) {
        let sources = [want, fallback];
        let sources = || sources.iter().flatten();
        if sources().next().is_none() {
            self.audio = None;
            self.buf.clear_and_release();
            return;
        }
        // Solo se recuerdan las fallas de lo que se pide ahora (no se acumulan juegos viejos).
        self.failed.retain(|(s, _)| sources().any(|w| w == s));
        for src in sources() {
            if self.audio.as_ref().is_some_and(|a| a.source == *src) {
                return;
            }
            if self.failed.iter().any(|(s, at)| s == src && now < *at) {
                continue;
            }
            match Audio::open(src.clone()) {
                Ok(a) => {
                    log(&format!("audio {name}: {src:?}"));
                    self.failed.retain(|(s, _)| s != src);
                    self.audio = Some(a);
                    return;
                }
                Err(e) => match self.failed.iter_mut().find(|(s, _)| s == src) {
                    Some(f) => f.1 = now + AUDIO_RETRY,
                    None => {
                        log(&format!("no se pudo abrir el audio {name} ({src:?}): {e}"));
                        self.failed.push((src.clone(), now + AUDIO_RETRY));
                    }
                },
            }
        }
        self.audio = None;
    }

    fn poll(&mut self, t0: i64) {
        if let Some(a) = self.audio.as_mut() {
            if let Err(e) = a.poll(&mut self.buf, t0) {
                log(&format!("audio: {e}"));
                self.audio = None;
            }
        }
    }
}

struct AudioState {
    game_ch: Channel,
    desktop: Channel,
    mic: Channel,
    game: game::Detector,
    next_check: i64,
    /// Ventanas (100 ns) donde sonó el aviso de "clip guardado": se silencian en el canal escritorio.
    masks: Vec<(i64, i64)>,
}

impl AudioState {
    fn sync(&mut self, cfg: &Config, now: i64) {
        if now >= self.next_check {
            self.next_check = now + 30_000_000;
            // Si cambió el dispositivo de salida por defecto, reabrir la captura del sistema.
            if let Some(a) = &self.desktop.audio {
                if a.source == Source::System && a.device_id != audio::current_default_id() {
                    self.desktop.audio = None;
                }
            }
        }
        let pid = self.game.pid();
        let game = pid.filter(|_| cfg.game_audio).map(Source::Only);
        self.game_ch.sync(game, None, now, "juego");
        self.mic.sync(cfg.mic_audio.then(|| Source::Mic(cfg.mic_device.clone())), None, now, "micrófono");
        // Escritorio = todo menos el juego; si no se puede excluir al juego, todo el sistema.
        let (desk, fallback) = match pid {
            Some(p) => (Source::AllBut(p), Some(Source::System)),
            None => (Source::System, None),
        };
        let on = cfg.desktop_audio;
        self.desktop.sync(on.then_some(desk), fallback.filter(|_| on), now, "escritorio");
    }
}

/// Cada cuánto se revisa qué monitor grabar (100 ns).
const AIM_EVERY: i64 = 2_500_000;

/// Cada cuánto se verifica el estado de fuentes de audio si no cambió juego ni config (300 ms).
const AU_SYNC_EVERY: i64 = 3_000_000;

/// Tamaño del bloque QOA en frames estéreo (51 * 20 = 1020 frames ≈ 21.25 ms a 48 kHz).
const LIVE_QOA_CHUNK: usize = qoa::QOA_CHUNK_FRAMES;

/// Cuánto después de empezar a convertir un monitor se controla la imagen para el log (100 ns).
const PROBE_AFTER: i64 = 20_000_000;

/// Mientras haya cuadros esperando al encoder, cada cuánto se le pregunta si quiere otro (100 ns).
const FEED_EVERY: i64 = 40_000;

/// Intervalo máximo entre cuadros codificados en escritorio quieto (1 s, en 100 ns).
const VFR_HEARTBEAT: i64 = 10_000_000;

/// Tiempo sin cambios antes de alargar el sueño en escritorio quieto sin juego (500 ms, en 100 ns).
const VFR_STATIC_AFTER: i64 = 5_000_000;

/// Sueño máximo en escritorio quieto sin juego (50 ms, en 100 ns).
const VFR_IDLE_SLEEP: i64 = 500_000;

fn should_encode_frame(changed: bool, since_last: i64, heartbeat: i64) -> bool {
    changed || since_last >= heartbeat
}

fn vfr_sleep_hns(left: i64, since_last: i64, waiting: bool, has_game: bool) -> i64 {
    if waiting {
        left.min(FEED_EVERY)
    } else if !has_game && since_last >= VFR_STATIC_AFTER {
        VFR_IDLE_SLEEP.min((VFR_HEARTBEAT - since_last).max(0)).max(left)
    } else {
        left
    }
}

/// El tamaño más grande que entra en `(w, h)` con los dos lados múltiplos de 16 (la imagen se encaja adentro).
fn align16((w, h): (u32, u32)) -> (u32, u32) {
    ((w & !15).max(16), (h & !15).max(16))
}

/// `failing`: el error que se avisó; se olvida al volver a grabar.
/// `align`: grabar a un tamaño múltiplo de 16. `untested`: el tamaño del video mientras el encoder todavía no
/// entregó ningún cuadro (None hasta que se configura y otra vez cuando codifica).
fn session(
    cfg: &mut Config,
    rx: &Receiver<Cmd>,
    notify: &Notify,
    target: &Target,
    failing: &mut Option<String>,
    align: bool,
    untested: &mut Option<(u32, u32)>,
) -> Result<End> {
    let mut game = game::Detector::default();
    game.poll(0);
    // Qué monitor grabar: el del juego; si no hay juego, el de la ventana activa; si no, el principal.
    let mut cap = Capture::new(target.monitor.or_else(|| game.monitor()).or_else(game::active_monitor), &target.lost_on)?;
    cap.set_cursor(cfg.cursor_on());
    let mut size = cfg.video_size((cap.width, cap.height));
    if align {
        size = align16(size);
    }
    // COM refs held for BGRA direct mode and Converter MUST outlive `enc` so `nvenc_destroy` unregisters them first.
    let mut direct_tex_keepalive: Vec<ID3D11Texture2D> = Vec::new();
    let mut direct_tex: Option<ID3D11Texture2D> = None;
    let mut direct_black: Option<ID3D11Texture2D> = None;
    let mut conv: Option<Converter> = None;
    let prefer_bgra = !target.force_nv12 && size == (cap.width, cap.height);
    // Si ni se pudo configurar (no hay encoder, otra placa), no es por el tamaño: se avisa como siempre.
    let mut enc = Encoder::new(&cap.device, cap.luid, size.0, size.1, cfg.fps.max(1), cfg.bitrate_mbps * 1_000_000, prefer_bgra)?;
    // Solo Media Foundation usa el dispositivo D3D11 desde hilos propios; NVENC directo es síncrono.
    cap.set_multithread(enc.uses_media_foundation());
    // El encoder por procesador puede pedir menos que lo elegido.
    let (w, h, fps) = (enc.width, enc.height, enc.fps);
    let frame_dur = 10_000_000i64 / fps as i64;
    *untested = Some((w, h));
    // Prueba (CLIPPY_TEST_ALIGN16): un encoder que, como Quick Sync, falla en el primer cuadro si el tamaño no
    // es múltiplo de 16.
    #[cfg(feature = "devtools")]
    let reject = std::env::var_os("CLIPPY_TEST_ALIGN16").is_some() && align16((w, h)) != (w, h);
    log(&format!(
        "grabando {} a {w}x{h} @ {fps} fps, H.264 {} Mbps, buffer {} s (máximo en esta PC: {} s), encoder: {}",
        cap.describe(),
        cfg.bitrate_mbps,
        cfg.seconds,
        cfg.max_seconds(),
        enc.name
    ));
    *failing = None;
    notify(Event::Started(enc.device()));

    let timer = Timer::new();
    let t0 = now_100ns();
    let mut au = AudioState {
        game_ch: Channel::default(),
        desktop: Channel::default(),
        mic: Channel::default(),
        game,
        next_check: 0,
        masks: Vec::new(),
    };
    notify(Event::Game(au.game.name()));
    let mut game_monitor = target.monitor;
    let mut next_aim = 0i64;
    let mut next_au_sync = 0i64;
    // Cuándo controlar la imagen del monitor actual (una vez por cada `Converter`).
    let mut probe_at: Option<i64> = None;
    au.sync(cfg, 0);
    let mut live_qoa: Option<QoaRing> = cfg.audio_on().then(QoaRing::new);
    let mut live_pcm = [0i16; LIVE_QOA_CHUNK * 2];
    let mut live_f32 = [0f32; LIVE_QOA_CHUNK * 2];
    let mut next_frame = 0i64;
    let mut last_encoded_pts = -VFR_HEARTBEAT;
    let mut prev_visible: Option<bool> = None;
    let mut ring = VideoRing::new(0);
    let mut prev_keep_secs = cfg.seconds;
    // Cuándo empezó a sobrar >50% de capacidad en VideoRing (histéresis de 15 s para liberar picos).
    let mut bloated_since: Option<i64> = None;
    // Desde cuándo el juego está adelante en el monitor que se graba, y si ya se avisó que ahí no llegan imágenes.
    let mut front_since: Option<i64> = None;
    let mut stall_told = false;
    // "Solo juegos": desde cuándo el juego se ve en el monitor que se graba.
    let mut seen_since: Option<i64> = None;
    // "Solo juegos": desde cuándo no hay juego detectado (para entrar en espera tras IDLE_GRACE).
    let mut no_game_since: Option<i64> = None;

    loop {
        let mut need_au_sync = false;
        loop {
            match rx.try_recv() {
                Ok(Cmd::Stop) | Err(TryRecvError::Disconnected) => return Ok(End::Stop),
                Ok(Cmd::Save) => {
                    let now = now_100ns() - t0;
                    if save_clip(cfg, &ring, &enc, &au, live_qoa.as_ref(), now, frame_dur, notify) {
                        if cfg.sound_on_save {
                            sound::play_saved();
                            au.masks.push((now, now + sound::SAVED_LEN + SOUND_LATENCY));
                        }
                        cap.trim_gpu();
                    }
                }
                Ok(Cmd::Update(c)) => {
                    let audio_was_on = cfg.audio_on();
                    *cfg = c;
                    cap.set_cursor(cfg.cursor_on());
                    need_au_sync = true;
                    if !cfg.audio_on() {
                        if let Some(q) = live_qoa.as_mut() {
                            q.clear_and_release();
                        }
                        live_qoa = None;
                    } else if !audio_was_on && live_qoa.is_none() {
                        let mut q = QoaRing::new();
                        q.reset_cursor(frames_at(now_100ns() - t0));
                        live_qoa = Some(q);
                    }
                }
                Err(TryRecvError::Empty) => break,
            }
        }
        let keep = cfg.seconds as i64 * 10_000_000;
        let shrunk_keep = cfg.seconds < prev_keep_secs;
        prev_keep_secs = cfg.seconds;

        let now = now_100ns() - t0;
        if au.game.poll(now) {
            let name = au.game.name();
            log(&format!("juego detectado: {}", name.as_deref().unwrap_or("ninguno")));
            notify(Event::Game(name));
            need_au_sync = true;
        }
        let has_game = au.game.pid().is_some();
        if cfg.capture_mode == CaptureMode::GamesOnly && !has_game {
            let since = *no_game_since.get_or_insert(now);
            if should_idle(cfg.capture_mode, has_game, now - since, IDLE_GRACE) {
                ring.clear_and_release();
                if let Some(q) = live_qoa.as_mut() {
                    q.clear_and_release();
                }
                au.game_ch.buf.clear_and_release();
                au.desktop.buf.clear_and_release();
                au.mic.buf.clear_and_release();
                cap.trim_gpu();
                mem::reclaim_all();
                return Ok(End::Idle);
            }
        } else {
            no_game_since = None;
        }
        if now >= next_aim {
            next_aim = now + AIM_EVERY;
            // Cuando el juego aparece o se muda de monitor, el video toma la resolución de ese monitor.
            let gm = au.game.monitor();
            let native = gm.is_some() && gm != game_monitor;
            game_monitor = gm;
            if let Some(m) = gm.or_else(game::active_monitor) {
                match cap.aim(m, native) {
                    Aim::Restart => return Ok(End::Restart(m)),
                    Aim::Lost(back) => return Ok(End::Lost { on: m, back }),
                    Aim::Same | Aim::Switched => {}
                }
            }
            // Un juego adelante manda imágenes todo el tiempo. Si no llega ninguna, la captura quedó trabada (puede
            // pasar al volver de un Alt+Tab con resolución estirada): reabrirla con el mismo dispositivo no alcanza y
            // el video repetiría la última imagen para siempre. Se empieza de nuevo, como al cambiar un ajuste de video.
            if au.game.in_front() && gm == Some(cap.monitor()) {
                let since = *front_since.get_or_insert(now);
                if let Some(lost) = cap.stalled(now, since) {
                    if cap.worked() {
                        log(&format!(
                            "el juego está adelante y no llegan imágenes nuevas de {} (se perdió {lost} veces): se reinicia la captura",
                            cap.describe()
                        ));
                        return Ok(End::Restart(cap.monitor()));
                    }
                    // Nunca llegó a capturar: reiniciar una y otra vez no lo arreglaría. Queda en el log.
                    if !std::mem::replace(&mut stall_told, true) {
                        log(&format!("el juego está adelante y no llegan imágenes nuevas de {} (se perdió {lost} veces)", cap.describe()));
                    }
                }
            } else {
                front_since = None;
            }
        }
        cap.poll(now)?;
        if let Some(f) = &cap.latest {
            if enc.accepts_bgra() {
                if !direct_ok(f, w, h) {
                    log(&format!(
                        "NVENC directo (BGRA) no compatible con {w}x{h} (rot={}, forma={}x{}): se cambia a NV12",
                        f.rotation.0, f.shape.0, f.shape.1
                    ));
                    return Ok(End::RestartNv12(cap.monitor()));
                }
                if direct_tex.as_ref().is_some_and(|t| t.as_raw() != f.tex.as_raw()) {
                    if !direct_tex_keepalive.iter().any(|t| t.as_raw() == f.tex.as_raw()) {
                        if direct_tex_keepalive.len() >= 4 {
                            log("cambió la textura de captura en NVENC directo (BGRA): se reinicia la sesión");
                            return Ok(End::Restart(cap.monitor()));
                        }
                        direct_tex_keepalive.push(f.tex.clone());
                    }
                    direct_tex = Some(f.tex.clone());
                } else if direct_tex.is_none() {
                    direct_tex_keepalive.push(f.tex.clone());
                    direct_tex = Some(f.tex.clone());
                }
            } else if !conv.as_ref().is_some_and(|c| c.is_for(f)) {
                conv = Some(cap.check(Converter::new(&cap.device, &cap.context, f, w, h, fps))?);
                probe_at = Some(now + PROBE_AFTER);
            }
        }
        if need_au_sync || now >= next_au_sync {
            au.sync(cfg, now);
            next_au_sync = now + AU_SYNC_EVERY;
        }
        au.game_ch.poll(t0);
        au.desktop.poll(t0);
        au.mic.poll(t0);
        if let Some(qoa_ring) = live_qoa.as_mut() {
            pump_live_qoa(cfg, &mut au, qoa_ring, now, &mut live_f32, &mut live_pcm);
        }

        cap.check(enc.poll_into(&mut ring))?;
        if !ring.is_empty() {
            *untested = None;
        }

        if now >= next_frame {
            let pts = (now / frame_dur) * frame_dur;
            // "Solo juegos" graba la imagen solo si llegó después de que el juego quedó a la vista en el monitor que se
            // graba; mientras tanto, negro. La de antes puede ser otra ventana (la que estaba adelante antes de volver al
            // juego) u otro monitor, y si la captura no manda una nueva (se trabó) quedaría en el clip en vez del juego.
            let games_only = cfg.capture_mode == CaptureMode::GamesOnly;
            seen_since = (games_only && au.game.visible_on(cap.monitor())).then(|| seen_since.unwrap_or(now));
            let visible = !games_only || seen_since.is_some_and(|t| cap.got_frame_after(t));
            let vis_changed = prev_visible != Some(visible);
            prev_visible = Some(visible);
            let changed = cap.take_dirty() || vis_changed;
            if enc.accepts_bgra() {
                if should_encode_frame(changed, pts - last_encoded_pts, VFR_HEARTBEAT) {
                    let tex = if visible {
                        if let Some(t) = direct_tex.as_ref() {
                            cap.draw_cursor(au.game.pid().is_none());
                            Some(t)
                        } else {
                            None
                        }
                    } else {
                        if direct_black.is_none() {
                            direct_black = create_black_bgra(&cap.device, &cap.context, w, h).ok();
                        }
                        direct_black.as_ref()
                    };
                    if let Some(tex) = tex {
                        #[cfg(feature = "devtools")]
                        if reject {
                            anyhow::bail!("encoder de prueba: {w}x{h} no es múltiplo de 16 (0x80004005)");
                        }
                        cap.check(enc.feed_into(tex, pts, frame_dur, &mut ring))?;
                        if !ring.is_empty() {
                            *untested = None;
                        }
                        last_encoded_pts = pts;
                    }
                }
            } else if let Some(c) = conv.as_mut() {
                #[cfg(feature = "devtools")]
                if reject {
                    anyhow::bail!("encoder de prueba: {w}x{h} no es múltiplo de 16 (0x80004005)");
                }
                if should_encode_frame(changed, pts - last_encoded_pts, VFR_HEARTBEAT) {
                    if visible {
                        // Con un juego, nunca: muchos dibujan su propio cursor y el de Windows queda quieto en el medio.
                        cap.draw_cursor(au.game.pid().is_none());
                        let tex = cap.check(c.convert(pts))?;
                        if let Some(tex) = tex.filter(|_| probe_at.is_some_and(|t| now >= t)) {
                            probe_at = None;
                            log(&c.probe(&tex));
                        }
                    } else {
                        c.black(pts);
                    }
                    last_encoded_pts = pts;
                }
            }
            next_frame = (now / frame_dur + 1) * frame_dur;
        }
        if let Some(c) = conv.as_mut() {
            feed(&mut enc, c, &cap, frame_dur, &mut ring)?;
        }

        ring.trim_before(now - keep);
        let a_min_pts = now - keep - 20_000_000;
        let a_min = frames_at(a_min_pts);
        if let Some(qoa_ring) = live_qoa.as_mut() {
            qoa_ring.trim_before(a_min_pts);
            let max_pcm_frames = (frames_at(now) - qoa_ring.next_frame()).max(LIVE_QOA_CHUNK as i64 * 4) as usize;
            au.game_ch.buf.shrink_excess(max_pcm_frames);
            au.desktop.buf.shrink_excess(max_pcm_frames);
            au.mic.buf.shrink_excess(max_pcm_frames);
        } else {
            au.game_ch.buf.trim_before(a_min);
            au.desktop.buf.trim_before(a_min);
            au.mic.buf.trim_before(a_min);
            if shrunk_keep {
                let max_frames = frames_at(keep + 20_000_000).max(1) as usize;
                au.game_ch.buf.shrink_excess(max_frames);
                au.desktop.buf.shrink_excess(max_frames);
                au.mic.buf.shrink_excess(max_frames);
            }
        }
        if shrunk_keep {
            ring.shrink_to_fit();
            mem::reclaim_all();
            bloated_since = None;
        } else {
            const MIN_AUTO_SHRINK_CAP: usize = 32 * 1024 * 1024;
            const AUTO_SHRINK_WAIT: i64 = 15 * 10_000_000;
            let cap = ring.capacity();
            let live = ring.byte_len();
            if cap > MIN_AUTO_SHRINK_CAP && cap > live.saturating_mul(3) / 2 {
                let since = *bloated_since.get_or_insert(now);
                if now - since >= AUTO_SHRINK_WAIT {
                    if ring.shrink_with_headroom(15, 16 * 1024 * 1024) {
                        mem::reclaim_all();
                    }
                    bloated_since = None;
                }
            } else {
                bloated_since = None;
            }
        }
        au.masks.retain(|m| m.1 > a_min_pts);

        // Mientras haya cuadros esperando, se le vuelve a preguntar al encoder cada `FEED_EVERY` en vez de esperar al
        // cuadro siguiente: el de NVIDIA pide las imágenes de a una, un rato después de recibir la anterior (con la placa
        // llena, a veces más de un cuadro), y las conversiones terminan en cualquier momento.
        loop {
            let cur = now_100ns() - t0;
            let left = next_frame - cur;
            let waiting = conv.as_ref().is_some_and(|c| c.waiting());
            let sleep = vfr_sleep_hns(left, cur - last_encoded_pts, waiting, au.game.pid().is_some());
            timer.sleep(sleep);
            if !waiting || left <= FEED_EVERY {
                break;
            }
            cap.check(enc.poll_into(&mut ring))?;
            if let Some(c) = conv.as_mut() {
                feed(&mut enc, c, &cap, frame_dur, &mut ring)?;
            }
        }
    }
}

fn direct_ok(frame: &Frame, w: u32, h: u32) -> bool {
    let rot_ok = frame.rotation == DXGI_MODE_ROTATION_IDENTITY
        || frame.rotation == DXGI_MODE_ROTATION_UNSPECIFIED;
    if !rot_ok || frame.shape != (w, h) {
        return false;
    }
    let mut d = D3D11_TEXTURE2D_DESC::default();
    unsafe { frame.tex.GetDesc(&mut d) };
    d.Width == w && d.Height == h && d.Format == DXGI_FORMAT_B8G8R8A8_UNORM
}

fn create_black_bgra(device: &ID3D11Device, context: &ID3D11DeviceContext, w: u32, h: u32) -> Result<ID3D11Texture2D> {
    let td = D3D11_TEXTURE2D_DESC {
        Width: w,
        Height: h,
        MipLevels: 1,
        ArraySize: 1,
        Format: DXGI_FORMAT_B8G8R8A8_UNORM,
        SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
        Usage: D3D11_USAGE_DEFAULT,
        BindFlags: D3D11_BIND_RENDER_TARGET.0 as u32,
        CPUAccessFlags: 0,
        MiscFlags: 0,
    };
    unsafe {
        let mut tex = None;
        device.CreateTexture2D(&td, None, Some(&mut tex))?;
        let tex = tex.unwrap();
        let mut rtv = None;
        device.CreateRenderTargetView(&tex, None, Some(&mut rtv))?;
        context.ClearRenderTargetView(&rtv.unwrap(), &[0.0, 0.0, 0.0, 1.0]);
        Ok(tex)
    }
}

/// Le pasa al encoder, en orden, los cuadros que ya terminaron de convertirse, mientras pida más.
fn feed(enc: &mut Encoder, conv: &mut Converter, cap: &Capture, frame_dur: i64, ring: &mut VideoRing) -> Result<()> {
    while enc.pending_input > 0 {
        let Some((tex, pts)) = cap.check(conv.take())? else { break };
        cap.check(enc.feed_into(&tex, pts, frame_dur, ring))?;
    }
    Ok(())
}

/// Drena bloques alineados de 1020 frames (~21.25 ms) desde los buffers PCM hacia QOA en Rust puro
/// (0 COM / 0 DLLs / ~2.39 MB por 60 s) y recorta de inmediato el PCM crudo.
fn pump_live_qoa(
    cfg: &Config,
    au: &mut AudioState,
    qoa_ring: &mut QoaRing,
    now_hns: i64,
    mix_f32: &mut [f32; LIVE_QOA_CHUNK * 2],
    mix_pcm: &mut [i16; LIVE_QOA_CHUNK * 2],
) {
    let chunk = LIVE_QOA_CHUNK as i64;
    // Dejar un pequeño margen (40 ms) para permitir que los 3 canales WASAPI entreguen su paquete.
    let safe_end = frames_at((now_hns - 400_000).max(0));
    // Batch 4 chunks (~85 ms) per pass (< 32 KB PCM).
    if safe_end - qoa_ring.next_frame() < chunk * 4 {
        return;
    }
    while qoa_ring.next_frame() + chunk <= safe_end {
        let start = qoa_ring.next_frame();
        let has_game = cfg.game_audio && au.game_ch.buf.has_audio_in(start, LIVE_QOA_CHUNK);
        let has_mic = cfg.mic_audio && au.mic.buf.has_audio_in(start, LIVE_QOA_CHUNK);
        let desktop_masked = cfg.desktop_audio
            && au.masks.iter().any(|&(a, b)| frames_at(b) > start && frames_at(a) < start + chunk);
        let has_desktop = cfg.desktop_audio && !desktop_masked && au.desktop.buf.has_audio_in(start, LIVE_QOA_CHUNK);
        if !has_game && !has_mic && !has_desktop {
            qoa_ring.push_silence(start);
        } else {
            mix_f32.fill(0.0);
            if has_game {
                au.game_ch.buf.mix_into(mix_f32, start, cfg.game_volume as f32 / 100.0);
            }
            if has_mic {
                au.mic.buf.mix_into(mix_f32, start, cfg.mic_volume as f32 / 100.0);
            }
            if has_desktop {
                au.desktop.buf.mix_into(mix_f32, start, cfg.desktop_volume as f32 / 100.0);
            }
            for (o, &x) in mix_pcm.iter_mut().zip(mix_f32.iter()) {
                *o = x.clamp(i16::MIN as f32, i16::MAX as f32) as i16;
            }
            qoa_ring.push_chunk(start, mix_pcm);
        }
        let trim_to = qoa_ring.next_frame();
        au.game_ch.buf.trim_before(trim_to);
        au.desktop.buf.trim_before(trim_to);
        au.mic.buf.trim_before(trim_to);
    }
}

/// Arma el trabajo de guardado y lo lanza en otro hilo. Devuelve false si no había nada que guardar.
#[allow(clippy::too_many_arguments)]
fn save_clip(
    cfg: &Config,
    ring: &VideoRing,
    enc: &Encoder,
    au: &AudioState,
    live_qoa: Option<&QoaRing>,
    now: i64,
    frame_dur: i64,
    notify: &Notify,
) -> bool {
    let keep = cfg.seconds as i64 * 10_000_000;
    let no_video = || tr!("todavía no hay video en el buffer", "there's no video in the buffer yet", "ainda não há vídeo no buffer");
    let fail = |m: &str| {
        notify(Event::SaveFailed(m.into()));
        false
    };
    let Some(video_type) = enc.type_blob() else { return fail(no_video()) };
    let (video_data, video_meta) = ring.snapshot_from(now - keep);
    if video_meta.is_empty() {
        return fail(no_video());
    }
    let base = video_meta[0].pts;
    let end = video_meta.last().map_or(base, |p| p.pts) + frame_dur;
    let secs = (end - base) as f64 / 10_000_000.0;
    log(&format!(
        "clip: {} cuadros en {secs:.1} s ({:.1} por segundo), {} fotogramas clave",
        video_meta.len(),
        video_meta.len() as f64 / secs,
        video_meta.iter().filter(|p| p.key).count()
    ));
    let (qoa_audio, audio) = if !cfg.audio_on() {
        (None, None)
    } else if let Some(qoa_ring) = live_qoa {
        let snap = qoa_ring.snapshot_from(base);
        if !snap.meta.is_empty() {
            (Some(snap), None)
        } else {
            (None, None)
        }
    } else {
        let from = frames_at(base);
        let to = frames_at(end);
        let game = cfg.game_audio.then(|| (au.game_ch.buf.snapshot(from, to), cfg.game_volume as f32 / 100.0));
        let mic = cfg.mic_audio.then(|| (au.mic.buf.snapshot(from, to), cfg.mic_volume as f32 / 100.0));
        let desktop = cfg.desktop_audio.then(|| (au.desktop.buf.snapshot(from, to), cfg.desktop_volume as f32 / 100.0));
        let masks = if desktop.is_some() {
            au.masks.iter().copied().filter(|&(a, b)| frames_at(b) > from && frames_at(a) < to).collect()
        } else {
            Vec::new()
        };
        (None, Some(mux::AudioMix { game, mic, desktop, from, to, masks }))
    };
    if au.game.pid().is_none() {
        if cfg.game_audio {
            log("clip sin canal de juego: no se detectó ningún juego");
        }
        if cfg.capture_mode == CaptureMode::GamesOnly {
            log("clip en negro: el modo \"Solo juegos\" no detectó ningún juego en pantalla completa");
        }
    }

    // En "Solo juegos" el clip es del juego: va a una carpeta con su nombre. Lo demás, a la de los clips.
    let game_dir = au.game.name().map(|g| clean_name(&g)).filter(|g| !g.is_empty());
    let dir = match game_dir {
        Some(g) if cfg.capture_mode == CaptureMode::GamesOnly => cfg.output_dir.join(g),
        _ => cfg.output_dir.clone(),
    };
    let stamp = file_stamp();
    let mut path = dir.join(format!("Blippy_{stamp}.mp4"));
    let mut i = 2;
    while path.exists() {
        path = dir.join(format!("Blippy_{stamp}_{i}.mp4"));
        i += 1;
    }
    let job = mux::Job { path, video_type, video_data, video_meta, base, frame_dur, qoa_audio, audio };
    let notify = notify.clone();
    std::thread::spawn(move || {
        match mux::write(job) {
            Ok(p) => {
                log(&format!("clip guardado: {}", p.display()));
                notify(Event::Saved(p));
            }
            Err(e) => {
                log(&format!("no se pudo guardar el clip: {e:?}"));
                notify(Event::SaveFailed(e.to_string()));
            }
        }
        mem::reclaim_all();
    });
    true
}

#[cfg(test)]
mod tests {
    use super::{should_encode_frame, should_idle, vfr_sleep_hns, FEED_EVERY, IDLE_GRACE, VFR_HEARTBEAT, VFR_IDLE_SLEEP, VFR_STATIC_AFTER};
    use crate::config::CaptureMode;

    #[test]
    fn should_idle_only_in_games_only_after_grace() {
        assert!(!should_idle(CaptureMode::GamesOnly, false, 0, IDLE_GRACE));
        assert!(!should_idle(CaptureMode::GamesOnly, false, IDLE_GRACE - 1, IDLE_GRACE));
        assert!(should_idle(CaptureMode::GamesOnly, false, IDLE_GRACE, IDLE_GRACE));
        assert!(should_idle(CaptureMode::GamesOnly, false, IDLE_GRACE + 10, IDLE_GRACE));
        assert!(!should_idle(CaptureMode::GamesOnly, true, IDLE_GRACE + 10, IDLE_GRACE));
        assert!(!should_idle(CaptureMode::Screen, false, IDLE_GRACE + 10, IDLE_GRACE));
        assert!(!should_idle(CaptureMode::Screen, true, IDLE_GRACE + 10, IDLE_GRACE));
    }

    #[test]
    fn should_encode_frame_triggers_on_change_or_heartbeat() {
        assert!(should_encode_frame(true, 0, VFR_HEARTBEAT));
        assert!(!should_encode_frame(false, 0, VFR_HEARTBEAT));
        assert!(!should_encode_frame(false, VFR_HEARTBEAT - 1, VFR_HEARTBEAT));
        assert!(should_encode_frame(false, VFR_HEARTBEAT, VFR_HEARTBEAT));
        assert!(should_encode_frame(false, VFR_HEARTBEAT + 1, VFR_HEARTBEAT));
    }

    #[test]
    fn vfr_sleep_hns_adapts_for_waiting_game_and_static_desktop() {
        let frame_left = 166_666;
        // Waiting on encoder caps sleep at FEED_EVERY.
        assert_eq!(vfr_sleep_hns(frame_left, 0, true, false), FEED_EVERY);
        assert_eq!(vfr_sleep_hns(10_000, 0, true, true), 10_000);
        // Active game or recently changed desktop keeps frame cadence.
        assert_eq!(vfr_sleep_hns(frame_left, VFR_STATIC_AFTER - 1, false, false), frame_left);
        assert_eq!(vfr_sleep_hns(frame_left, VFR_HEARTBEAT, false, true), frame_left);
        // Static desktop without game extends sleep up to VFR_IDLE_SLEEP, clamped to remaining heartbeat and >= left.
        assert_eq!(vfr_sleep_hns(frame_left, VFR_STATIC_AFTER, false, false), VFR_IDLE_SLEEP);
        assert_eq!(vfr_sleep_hns(frame_left, VFR_HEARTBEAT - 250_000, false, false), 250_000);
        assert_eq!(vfr_sleep_hns(frame_left, VFR_HEARTBEAT - 10_000, false, false), frame_left);
        assert_eq!(vfr_sleep_hns(frame_left, VFR_HEARTBEAT + 100_000, false, false), frame_left);
    }
}
