//! Codificador H.264 de Media Foundation. Primero el de la placa de video (NVENC / AMF / QuickSync), que
//! recibe texturas NV12 de la GPU directo, sin copias a la CPU. Si la placa no tiene (RX 6400, máquinas
//! virtuales, controladores viejos), el de Windows por procesador: la conversión a NV12 sigue en la GPU
//! y solo la imagen ya convertida pasa a la memoria.

use std::mem::ManuallyDrop;

use anyhow::{anyhow, bail, Result};
use serde::{Deserialize, Serialize};
use windows::core::{Interface, GUID, VARIANT};
use windows::Win32::Foundation::LUID;
use windows::Win32::Graphics::Direct3D11::*;
use windows::Win32::Graphics::Dxgi::Common::{DXGI_FORMAT_NV12, DXGI_SAMPLE_DESC};
use windows::Win32::Graphics::Dxgi::IDXGIDevice;
use windows::Win32::Media::MediaFoundation::*;
use windows::Win32::System::Com::{CoCreateInstance, CoTaskMemFree, CLSCTX_INPROC_SERVER};

use super::ring::VideoRing;
use crate::config::fit_short;
use crate::i18n::tr;
use crate::log::log;

#[repr(C)]
struct NvencSession {
    _private: [u8; 0],
}

type NvencPacketCb = unsafe extern "C" fn(
    data: *const u8,
    len: u32,
    pts_100ns: i64,
    is_idr: i32,
    user: *mut core::ffi::c_void,
);

extern "C" {
    fn nvenc_create(
        d3d11_device: *mut core::ffi::c_void,
        width: u32,
        height: u32,
        fps: u32,
        bitrate_bps: u32,
        use_bgra: i32,
        out: *mut *mut NvencSession,
    ) -> i32;
    fn nvenc_encode_cb(
        s: *mut NvencSession,
        d3d11_tex: *mut core::ffi::c_void,
        pts_100ns: i64,
        force_idr: i32,
        cb: NvencPacketCb,
        user: *mut core::ffi::c_void,
    ) -> i32;
    fn nvenc_get_seq_header(
        s: *mut NvencSession,
        buf: *mut u8,
        cap: u32,
        out_len: *mut u32,
    ) -> i32;
    fn nvenc_destroy(s: *mut NvencSession);
}

/// Con qué se codifica el video (lo muestra la ventana principal).
#[derive(Clone, PartialEq, Debug, Serialize, Deserialize)]
pub enum Device {
    /// La placa de video, con su fabricante si se sabe.
    Gpu(Option<String>),
    /// El procesador: la placa no tiene encoder de video.
    Cpu,
}

/// Lo más que se le pide al encoder por procesador (lado corto y cuadros por segundo): 1080p a 60 ocupa un
/// núcleo y medio de un Ryzen 5 5600X, 1080p a 30 un poco más de medio. El procesador también lo usa el juego.
pub const CPU_MAX_SHORT: u32 = 1080;
pub const CPU_MAX_FPS: u32 = 30;

/// Cada cuánto se pide un fotograma clave (100 ns): 2 s reduce a la mitad los IDR pesados en movimiento.
const KEY_EVERY: i64 = 20_000_000;

/// Si pasa esto sin fotogramas clave, el buffer no se puede recortar ni el clip empezar bien (100 ns).
const KEY_LATE: i64 = 5 * KEY_EVERY;

pub struct Encoder {
    /// Antes de esto no se vuelve a pedir un fotograma clave a mano.
    next_key: i64,
    last_key: i64,
    /// Ya se avisó en el log que el encoder no genera fotogramas clave.
    warned_keys: bool,
    path: Path,
    pub pending_input: u32,
    /// SPS y PPS del último fotograma clave: los que de verdad usa el video.
    seq_header: Option<Vec<u8>>,
    provides_samples: bool,
    out_size: u32,
    /// Muestra reutilizable cuando el encoder no provee sus propias muestras de salida.
    out_sample: Option<IMFSample>,
    pub name: String,
    /// Tamaño y cuadros por segundo con que codifica (el de procesador puede usar menos que lo pedido).
    pub width: u32,
    pub height: u32,
    pub fps: u32,
}

/// Cómo le llegan las imágenes al encoder.
enum Path {
    /// Host C de NVENC directo (sincrónico): evita instanciar Media Foundation MFT.
    NvencDirect {
        session: *mut NvencSession,
        bgra: bool,
        bitrate: u32,
    },
    /// Encoder de la placa (asíncrono): lee las texturas de la GPU y avisa con eventos cuándo quiere otra.
    Gpu {
        mft: IMFTransform,
        api: Option<ICodecAPI>,
        events: IMFMediaEventGenerator,
        _mgr: IMFDXGIDeviceManager,
        vendor: Option<String>,
    },
    /// Encoder por procesador (sincrónico): cada imagen se copia a la memoria.
    Cpu {
        mft: IMFTransform,
        api: Option<ICodecAPI>,
        readback: Readback,
    },
}

