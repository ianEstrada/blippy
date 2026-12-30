//! Captura de audio con WASAPI:
//! - "Juego": solo el proceso del juego (process loopback, incluye su árbol de procesos).
//! - "Escritorio": todo lo demás (process loopback excluyendo el juego), o todo el sistema si no hay juego detectado.
//! - "Micrófono": el dispositivo elegido o el predeterminado de Windows.
//!
//! Se captura en el formato del dispositivo (float, con sus canales) y Blippy lo baja a estéreo:
//! la conversión de Windows de 5.1/7.1 a estéreo atenúa el sonido 10 dB o más.
//! Se guarda en RAM como PCM 48 kHz estéreo y se mezcla/comprime a AAC recién al guardar.
//!
//! Todos los canales activos comparten un único hilo multiplexado (`blippy-audio`) con
//! `WaitForMultipleObjects` que lee los paquetes apenas llegan (cada 10 ms). La captura por proceso guarda
//! muy poco audio: leída desde el hilo de video, a 30 fps (cada 33 ms) Windows tiraba paquetes sin avisar y
//! el clip salía entrecortado.

use std::collections::VecDeque;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{mpsc, Arc, Mutex};
use std::time::Duration;

use anyhow::{anyhow, Result};
use windows::core::{implement, Interface, GUID, PCWSTR};
use windows::Win32::Foundation::{CloseHandle, HANDLE};
use windows::Win32::Media::Audio::*;
use windows::Win32::System::Com::{CoCreateInstance, CoInitializeEx, CoTaskMemFree, CoUninitialize, CLSCTX_ALL, COINIT_MULTITHREADED};
use windows::Win32::System::Threading::{
    CreateEventW, GetCurrentThread, SetEvent, SetThreadPriority, WaitForMultipleObjects, THREAD_PRIORITY_TIME_CRITICAL,
};

use crate::i18n::tr;
use crate::mf::{frames_at, RATE};

#[derive(Clone, PartialEq, Eq, Debug)]
pub enum Source {
    /// Todo lo que suena en el dispositivo de salida por defecto.
    System,
    /// Solo este proceso (y sus hijos).
    Only(u32),
    /// Todo menos este proceso (y sus hijos).
    AllBut(u32),
    /// Micrófono (id del dispositivo; vacío = el predeterminado de Windows).
    Mic(String),
}

/// Una captura abierta. El hilo compartido `blippy-audio` lee los paquetes y `poll` los pasa al buffer desde el hilo de grabación.
pub struct Audio {
    id: u64,
    pub source: Source,
    pub device_id: String,
    shared: Arc<Shared>,
    /// Buffers reusados entre `poll` y el hilo de captura para evitar asignaciones por paquete.
    scratch: Vec<Packet>,
    free: Vec<Vec<i16>>,
}

/// Tope de buffers PCM estéreo reciclados por canal (acota la memoria si `poll` se atrasa).
const MAX_POOL: usize = 16;

/// Límite de Win32 para `WaitForMultipleObjects` (`MAXIMUM_WAIT_OBJECTS` = 64).
const MAX_WAIT_OBJECTS: usize = 64;

static NEXT_CHANNEL_ID: AtomicU64 = AtomicU64::new(1);
static HUB: Mutex<Option<HubSender>> = Mutex::new(None);

struct HubSender {
    tx: mpsc::Sender<HubCmd>,
    /// `HANDLE` como `isize` para poder enviarlo entre hilos; solo lo cierra el hilo `blippy-audio` al salir.
    wake: isize,
}

enum HubCmd {
    Open { id: u64, source: Source, shared: Arc<Shared>, reply: mpsc::SyncSender<Result<String>> },
    Remove { id: u64 },
}

struct ActiveChannel {
    id: u64,
    client: Client,
    shared: Arc<Shared>,
    pool: Vec<Vec<i16>>,
}

struct AudioHub;

impl AudioHub {
    fn open(id: u64, source: Source, shared: Arc<Shared>) -> Result<String> {
        let (reply_tx, reply_rx) = mpsc::sync_channel(1);
        let cmd = HubCmd::Open { id, source, shared: shared.clone(), reply: reply_tx };
        Self::send_or_spawn(cmd)?;
        match reply_rx.recv_timeout(Duration::from_secs(2)) {
            Ok(res) => res,
            Err(mpsc::RecvTimeoutError::Timeout) => {
                shared.stop.store(true, Ordering::Relaxed);
                Self::remove(id);
                Err(anyhow!("la apertura de audio no respondió"))
            }
            Err(mpsc::RecvTimeoutError::Disconnected) => Err(anyhow!("el hilo de audio se detuvo")),
        }
    }

    fn send_or_spawn(cmd: HubCmd) -> Result<()> {
        let mut hub = HUB.lock().unwrap();
        let cmd = match hub.as_ref() {
            Some(sender) => match sender.tx.send(cmd) {
                Ok(()) => {
                    // Mantener `HUB` tomado durante `SetEvent` garantiza que `wake` siga abierto.
                    unsafe {
                        let _ = SetEvent(HANDLE(sender.wake as *mut core::ffi::c_void));
                    }
                    return Ok(());
                }
                Err(mpsc::SendError(returned)) => {
                    *hub = None;
                    returned
                }
            },
            None => cmd,
        };
        let wake_event = unsafe { CreateEventW(None, false, false, PCWSTR::null())? };
        let wake = wake_event.0 as isize;
        let (tx, rx) = mpsc::channel();
        if let Err(e) = std::thread::Builder::new().name("blippy-audio".into()).spawn(move || unsafe {
            hub_thread(rx, HANDLE(wake as *mut core::ffi::c_void));
        }) {
            unsafe {
                let _ = CloseHandle(wake_event);
            }
            return Err(e.into());
        }
        tx.send(cmd).map_err(|_| anyhow!("el hilo de audio se detuvo al iniciar"))?;
        unsafe {
            let _ = SetEvent(wake_event);
        }
        *hub = Some(HubSender { tx, wake });
        Ok(())
    }

    fn remove(id: u64) {
        let mut hub = HUB.lock().unwrap();
        if let Some(sender) = hub.as_ref() {
            if sender.tx.send(HubCmd::Remove { id }).is_ok() {
                unsafe {
                    let _ = SetEvent(HANDLE(sender.wake as *mut core::ffi::c_void));
                }
            } else {
                *hub = None;
            }
        }
    }
}

fn handle_cmd(cmd: HubCmd, channels: &mut Vec<ActiveChannel>) {
    match cmd {
        HubCmd::Open { id, source, shared, reply } => {
            if shared.stop.load(Ordering::Relaxed) {
                return;
            }
            channels.retain(|c| !c.shared.stop.load(Ordering::Relaxed));
            if channels.len() + 1 >= MAX_WAIT_OBJECTS {
                let _ = reply.send(Err(anyhow!("límite de canales de audio alcanzado")));
                return;
            }
            match unsafe { Client::open(&source) } {
                Ok(client) => {
                    if shared.stop.load(Ordering::Relaxed) {
                        drop(client);
                        return;
                    }
                    let device_id = client.device_id.clone();
                    if reply.send(Ok(device_id)).is_ok() {
                        channels.push(ActiveChannel { id, client, shared, pool: Vec::new() });
                    }
                }
                Err(e) => {
                    let _ = reply.send(Err(e));
                }
            }
        }
        HubCmd::Remove { id } => {
            channels.retain(|c| c.id != id);
        }
    }
}