impl Encoder {
    /// Usa NVENC directo en GPUs NVIDIA; si no está disponible o falla, el encoder MFT de la placa o el procesador.
    pub fn new(device: &ID3D11Device, luid: LUID, w: u32, h: u32, fps: u32, bitrate: u32, prefer_bgra: bool) -> Result<Self> {
        unsafe {
            if !skip_gpu() && is_nvidia(device) {
                let mut session: *mut NvencSession = std::ptr::null_mut();
                let rc = nvenc_create(device.as_raw(), w, h, fps, bitrate, prefer_bgra as i32, &mut session);
                if rc == 0 && !session.is_null() {
                    let mut sh_buf = [0u8; 512];
                    let mut sh_len = 0u32;
                    let seq_header = (nvenc_get_seq_header(session, sh_buf.as_mut_ptr(), sh_buf.len() as u32, &mut sh_len) == 0
                        && sh_len > 0
                        && (sh_len as usize) <= sh_buf.len())
                        .then(|| sh_buf[..sh_len as usize].to_vec());
                    let name = if prefer_bgra { "NVENC directo (BGRA)" } else { "NVENC directo (NV12)" };
                    return Ok(Self {
                        next_key: 0,
                        last_key: 0,
                        warned_keys: false,
                        path: Path::NvencDirect { session, bgra: prefer_bgra, bitrate },
                        pending_input: 1,
                        seq_header,
                        provides_samples: false,
                        out_size: 0,
                        out_sample: None,
                        name: name.into(),
                        width: w,
                        height: h,
                        fps,
                    });
                }
                log(&format!("nvenc_create falló ({rc}): se prueba Media Foundation"));
            }

            // Si ni se pueden buscar (máquinas virtuales, el adaptador básico de Windows), también va el procesador.
            let gpu_encoders = gpu_encoders(luid).unwrap_or_else(|e| {
                log(&format!("no se pudieron buscar encoders en la placa: {e}"));
                Vec::new()
            });
            for (act, name, vendor) in gpu_encoders {
                let gpu = act.ActivateObject::<IMFTransform>().map_err(Into::into).and_then(|mft| {
                    let (events, mgr) = gpu_path(&mft, device, &name)?;
                    let api = mft.cast::<ICodecAPI>().ok();
                    let path = Path::Gpu { mft, api, events, _mgr: mgr, vendor };
                    Self::open(path, name.clone(), w, h, fps, bitrate)
                });
                match gpu {
                    Ok(e) => return Ok(e),
                    Err(e) => log(&format!("no se pudo usar {name}: {e}")),
                }
            }
            log("sin encoder de video en la placa: se codifica con el procesador");
            let mft: IMFTransform = CoCreateInstance(&CLSID_MSH264EncoderMFT, None, CLSCTX_INPROC_SERVER).map_err(|e| {
                log(&format!("no está el encoder H.264 de Windows: {e}"));
                anyhow!(tr!(
                    "Windows no tiene el codificador de video H.264. Si es una edición N de Windows, instalá el «Paquete de características multimedia» desde Configuración > Aplicaciones > Características opcionales.",
                    "Windows has no H.264 video encoder. If this is an N edition of Windows, install the “Media Feature Pack” from Settings > Apps > Optional features.",
                    "O Windows não tem o codificador de vídeo H.264. Se for uma edição N do Windows, instale o “Pacote de Recursos de Mídia” em Configurações > Aplicativos > Recursos opcionais."
                ))
            })?;
            let (w, h) = fit_short((w, h), CPU_MAX_SHORT);
            let api = mft.cast::<ICodecAPI>().ok();
            let path = Path::Cpu { mft, api, readback: Readback::new(device, w, h)? };
            Self::open(path, "H.264 de Windows (procesador)".into(), w, h, fps.min(CPU_MAX_FPS), bitrate)
        }
    }