unsafe fn hub_thread(rx: mpsc::Receiver<HubCmd>, wake_event: HANDLE) {
    let com = CoInitializeEx(None, COINIT_MULTITHREADED).is_ok();
    // Solo espera eventos y baja cada paquete a estéreo: la prioridad no le suma CPU, solo
    // hace que llegue a tiempo aunque el juego ocupe el procesador.
    let _ = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    #[cfg(feature = "devtools")]
    crate::devtools::crash_at("audio");

    let mut channels: Vec<ActiveChannel> = Vec::new();
    let mut handles: Vec<HANDLE> = Vec::with_capacity(MAX_WAIT_OBJECTS);
    let mut got: Vec<Packet> = Vec::new();

    loop {
        while let Ok(cmd) = rx.try_recv() {
            handle_cmd(cmd, &mut channels);
        }
        channels.retain(|c| !c.shared.stop.load(Ordering::Relaxed));

        if channels.is_empty() {
            // Re-verificar la cola con `HUB` tomado para no perder un `Open` concurrente
            // ni cerrar `wake_event` mientras otro hilo llama a `SetEvent`.
            let mut hub = HUB.lock().unwrap();
            match rx.try_recv() {
                Ok(cmd) => {
                    drop(hub);
                    handle_cmd(cmd, &mut channels);
                    continue;
                }
                Err(mpsc::TryRecvError::Empty) | Err(mpsc::TryRecvError::Disconnected) => {
                    *hub = None;
                    drop(hub);
                    break;
                }
            }
        }

        handles.clear();
        handles.push(wake_event);
        for ch in &channels {
            handles.push(ch.client.event);
        }
        debug_assert!(handles.len() <= MAX_WAIT_OBJECTS);

        // Con tope: la captura por proceso no avisa nada mientras el juego está callado.
        WaitForMultipleObjects(&handles, false, 100);

        while let Ok(cmd) = rx.try_recv() {
            handle_cmd(cmd, &mut channels);
        }
        channels.retain(|c| !c.shared.stop.load(Ordering::Relaxed));

        let mut i = 0;
        while i < channels.len() {
            let ch = &mut channels[i];
            let r = ch.client.read(&mut got, &mut ch.pool);
            let failed = {
                let mut read = ch.shared.read.lock().unwrap();
                for buf in read.free.drain(..) {
                    if ch.pool.len() < MAX_POOL {
                        ch.pool.push(buf);
                    }
                }
                if read.packets.is_empty() {
                    std::mem::swap(&mut read.packets, &mut got);
                } else {
                    read.packets.append(&mut got);
                }
                if let Err(e) = r {
                    read.error = Some(e);
                    true
                } else {
                    false
                }
            };
            if failed {
                channels.swap_remove(i);
            } else {
                i += 1;
            }
        }
    }

    drop(channels);
    let _ = CloseHandle(wake_event);
    if com {
        CoUninitialize();
    }
}

#[derive(Default)]
struct ReadState {
    packets: Vec<Packet>,
    free: Vec<Vec<i16>>,
    error: Option<anyhow::Error>,
}

/// Lo que comparten la captura y su hilo.
#[derive(Default)]
struct Shared {
    /// Paquetes leídos que todavía no pasaron al buffer, buffers libres para reusar y el error si la lectura se cortó.
    read: Mutex<ReadState>,
    stop: AtomicBool,
}

/// Un paquete de WASAPI ya en estéreo (None = silencio), con su marca QPC (0 si no trae).
struct Packet {
    qpc: i64,
    frames: usize,
    stereo: Option<Vec<i16>>,
}

/// El cliente de WASAPI. Se abre, usa y cierra siempre en el hilo `blippy-audio` (afinidad COM de un solo hilo).
struct Client {
    client: IAudioClient,
    cap: IAudioCaptureClient,
    event: HANDLE,
    device_id: String,
    /// Cuánto de cada canal capturado va a la izquierda y a la derecha.
    downmix: Vec<(f32, f32)>,
}

const WAVE_FORMAT_EXTENSIBLE: u16 = 0xFFFE;
const SUBTYPE_IEEE_FLOAT: GUID = GUID::from_u128(0x00000003_0000_0010_8000_00aa00389b71);

/// Canales y máscara de altavoces del formato de mezcla de un cliente (estéreo si no se sabe).
unsafe fn mix_layout(client: &IAudioClient) -> (u16, u32) {
    let Ok(f) = client.GetMixFormat() else { return (2, 0x3) };
    let ch = (*f).nChannels.max(1);
    let mask = if (*f).wFormatTag == WAVE_FORMAT_EXTENSIBLE { (*(f as *const WAVEFORMATEXTENSIBLE)).dwChannelMask } else { 0 };
    CoTaskMemFree(Some(f as *const _));
    (ch, mask)
}

/// Cuánto de cada canal va a cada lado del estéreo. Adelante izquierda y derecha pasan enteros
/// (así un juego en estéreo se graba al mismo volumen que se escucha). Centro y envolventes suman
/// menos: muchas salidas 5.1/7.1 copian el estéreo a esos canales y sumarlos enteros lo subiría.
/// El subwoofer no se suma (solo repite graves).
fn downmix(channels: u16, mask: u32) -> Vec<(f32, f32)> {
    const H: f32 = 0.35;
    if channels == 1 {
        return vec![(1.0, 1.0)];
    }
    // Sin máscara: el orden estándar (adelante izq., der., centro, sub, atrás izq., der., ...).
    let mask = if mask == 0 { (1u32 << channels) - 1 } else { mask };
    (0..32)
        .filter(|b| mask & (1 << b) != 0)
        .take(channels as usize)
        .map(|b| match 1u32 << b {
            0x1 => (1.0, 0.0),
            0x2 => (0.0, 1.0),
            0x4 => (0.5, 0.5),
            0x10 | 0x40 | 0x200 => (H, 0.0),
            0x20 | 0x80 | 0x400 => (0.0, H),
            0x100 => (H, H),
            _ => (0.0, 0.0),
        })
        .chain(std::iter::repeat((0.0, 0.0)))
        .take(channels as usize)
        .collect()
}

impl Audio {
    /// Abre la captura en el hilo compartido `blippy-audio` y devuelve el control para leerla con `poll`.
    pub fn open(source: Source) -> Result<Self> {
        let id = NEXT_CHANNEL_ID.fetch_add(1, Ordering::Relaxed);
        let shared = Arc::new(Shared::default());
        let device_id = AudioHub::open(id, source.clone(), shared.clone())?;
        Ok(Self { id, source, device_id, shared, scratch: Vec::new(), free: Vec::new() })
    }

    /// Pasa al buffer los paquetes que leyó el hilo, ubicados en la línea de tiempo según su marca QPC.
    pub fn poll(&mut self, buf: &mut AudioBuf, t0: i64) -> Result<()> {
        let err = {
            let mut read = self.shared.read.lock().unwrap();
            for v in self.free.drain(..) {
                if read.free.len() < MAX_POOL {
                    read.free.push(v);
                }
            }
            std::mem::swap(&mut self.scratch, &mut read.packets);
            read.error.take()
        };
        for mut p in self.scratch.drain(..) {
            let pos = if p.qpc != 0 { frames_at(p.qpc - t0) } else { buf.end() };
            buf.push_at(pos, p.stereo.as_deref(), p.frames);
            if let Some(mut stereo) = p.stereo.take() {
                if self.free.len() < MAX_POOL {
                    stereo.clear();
                    self.free.push(stereo);
                }
            }
        }
        err.map_or(Ok(()), Err)
    }
}

impl Drop for Audio {
    fn drop(&mut self) {
        // Despierta al hilo `blippy-audio` para que retire y cierre el cliente enseguida.
        self.shared.stop.store(true, Ordering::Relaxed);
        AudioHub::remove(self.id);
    }
}