    unsafe fn open(path: Path, name: String, w: u32, h: u32, fps: u32, bitrate: u32) -> Result<Self> {
        let (mft, api, cpu) = match &path {
            Path::Gpu { mft, api, .. } => (mft, api.as_ref(), false),
            Path::Cpu { mft, api, .. } => (mft, api.as_ref(), true),
            Path::NvencDirect { .. } => unreachable!("NvencDirect bypasses Media Foundation"),
        };
        if let Some(api) = api {
            let set = |g: &GUID, v: VARIANT| {
                let _ = api.SetValue(g, &v);
            };
            set(&CODECAPI_AVEncCommonRateControlMode, VARIANT::from(eAVEncCommonRateControlMode_UnconstrainedVBR.0 as u32));
            set(&CODECAPI_AVEncCommonMeanBitRate, VARIANT::from(bitrate));
            // Un fotograma clave por segundo (si no aparecen, `feed` los pide a mano: hay encoders que ignoran esto).
            set(&CODECAPI_AVEncMPVGOPSize, VARIANT::from(fps));
            set(&CODECAPI_AVEncMPVDefaultBPictureCount, VARIANT::from(0u32));
            set(&CODECAPI_AVLowLatencyMode, VARIANT::from(true));
            if cpu {
                // Lo más rápido: el procesador también lo usa el juego.
                set(&CODECAPI_AVEncCommonQualityVsSpeed, VARIANT::from(0u32));
            }
        }

        let ot = MFCreateMediaType()?;
        ot.SetGUID(&MF_MT_MAJOR_TYPE, &MFMediaType_Video)?;
        ot.SetGUID(&MF_MT_SUBTYPE, &MFVideoFormat_H264)?;
        ot.SetUINT32(&MF_MT_AVG_BITRATE, bitrate)?;
        set_video_common(&ot, w, h, fps)?;
        ot.SetUINT32(&MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High.0 as u32)?;
        mft.SetOutputType(0, &ot, 0)?;

        let it = MFCreateMediaType()?;
        it.SetGUID(&MF_MT_MAJOR_TYPE, &MFMediaType_Video)?;
        it.SetGUID(&MF_MT_SUBTYPE, &MFVideoFormat_NV12)?;
        set_video_common(&it, w, h, fps)?;
        if cpu {
            it.SetUINT32(&MF_MT_DEFAULT_STRIDE, w)?;
        }
        mft.SetInputType(0, &it, 0)?;

        let info = mft.GetOutputStreamInfo(0)?;
        let provides = info.dwFlags
            & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES.0 as u32 | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES.0 as u32)
            != 0;
        let out_size = info.cbSize.max(4 * 1024 * 1024);
        let out_sample = if provides {
            None
        } else {
            let s = MFCreateSample()?;
            s.AddBuffer(&MFCreateMemoryBuffer(out_size)?)?;
            Some(s)
        };