impl Client {
    unsafe fn open(source: &Source) -> Result<Self> {
        let mic = matches!(source, Source::Mic(_));
        let (client, device_id) = match source {
            Source::System => {
                let dev = default_device()?;
                let id = device_id(&dev);
                (dev.Activate::<IAudioClient>(CLSCTX_ALL, None)?, id)
            }
            Source::Only(pid) => (activate_process(*pid, true)?, String::new()),
            Source::AllBut(pid) => (activate_process(*pid, false)?, String::new()),
            Source::Mic(id) => {
                let en: IMMDeviceEnumerator = CoCreateInstance(&MMDeviceEnumerator, None, CLSCTX_ALL)?;
                let dev = if id.is_empty() {
                    en.GetDefaultAudioEndpoint(eCapture, eConsole)?
                } else {
                    en.GetDevice(&windows::core::HSTRING::from(id.as_str()))?
                };
                (dev.Activate::<IAudioClient>(CLSCTX_ALL, None)?, device_id(&dev))
            }
        };
        let loopback = if mic { 0 } else { AUDCLNT_STREAMFLAGS_LOOPBACK };
        let event = CreateEventW(None, false, false, PCWSTR::null())?;
        // Los canales del dispositivo (la captura por proceso no tiene formato propio: usa el de la
        // salida por defecto). Windows solo cambia la frecuencia a 48 kHz; los canales los baja Blippy.
        let (channels, mask) = match source {
            Source::Only(_) | Source::AllBut(_) => mix_layout(&default_device()?.Activate::<IAudioClient>(CLSCTX_ALL, None)?),
            _ => mix_layout(&client),
        };
        let format = WAVEFORMATEXTENSIBLE {
            Format: WAVEFORMATEX {
                wFormatTag: WAVE_FORMAT_EXTENSIBLE,
                nChannels: channels,
                nSamplesPerSec: RATE as u32,
                nAvgBytesPerSec: RATE as u32 * channels as u32 * 4,
                nBlockAlign: channels * 4,
                wBitsPerSample: 32,
                cbSize: 22,
            },
            Samples: WAVEFORMATEXTENSIBLE_0 { wValidBitsPerSample: 32 },
            dwChannelMask: if mask == 0 { (1u32 << channels) - 1 } else { mask },
            SubFormat: SUBTYPE_IEEE_FLOAT,
        };
        client.Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            loopback
                | AUDCLNT_STREAMFLAGS_EVENTCALLBACK
                | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
                | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
            2_000_000,
            0,
            &format.Format,
            None,
        )?;
        client.SetEventHandle(event)?;
        let cap: IAudioCaptureClient = client.GetService()?;
        client.Start()?;
        Ok(Self { client, cap, event, device_id, downmix: downmix(channels, mask) })
    }

    /// Suma a `got` los paquetes disponibles, ya en estéreo, reciclando buffers de `pool`.
    unsafe fn read(&self, got: &mut Vec<Packet>, pool: &mut Vec<Vec<i16>>) -> Result<()> {
        while self.cap.GetNextPacketSize()? != 0 {
            let mut data = std::ptr::null_mut();
            let mut frames = 0u32;
            let mut flags = 0u32;
            let mut qpc = 0u64;
            self.cap.GetBuffer(&mut data, &mut frames, &mut flags, None, Some(&mut qpc))?;
            let stereo = (flags & AUDCLNT_BUFFERFLAGS_SILENT.0 as u32 == 0 && !data.is_null()).then(|| {
                let ch = self.downmix.len();
                let src = std::slice::from_raw_parts(data as *const f32, frames as usize * ch);
                let needed = frames as usize * 2;
                let mut out = pool.pop().unwrap_or_else(|| Vec::with_capacity(needed));
                out.clear();
                out.reserve(needed);
                for f in src.chunks_exact(ch) {
                    let (mut l, mut r) = (0.0f32, 0.0f32);
                    for (x, (gl, gr)) in f.iter().zip(&self.downmix) {
                        l += x * gl;
                        r += x * gr;
                    }
                    out.push((l.clamp(-1.0, 1.0) * 32767.0) as i16);
                    out.push((r.clamp(-1.0, 1.0) * 32767.0) as i16);
                }
                out
            });
            self.cap.ReleaseBuffer(frames)?;
            got.push(Packet { qpc: qpc as i64, frames: frames as usize, stereo });
        }
        Ok(())
    }
}

impl Drop for Client {
    fn drop(&mut self) {
        unsafe {
            let _ = self.client.Stop();
            let _ = CloseHandle(self.event);
        }
    }
}

#[implement(IActivateAudioInterfaceCompletionHandler)]
struct Activated(mpsc::SyncSender<()>);

impl IActivateAudioInterfaceCompletionHandler_Impl for Activated_Impl {
    fn ActivateCompleted(&self, _op: Option<&IActivateAudioInterfaceAsyncOperation>) -> windows::core::Result<()> {
        let _ = self.0.try_send(());
        Ok(())
    }
}

/// PROPVARIANT con VT_BLOB (diseño de memoria x64) apuntando a los parámetros de activación.
#[repr(C)]
struct BlobVariant {
    vt: u16,
    r1: u16,
    r2: u16,
    r3: u16,
    size: u32,
    _pad: u32,
    data: *const u8,
}