        mft.ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0)?;
        mft.ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0)?;

        Ok(Self {
            next_key: 0,
            last_key: 0,
            warned_keys: false,
            path,
            pending_input: 0,
            seq_header: None,
            provides_samples: provides,
            out_size,
            out_sample,
            name,
            width: w,
            height: h,
            fps,
        })
    }

    /// Con qué codifica.
    pub fn device(&self) -> Device {
        match &self.path {
            Path::NvencDirect { .. } => Device::Gpu(Some("NVIDIA".into())),
            Path::Gpu { vendor, .. } => Device::Gpu(vendor.clone()),
            Path::Cpu { .. } => Device::Cpu,
        }
    }

    /// Indica si el encoder acepta texturas BGRA directamente sin conversión a NV12.
    pub fn accepts_bgra(&self) -> bool {
        matches!(self.path, Path::NvencDirect { bgra: true, .. })
    }

    /// Indica si el encoder usa Media Foundation desde sus propios hilos (requiere protección multihilo D3D11).
    pub fn uses_media_foundation(&self) -> bool {
        !matches!(self.path, Path::NvencDirect { .. })
    }

    /// Junta los paquetes listos sin bloquear directo en `ring` y devuelve cuántos se agregaron.
    pub fn poll_into(&mut self, ring: &mut VideoRing) -> Result<usize> {
        let mut pushed = 0usize;
        let events = match &mut self.path {
            Path::NvencDirect { .. } => {
                self.pending_input = 1;
                return Ok(0);
            }
            Path::Gpu { events, .. } => events.clone(),
            // El de procesador codifica al recibir la imagen: lo que sale ya está, y siempre acepta otra.
            Path::Cpu { .. } => {
                while self.pull_into(ring)? {
                    pushed += 1;
                }
                self.pending_input = 1;
                return Ok(pushed);
            }
        };
        loop {
            let ev = match unsafe { events.GetEvent(MF_EVENT_FLAG_NO_WAIT) } {
                Ok(e) => e,
                Err(e) if e.code() == MF_E_NO_EVENTS_AVAILABLE => break,
                Err(e) => return Err(e.into()),
            };
            let t = unsafe { ev.GetType()? };
            if t == METransformNeedInput.0 as u32 {
                self.pending_input += 1;
            } else if t == METransformHaveOutput.0 as u32 && self.pull_into(ring)? {
                pushed += 1;
            }
        }
        Ok(pushed)
    }

    /// Saca un paquete del encoder directo hacia `ring` sin asignar `Arc<[u8]>`.
    fn pull_into(&mut self, ring: &mut VideoRing) -> Result<bool> {
        let mft = match &self.path {
            Path::Gpu { mft, .. } | Path::Cpu { mft, .. } => mft.clone(),
            Path::NvencDirect { .. } => return Ok(false),
        };
        unsafe {
            let own = if self.provides_samples {
                None
            } else if let Some(s) = &self.out_sample {
                let _ = s.DeleteAllItems();
                let _ = s.SetSampleTime(0);
                let _ = s.SetSampleDuration(0);
                if let Ok(mb) = s.GetBufferByIndex(0) {
                    let _ = mb.SetCurrentLength(0);
                }
                Some(s.clone())
            } else {
                let s = MFCreateSample()?;
                s.AddBuffer(&MFCreateMemoryBuffer(self.out_size)?)?;
                self.out_sample = Some(s.clone());
                Some(s)
            };
            let mut buf = [MFT_OUTPUT_DATA_BUFFER {
                dwStreamID: 0,
                pSample: ManuallyDrop::new(own),
                dwStatus: 0,
                pEvents: ManuallyDrop::new(None),
            }];
            let mut status = 0u32;
            let r = mft.ProcessOutput(0, &mut buf, &mut status);
            let sample = ManuallyDrop::take(&mut buf[0].pSample);
            drop(ManuallyDrop::take(&mut buf[0].pEvents));
            match r {
                Ok(()) => {}
                Err(e) if e.code() == MF_E_TRANSFORM_STREAM_CHANGE => {
                    drop(sample);
                    let t = mft.GetOutputAvailableType(0, 0)?;
                    mft.SetOutputType(0, &t, 0)?;
                    if let Ok(info) = mft.GetOutputStreamInfo(0) {
                        let provides = info.dwFlags
                            & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES.0 as u32
                                | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES.0 as u32)
                            != 0;
                        self.provides_samples = provides;
                        if provides {
                            self.out_sample = None;
                        } else {
                            let new_size = info.cbSize.max(self.out_size);
                            let cur_max = self
                                .out_sample
                                .as_ref()
                                .and_then(|s| s.GetBufferByIndex(0).ok())
                                .and_then(|mb| mb.GetMaxLength().ok())
                                .unwrap_or(0);
                            if new_size > cur_max || self.out_sample.is_none() {
                                let s = MFCreateSample()?;
                                s.AddBuffer(&MFCreateMemoryBuffer(new_size)?)?;
                                self.out_sample = Some(s);
                            }
                            self.out_size = new_size;
                        }
                    }
                    return Ok(true);
                }
                Err(e) if e.code() == MF_E_TRANSFORM_NEED_MORE_INPUT => return Ok(false),
                Err(e) => return Err(e.into()),
            }
            let Some(sample) = sample else { return Ok(false) };

            let pts = sample.GetSampleTime().unwrap_or(0);
            let clean = sample.GetUINT32(&MFSampleExtension_CleanPoint).unwrap_or(0) != 0;
            let mb = sample.ConvertToContiguousBuffer()?;
            let mut p = std::ptr::null_mut();
            let mut len = 0u32;
            mb.Lock(&mut p, None, Some(&mut len))?;
            let data = std::slice::from_raw_parts(p, len as usize);

            // Un clip tiene que empezar en una imagen IDR: con otra imagen "limpia" (I sin IDR, que algunos
            // encoders marcan igual) los reproductores muestran negro o verde hasta el próximo IDR.
            // Si la salida no es Annex B no se puede mirar adentro y vale la marca del encoder.
            let key = if is_annex_b(data) { is_keyframe(data) } else { clean };
            if key {
                self.last_key = pts;
            } else if pts - self.last_key > KEY_LATE && !self.warned_keys {
                self.warned_keys = true;
                log(&format!("el encoder {} no genera fotogramas clave: los clips pueden salir negros o verdes", self.name));
            }
            if key {
                let ps = Some(param_sets(data)).filter(|ps| !ps.is_empty());
                if self.seq_header.is_none() {
                    let published = self.published_header();
                    let hex = |h: &Option<Vec<u8>>| h.as_ref().map_or("no".into(), |h| h.iter().map(|b| format!("{b:02x}")).collect::<String>());
                    let same = if ps.is_some() && ps == published { " (iguales)" } else { "" };
                    log(&format!("encabezado H.264{same}: en el video {}, publicado por el encoder {}", hex(&ps), hex(&published)));
                }
                if ps.is_some() {
                    self.seq_header = ps;
                }
            }
            ring.push(data, pts, key);
            mb.Unlock()?;
        }
        Ok(true)
    }

    pub fn feed_into(&mut self, tex: &ID3D11Texture2D, pts: i64, dur: i64, ring: &mut VideoRing) -> Result<()> {
        struct CbCtx<'a> {
            ring: &'a mut VideoRing,
            last_key: &'a mut i64,
            warned_keys: &'a mut bool,
            seq_header: &'a mut Option<Vec<u8>>,
            name: &'a str,
            pushed: bool,
        }
        unsafe extern "C" fn on_nvenc_packet(
            data: *const u8,
            len: u32,
            pts_100ns: i64,
            is_idr: i32,
            user: *mut core::ffi::c_void,
        ) {
            if data.is_null() || len == 0 || user.is_null() {
                return;
            }
            let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                let ctx = &mut *(user as *mut CbCtx<'_>);
                let bytes = std::slice::from_raw_parts(data, len as usize);
                let key = is_idr != 0 || (is_annex_b(bytes) && is_keyframe(bytes));
                if key {
                    *ctx.last_key = pts_100ns;
                    let ps = Some(param_sets(bytes)).filter(|ps| !ps.is_empty());
                    if ps.is_some() {
                        *ctx.seq_header = ps;
                    }
                } else if pts_100ns - *ctx.last_key > KEY_LATE && !*ctx.warned_keys {
                    *ctx.warned_keys = true;
                    log(&format!("el encoder {} no genera fotogramas clave: los clips pueden salir negros o verdes", ctx.name));
                }
                ctx.ring.push(bytes, pts_100ns, key);
                ctx.pushed = true;
            }));
        }
        unsafe {
            // Solo si el encoder no generó uno solo (con margen: los paquetes salen unos cuadros después).
            let force_key = pts >= self.next_key && pts - self.last_key > KEY_EVERY * 3 / 2;
            if force_key {
                self.next_key = pts + KEY_EVERY;
            }
            match &mut self.path {
                Path::NvencDirect { session, .. } => {
                    let mut cb_ctx = CbCtx {
                        ring,
                        last_key: &mut self.last_key,
                        warned_keys: &mut self.warned_keys,
                        seq_header: &mut self.seq_header,
                        name: &self.name,
                        pushed: false,
                    };
                    let rc = nvenc_encode_cb(
                        *session,
                        tex.as_raw(),
                        pts,
                        force_key as i32,
                        on_nvenc_packet,
                        (&mut cb_ctx as *mut CbCtx<'_>).cast(),
                    );
                    if rc != 0 {
                        return Err(anyhow!("nvenc_encode_cb failed ({rc})"));
                    }
                    let _ = cb_ctx.pushed;
                }
                Path::Gpu { mft, api, .. } => {
                    if force_key {
                        if let Some(api) = api {
                            let _ = api.SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &VARIANT::from(1u32));
                        }
                    }
                    let buf = MFCreateDXGISurfaceBuffer(&ID3D11Texture2D::IID, tex, 0, false)?;
                    if let Ok(b2) = buf.cast::<IMF2DBuffer>() {
                        if let Ok(len) = b2.GetContiguousLength() {
                            let _ = buf.SetCurrentLength(len);
                        }
                    }
                    let s = MFCreateSample()?;
                    s.AddBuffer(&buf)?;
                    s.SetSampleTime(pts)?;
                    s.SetSampleDuration(dur)?;
                    mft.ProcessInput(0, &s, 0)?;
                }
                Path::Cpu { mft, api, readback } => {
                    if force_key {
                        if let Some(api) = api {
                            let _ = api.SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &VARIANT::from(1u32));
                        }
                    }
                    let buf = readback.read(tex)?;
                    let s = MFCreateSample()?;
                    s.AddBuffer(&buf)?;
                    s.SetSampleTime(pts)?;
                    s.SetSampleDuration(dur)?;
                    mft.ProcessInput(0, &s, 0)?;
                }
            }
        }
        self.pending_input = self.pending_input.saturating_sub(1);
        Ok(())
    }

    /// SPS y PPS que el encoder publica en su tipo de salida. El de AMD no coincide con lo que
    /// codifica (dice POC tipo 2 y los cuadros usan tipo 0): con ese encabezado el MP4 sale negro o verde.
    fn published_header(&self) -> Option<Vec<u8>> {
        let mft = match &self.path {
            Path::Gpu { mft, .. } | Path::Cpu { mft, .. } => mft,
            Path::NvencDirect { .. } => return None,
        };
        unsafe {
            let t = mft.GetOutputCurrentType(0).ok()?;
            let mut v = vec![0u8; t.GetBlobSize(&MF_MT_MPEG_SEQUENCE_HEADER).ok()? as usize];
            t.GetBlob(&MF_MT_MPEG_SEQUENCE_HEADER, &mut v, None).ok()?;
            Some(v)
        }
    }

    /// Tipo de salida serializado (para reconstruirlo en el hilo que escribe el MP4), con el encabezado
    /// que viene en el video si lo hay, y si no el que publica el encoder ahora.
    pub fn type_blob(&self) -> Option<Vec<u8>> {
        unsafe {
            let t = match &self.path {
                Path::NvencDirect { bitrate, .. } => {
                    let t = MFCreateMediaType().ok()?;
                    t.SetGUID(&MF_MT_MAJOR_TYPE, &MFMediaType_Video).ok()?;
                    t.SetGUID(&MF_MT_SUBTYPE, &MFVideoFormat_H264).ok()?;
                    t.SetUINT32(&MF_MT_AVG_BITRATE, *bitrate).ok()?;
                    set_video_common(&t, self.width, self.height, self.fps).ok()?;
                    t.SetUINT32(&MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High.0 as u32).ok()?;
                    t
                }
                Path::Gpu { mft, .. } | Path::Cpu { mft, .. } => {
                    let src = mft.GetOutputCurrentType(0).ok()?;
                    let t = MFCreateMediaType().ok()?;
                    src.CopyAllItems(&t).ok()?;
                    t
                }
            };
            if let Some(sh) = &self.seq_header {
                t.SetBlob(&MF_MT_MPEG_SEQUENCE_HEADER, sh).ok()?;
            }
            let size = MFGetAttributesAsBlobSize(&t).ok()?;
            let mut v = vec![0u8; size as usize];
            MFGetAttributesAsBlob(&t, &mut v).ok()?;
            Some(v)
        }
    }
}