unsafe fn activate_process(pid: u32, include: bool) -> Result<IAudioClient> {
    let params = AUDIOCLIENT_ACTIVATION_PARAMS {
        ActivationType: AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK,
        Anonymous: AUDIOCLIENT_ACTIVATION_PARAMS_0 {
            ProcessLoopbackParams: AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS {
                TargetProcessId: pid,
                ProcessLoopbackMode: if include {
                    PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE
                } else {
                    PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE
                },
            },
        },
    };
    let blob = BlobVariant {
        vt: 65, // VT_BLOB
        r1: 0,
        r2: 0,
        r3: 0,
        size: std::mem::size_of::<AUDIOCLIENT_ACTIVATION_PARAMS>() as u32,
        _pad: 0,
        data: &params as *const _ as *const u8,
    };
    let (tx, rx) = mpsc::sync_channel(1);
    let handler: IActivateAudioInterfaceCompletionHandler = Activated(tx).into();
    let op = ActivateAudioInterfaceAsync(
        VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
        &IAudioClient::IID,
        Some(&blob as *const BlobVariant as *const windows::core::PROPVARIANT),
        &handler,
    )?;
    // Esto corre en el hilo de video: si Windows no contesta enseguida, se sigue sin este audio
    // (se reintenta en unos segundos) en vez de congelar la grabación.
    rx.recv_timeout(Duration::from_secs(1)).map_err(|_| anyhow!(tr!(
        "la captura de audio por proceso no respondió",
        "per-process audio capture didn't respond",
        "a captura de áudio por processo não respondeu"
    )))?;
    let mut hr = windows::core::HRESULT(0);
    let mut unk = None;
    op.GetActivateResult(&mut hr, &mut unk)?;
    hr.ok()?;
    Ok(unk.ok_or_else(|| anyhow!("sin cliente de audio"))?.cast()?)
}

unsafe fn default_device() -> Result<IMMDevice> {
    let en: IMMDeviceEnumerator = CoCreateInstance(&MMDeviceEnumerator, None, CLSCTX_ALL)?;
    Ok(en.GetDefaultAudioEndpoint(eRender, eConsole)?)
}

unsafe fn device_id(dev: &IMMDevice) -> String {
    match dev.GetId() {
        Ok(p) => {
            let s = p.to_string().unwrap_or_default();
            CoTaskMemFree(Some(p.0 as *const _));
            s
        }
        Err(_) => String::new(),
    }
}

/// Micrófonos conectados: (id, nombre).
pub fn capture_devices() -> Vec<(String, String)> {
    use windows::Win32::Devices::FunctionDiscovery::PKEY_Device_FriendlyName;
    use windows::Win32::System::Com::STGM_READ;
    let mut v = Vec::new();
    unsafe {
        let Ok(en) = CoCreateInstance::<_, IMMDeviceEnumerator>(&MMDeviceEnumerator, None, CLSCTX_ALL) else { return v };
        let Ok(col) = en.EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE) else { return v };
        for i in 0..col.GetCount().unwrap_or(0) {
            let Ok(dev) = col.Item(i) else { continue };
            let id = device_id(&dev);
            let name = dev
                .OpenPropertyStore(STGM_READ)
                .and_then(|ps| ps.GetValue(&PKEY_Device_FriendlyName))
                .map(|p| p.to_string())
                .unwrap_or_else(|_| tr!("Micrófono", "Microphone", "Microfone").into());
            v.push((id, name));
        }
    }
    v
}

/// Id del dispositivo de salida por defecto (para detectar si el usuario cambió de auriculares).
pub fn current_default_id() -> String {
    unsafe { default_device().map(|d| device_id(&d)).unwrap_or_default() }
}

/// Maximum silence gap filled with zeros on QPC jump (5 s at 48 kHz).
const MAX_GAP_FRAMES: i64 = RATE * 5;

/// Buffer circular de PCM estéreo intercalado. `start` = índice de frame (desde t0) de data[0].
#[derive(Default)]
pub struct AudioBuf {
    pub start: i64,
    pub data: VecDeque<i16>,
}

impl AudioBuf {
    pub fn end(&self) -> i64 {
        self.start + (self.data.len() / 2) as i64
    }

    #[inline]
    pub fn has_audio_in(&self, from: i64, frames: usize) -> bool {
        !self.data.is_empty() && from < self.end() && from + frames as i64 > self.start
    }

    pub fn push_at(&mut self, pos: i64, samples: Option<&[i16]>, frames: usize) {
        if self.data.is_empty() {
            // Skip leading silence without allocating (saves RAM for silent mics before speech).
            let silent = samples.is_none_or(|s| s.iter().all(|&x| x == 0));
            if silent {
                self.start = pos.saturating_add(frames as i64);
                return;
            }
            self.start = pos;
        }
        let end = self.end();
        let mut skip = 0usize;
        if pos > end + RATE / 100 {
            let gap = pos - end;
            if gap > MAX_GAP_FRAMES {
                // Huge QPC jump (sleep/resume or long silence): reset window instead of allocating gigabytes of zeros.
                self.data.clear();
                self.start = pos;
            } else {
                // Hueco (no sonaba nada): rellenar con silencio para mantener la sincronía.
                self.data.extend(std::iter::repeat_n(0, gap as usize * 2));
            }
        } else if pos < end - RATE / 50 {
            // Vamos adelantados: descartar la parte superpuesta.
            skip = ((end - pos) as usize).min(frames);
        }
        match samples {
            Some(s) => self.data.extend(s[skip * 2..].iter().copied()),
            None => self.data.extend(std::iter::repeat_n(0, (frames - skip) * 2)),
        }
    }

    pub fn trim_before(&mut self, frame: i64) {
        if frame > self.start {
            let n = ((frame - self.start) as usize).min(self.data.len() / 2);
            self.data.drain(..n * 2);
            self.start += n as i64;
        }
    }

    /// Empties the buffer and frees its backing heap allocation immediately.
    pub fn clear_and_release(&mut self) {
        self.start = 0;
        self.data = VecDeque::new();
    }

    /// Shrinks excess doubled capacity when live audio fits within `max_frames`.
    pub fn shrink_excess(&mut self, max_frames: usize) {
        let max_samples = max_frames.saturating_mul(2);
        let threshold = max_samples.saturating_mul(3) / 2;
        if self.data.len() <= max_samples && self.data.capacity() > threshold {
            self.data.shrink_to(max_samples);
        }
    }

    /// Copia solo las muestras en `[from, to)` (en frames desde `t0`) para mezclar fuera del hilo de grabación.
    pub fn snapshot(&self, from: i64, to: i64) -> Self {
        let lo = from.max(self.start);
        let hi = to.min(self.end());
        if hi <= lo {
            return Self::default();
        }
        let mut first = ((lo - self.start) * 2) as usize;
        let mut left = ((hi - lo) * 2) as usize;
        let mut data = Vec::with_capacity(left);
        let (a, b) = self.data.as_slices();
        for part in [a, b] {
            if left == 0 {
                break;
            }
            let src = part.get(first..).unwrap_or(&[]);
            first = first.saturating_sub(part.len());
            let n = src.len().min(left);
            data.extend_from_slice(&src[..n]);
            left -= n;
        }
        Self { start: lo, data: data.into() }
    }