impl Drop for Encoder {
    fn drop(&mut self) {
        unsafe {
            match &mut self.path {
                Path::NvencDirect { session, .. } => {
                    if !session.is_null() {
                        nvenc_destroy(*session);
                        *session = std::ptr::null_mut();
                    }
                }
                Path::Gpu { mft, .. } | Path::Cpu { mft, .. } => {
                    let _ = mft.ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
                    let _ = mft.ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
                    if let Ok(sd) = mft.cast::<IMFShutdown>() {
                        let _ = sd.Shutdown();
                    }
                }
            }
        }
    }
}

unsafe fn is_nvidia(device: &ID3D11Device) -> bool {
    let Ok(dxgi) = device.cast::<IDXGIDevice>() else { return false };
    let Ok(adapter) = dxgi.GetAdapter() else { return false };
    let Ok(desc) = adapter.GetDesc() else { return false };
    desc.VendorId == 0x10DE
}

unsafe fn set_video_common(t: &IMFMediaType, w: u32, h: u32, fps: u32) -> Result<()> {
    t.SetUINT64(&MF_MT_FRAME_SIZE, ((w as u64) << 32) | h as u64)?;
    t.SetUINT64(&MF_MT_FRAME_RATE, ((fps as u64) << 32) | 1)?;
    t.SetUINT64(&MF_MT_PIXEL_ASPECT_RATIO, (1u64 << 32) | 1)?;
    t.SetUINT32(&MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive.0 as u32)?;
    let _ = t.SetUINT32(&MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709.0 as u32);
    let _ = t.SetUINT32(&MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235.0 as u32);
    let _ = t.SetUINT32(&MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709.0 as u32);
    let _ = t.SetUINT32(&MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709.0 as u32);
    Ok(())
}

/// Prepara un encoder de la placa: asíncrono y leyendo las texturas de la GPU que captura.
unsafe fn gpu_path(mft: &IMFTransform, device: &ID3D11Device, name: &str) -> Result<(IMFMediaEventGenerator, IMFDXGIDeviceManager)> {
    let attrs = mft.GetAttributes()?;
    if attrs.GetUINT32(&MF_TRANSFORM_ASYNC).unwrap_or(0) == 0 {
        bail!("el encoder {name} no es asíncrono");
    }
    attrs.SetUINT32(&MF_TRANSFORM_ASYNC_UNLOCK, 1)?;
    let _ = attrs.SetUINT32(&MF_LOW_LATENCY, 1);

    let mut token = 0u32;
    let mut mgr = None;
    MFCreateDXGIDeviceManager(&mut token, &mut mgr)?;
    let mgr = mgr.unwrap();
    mgr.ResetDevice(device, token)?;
    mft.ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, mgr.as_raw() as usize)?;
    Ok((mft.cast()?, mgr))
}

/// Encoders H.264 de la placa que captura (importa en notebooks con dos GPUs), con nombre y fabricante.
unsafe fn gpu_encoders(luid: LUID) -> Result<Vec<(IMFActivate, String, Option<String>)>> {
    // Prueba: en una placa que no existe la búsqueda falla, y se tiene que seguir con el procesador.
    let luid = if skip_gpu() { LUID { LowPart: u32::MAX, HighPart: i32::MAX } } else { luid };
    let input = MFT_REGISTER_TYPE_INFO { guidMajorType: MFMediaType_Video, guidSubtype: MFVideoFormat_NV12 };
    let output = MFT_REGISTER_TYPE_INFO { guidMajorType: MFMediaType_Video, guidSubtype: MFVideoFormat_H264 };
    let mut attrs = None;
    MFCreateAttributes(&mut attrs, 1)?;
    let attrs = attrs.unwrap();
    let luid_bytes = std::slice::from_raw_parts(&luid as *const LUID as *const u8, std::mem::size_of::<LUID>());
    attrs.SetBlob(&MFT_ENUM_ADAPTER_LUID, luid_bytes)?;

    let mut ptr: *mut Option<IMFActivate> = std::ptr::null_mut();
    let mut count = 0u32;
    MFTEnum2(
        MFT_CATEGORY_VIDEO_ENCODER,
        MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
        Some(&input),
        Some(&output),
        &attrs,
        &mut ptr,
        &mut count,
    )?;
    if ptr.is_null() {
        return Ok(Vec::new());
    }
    let v = std::slice::from_raw_parts_mut(ptr, count as usize)
        .iter_mut()
        .filter_map(|a| a.take())
        .map(|a| {
            let name = string_attr(&a, &MFT_FRIENDLY_NAME_Attribute).unwrap_or_else(|| "encoder".into());
            let vendor = string_attr(&a, &MFT_ENUM_HARDWARE_VENDOR_ID_Attribute).as_deref().and_then(vendor_name);
            (a, name, vendor)
        })
        .collect();
    CoTaskMemFree(Some(ptr as *const _));
    Ok(v)
}