    /// Suma en `out` (estéreo intercalado, que empieza en el frame `from`) lo grabado en ese tramo,
    /// multiplicado por `gain`. Recorre las dos mitades del buffer circular de corrido.
    #[inline(never)] // se llama por tramo: copiarlo en cada llamada agranda el exe 3 KB sin ganar nada
    pub fn mix_into(&self, out: &mut [f32], from: i64, gain: f32) {
        let skip = (((self.start - from).max(0) * 2) as usize).min(out.len());
        let mut out = &mut out[skip..];
        let mut first = ((from - self.start).max(0) * 2) as usize;
        let (a, b) = self.data.as_slices();
        for part in [a, b] {
            let src = part.get(first..).unwrap_or(&[]);
            first = first.saturating_sub(part.len());
            let n = src.len().min(out.len());
            for (o, &s) in out[..n].iter_mut().zip(src) {
                *o += s as f32 * gain;
            }
            out = &mut std::mem::take(&mut out)[n..];
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn push_at_fills_gap_and_trims_overlap() {
        let mut buf = AudioBuf::default();
        buf.push_at(100, Some(&[1, 2, 3, 4]), 2);
        assert_eq!(buf.start, 100);
        assert_eq!(buf.end(), 102);

        let gap_pos = buf.end() + RATE / 100 + 2;
        buf.push_at(gap_pos, Some(&[5, 6]), 1);
        assert_eq!(buf.end(), gap_pos + 1);
        let gap_len = (RATE / 100 + 2) as usize * 2;
        let all: Vec<i16> = buf.data.iter().copied().collect();
        assert_eq!(&all[..4], &[1, 2, 3, 4]);
        assert!(all[4..4 + gap_len].iter().all(|&s| s == 0));
        assert_eq!(&all[4 + gap_len..], &[5, 6]);

        let end_before = buf.end();
        let overlap_frames = (RATE / 50 + 2) as usize;
        let mut overlap = vec![0i16; overlap_frames * 2 + 2];
        overlap[overlap_frames * 2] = 7;
        overlap[overlap_frames * 2 + 1] = 8;
        buf.push_at(end_before - overlap_frames as i64, Some(&overlap), overlap_frames + 1);
        assert_eq!(buf.end(), end_before + 1);
        let last = buf.data.len();
        assert_eq!((buf.data[last - 2], buf.data[last - 1]), (7, 8));
    }

    #[test]
    fn push_at_skips_leading_silence_without_allocating() {
        let mut buf = AudioBuf::default();
        buf.push_at(100, None, 480);
        assert!(buf.data.is_empty());
        assert_eq!(buf.data.capacity(), 0);
        assert_eq!(buf.start, 580);
        assert_eq!(buf.end(), 580);

        let zeros = vec![0i16; 960];
        buf.push_at(580, Some(&zeros), 480);
        assert!(buf.data.is_empty());
        assert_eq!(buf.data.capacity(), 0);
        assert_eq!(buf.start, 1060);

        // Non-zero packet anchors `start` at its position and stores samples.
        buf.push_at(1060, Some(&[0, 1, 2, 3]), 2);
        assert_eq!(buf.start, 1060);
        assert_eq!(buf.end(), 1062);
        assert_eq!(buf.data.len(), 4);

        // Subsequent silence while non-empty is preserved for sync.
        buf.push_at(1062, None, 2);
        assert_eq!(buf.end(), 1064);
        assert_eq!(buf.data.len(), 8);
    }

    #[test]
    fn clear_and_release_and_shrink_excess() {
        let mut buf = AudioBuf::default();
        buf.data.reserve(1024);
        buf.push_at(0, Some(&[1, 2, 3, 4]), 2);
        assert!(buf.data.capacity() >= 1024);

        // When live data <= max_samples and capacity > 1.5 * max_samples, shrink_to runs.
        let before = buf.data.capacity();
        buf.shrink_excess(16);
        assert!(buf.data.capacity() < before);
        assert_eq!(buf.data.len(), 4);

        // No-op when live data exceeds max_frames.
        let cap_now = buf.data.capacity();
        buf.shrink_excess(1);
        assert_eq!(buf.data.capacity(), cap_now);

        buf.clear_and_release();
        assert_eq!(buf.start, 0);
        assert!(buf.data.is_empty());
        assert_eq!(buf.data.capacity(), 0);
    }

    #[test]
    fn push_at_huge_gap_resets_without_allocating_zeros() {
        let mut buf = AudioBuf::default();
        assert!(!buf.has_audio_in(0, 1024));
        buf.push_at(100, Some(&[1, 2, 3, 4]), 2);
        assert!(buf.has_audio_in(100, 1));
        assert!(buf.has_audio_in(90, 11));
        assert!(!buf.has_audio_in(102, 10));
        assert!(!buf.has_audio_in(0, 100));

        // 30-minute QPC jump (> MAX_GAP_FRAMES) must reset start cleanly without allocating huge silence.
        let jump_pos = buf.end() + RATE * 60 * 30;
        buf.push_at(jump_pos, Some(&[9, -9]), 1);
        assert_eq!(buf.start, jump_pos);
        assert_eq!(buf.end(), jump_pos + 1);
        assert_eq!(buf.data.len(), 2);
        assert_eq!((buf.data[0], buf.data[1]), (9, -9));
        assert!(!buf.has_audio_in(100, 1024));
        assert!(buf.has_audio_in(jump_pos, 1024));
    }
}