/// Con `devtools`, la variable CLIPPY_CPU_ENCODER hace que no se encuentre ningún encoder en la placa.
#[cfg(feature = "devtools")]
fn skip_gpu() -> bool {
    std::env::var_os("CLIPPY_CPU_ENCODER").is_some()
}

#[cfg(not(feature = "devtools"))]
fn skip_gpu() -> bool {
    false
}

/// Fabricante a partir del id PCI que publica el encoder ("VEN_10DE").
fn vendor_name(id: &str) -> Option<String> {
    let name = match u32::from_str_radix(id.trim().trim_start_matches("VEN_"), 16).ok()? {
        0x10DE => "NVIDIA",
        0x1002 | 0x1022 => "AMD",
        0x8086 => "Intel",
        0x5143 => "Qualcomm",
        _ => return None,
    };
    Some(name.into())
}

unsafe fn string_attr(act: &IMFActivate, key: &GUID) -> Option<String> {
    let mut p = windows::core::PWSTR::null();
    let mut len = 0u32;
    act.GetAllocatedString(key, &mut p, &mut len).ok()?;
    let s = p.to_string().ok();
    CoTaskMemFree(Some(p.0 as *const _));
    s
}

/// Copia las imágenes NV12 ya convertidas en la GPU a la memoria, para el encoder por procesador.
struct Readback {
    staging: ID3D11Texture2D,
    context: ID3D11DeviceContext,
    w: usize,
    h: usize,
}

impl Readback {
    unsafe fn new(device: &ID3D11Device, w: u32, h: u32) -> Result<Self> {
        let d = D3D11_TEXTURE2D_DESC {
            Width: w,
            Height: h,
            MipLevels: 1,
            ArraySize: 1,
            Format: DXGI_FORMAT_NV12,
            SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
            Usage: D3D11_USAGE_STAGING,
            BindFlags: 0,
            CPUAccessFlags: D3D11_CPU_ACCESS_READ.0 as u32,
            MiscFlags: 0,
        };
        let mut staging = None;
        device.CreateTexture2D(&d, None, Some(&mut staging))?;
        Ok(Self { staging: staging.unwrap(), context: device.GetImmediateContext()?, w: w as usize, h: h as usize })
    }

    /// La imagen en un buffer de memoria con las filas juntas: el plano Y y después el UV intercalado.
    unsafe fn read(&self, tex: &ID3D11Texture2D) -> Result<IMFMediaBuffer> {
        self.context.CopyResource(&self.staging, tex);
        let mut m = D3D11_MAPPED_SUBRESOURCE::default();
        self.context.Map(&self.staging, 0, D3D11_MAP_READ, 0, Some(&mut m))?;
        let len = self.w * self.h * 3 / 2;
        let copy = || -> Result<IMFMediaBuffer> {
            let buf = MFCreateMemoryBuffer(len as u32)?;
            let mut dst = std::ptr::null_mut();
            buf.Lock(&mut dst, None, None)?;
            // En la textura mapeada el plano UV empieza después de `h` filas de `RowPitch` bytes.
            for row in 0..self.h * 3 / 2 {
                std::ptr::copy_nonoverlapping((m.pData as *const u8).add(row * m.RowPitch as usize), dst.add(row * self.w), self.w);
            }
            buf.Unlock()?;
            buf.SetCurrentLength(len as u32)?;
            Ok(buf)
        };
        let r = copy();
        self.context.Unmap(&self.staging, 0);
        r
    }
}

// --- Utilidades Annex-B -------------------------------------------------------

fn trim_nal(d: &[u8], s: usize, mut e: usize) -> Option<&[u8]> {
    while e > s && d[e - 1] == 0 {
        e -= 1;
    }
    (e > s).then_some(&d[s..e])
}

/// Recorre los NAL Annex-B (00 00 01 y 00 00 00 01) sin asignar memoria; corta si `f` devuelve `true`.
fn for_each_nal(d: &[u8], mut f: impl FnMut(&[u8]) -> bool) {
    let mut i = 0;
    let mut start = None;
    while i + 3 <= d.len() {
        if d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1 {
            if let Some(nal) = start.and_then(|s| trim_nal(d, s, i)) {
                if f(nal) {
                    return;
                }
            }
            i += 3;
            start = Some(i);
        } else {
            i += 1;
        }
    }
    if let Some(nal) = start.and_then(|s| trim_nal(d, s, d.len())) {
        f(nal);
    }
}

fn nal_type(n: &[u8]) -> u8 {
    n[0] & 0x1f
}

/// ¿Empieza con un código de inicio (00 00 01 o 00 00 00 01)?
fn is_annex_b(d: &[u8]) -> bool {
    d.starts_with(&[0, 0, 1]) || d.starts_with(&[0, 0, 0, 1])
}

/// ¿Hay una imagen IDR (NAL 5)?
fn is_keyframe(d: &[u8]) -> bool {
    let mut key = false;
    for_each_nal(d, |n| {
        if nal_type(n) == 5 {
            key = true;
            true
        } else {
            false
        }
    });
    key
}

/// SPS (7) y PPS (8), para el encabezado del MP4.
fn param_sets(d: &[u8]) -> Vec<u8> {
    let mut v = Vec::new();
    for_each_nal(d, |n| {
        if matches!(nal_type(n), 7 | 8) {
            v.extend_from_slice(&[0, 0, 0, 1]);
            v.extend_from_slice(n);
        }
        false
    });
    v
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn annex_b_detection() {
        assert!(is_annex_b(&[0, 0, 1, 0x65]));
        assert!(is_annex_b(&[0, 0, 0, 1, 0x67]));
        assert!(!is_annex_b(&[0, 0, 0, 2, 0x65]));
        assert!(!is_annex_b(&[0x65, 0x88]));
        assert!(!is_annex_b(&[]));
    }

    #[test]
    fn keyframe_detection() {
        assert!(is_keyframe(&[0, 0, 1, 0x65, 0x88]));
        assert!(is_keyframe(&[0, 0, 0, 1, 0x65, 0x88]));
        assert!(!is_keyframe(&[0, 0, 1, 0x41, 0x9a]));
        assert!(!is_keyframe(&[0, 0, 0, 1, 0x41, 0x9a]));
        assert!(!is_keyframe(&[]));
        assert!(!is_keyframe(&[0x65, 0x88]));
        let idr_seq = [
            0, 0, 0, 1, 0x67, 0x42, 0x00, // SPS
            0, 0, 0, 1, 0x68, 0xce, // PPS
            0, 0, 1, 0x65, 0x88, // IDR
        ];
        assert!(is_keyframe(&idr_seq));
    }

    #[test]
    fn keyframe_short_circuits_on_idr() {
        let data = [
            0, 0, 1, 0x67, 0x42,
            0, 0, 1, 0x65, 0x88,
            0, 0, 1, 0x41, 0x9a,
        ];
        let mut seen = Vec::new();
        for_each_nal(&data, |n| {
            seen.push(nal_type(n));
            nal_type(n) == 5
        });
        assert_eq!(seen, vec![7, 5]);
    }

    #[test]
    fn param_sets_extracts_and_trims() {
        let data = [
            0, 0, 1, 0x67, 0x42, 0x00, 0x00, // SPS with trailing zeros
            0, 0, 0, 1, 0x68, 0xce, 0x00, // PPS with trailing zero
            0, 0, 1, 0x06, 0x05, // SEI (skipped)
            0, 0, 0, 1, 0x65, 0x88, 0x00, 0x00, // IDR (skipped)
        ];
        assert_eq!(
            param_sets(&data),
            vec![0, 0, 0, 1, 0x67, 0x42, 0, 0, 0, 1, 0x68, 0xce]
        );
        assert!(param_sets(&[0, 0, 1, 0x41, 0x9a]).is_empty());
        assert!(param_sets(&[]).is_empty());
    }

    #[test]
    fn for_each_nal_handles_edge_cases() {
        let mut out = Vec::new();
        // Leading garbage, back-to-back start codes, mixed 3/4-byte, trailing zeros.
        let data = [
            0xff, 0xaa,
            0, 0, 1,
            0, 0, 0, 1, 0x67, 0x42, 0, 0,
            0, 0, 1, 0x68, 0xce,
            0, 0, 1, 0, 0,
        ];
        for_each_nal(&data, |n| {
            out.push(n.to_vec());
            false
        });
        assert_eq!(out, vec![vec![0x67, 0x42], vec![0x68, 0xce]]);
    }
}
