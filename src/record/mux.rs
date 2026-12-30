//! Escribe el clip a MP4 usando el muxer en Blood (`blippy_mp4_mux.dll`) cuando está disponible,
//! con fallback automático al Sink Writer de Media Foundation.
//! El video se copia tal cual (sin recodificar); el audio PCM se comprime a AAC.

use std::mem::ManuallyDrop;
use std::path::{Path, PathBuf};
use std::sync::OnceLock;

use anyhow::{bail, Result};
use windows::core::{GUID, HSTRING, Interface, PCSTR};
use windows::Win32::Media::MediaFoundation::*;
use windows::Win32::System::Com::{CoCreateInstance, CLSCTX_INPROC_SERVER};
use windows::Win32::System::LibraryLoader::{GetProcAddress, LoadLibraryW};

use super::audio::AudioBuf;
use super::qoa::{self, QoaSnapshot, QOA_CHUNK_FRAMES};
use super::ring::{self, PacketMeta};
use crate::mf::{self, frames_at, time_of, Mf, FRAME_BYTES};

/// Standard Media Foundation CLSID for the AAC encoder MFT (`CLSID_AACMFTEncoder`).
const CLSID_AAC_MFT_ENCODER: GUID = GUID::from_u128(0x93AF0C51_2275_45D2_A35B_F2BA21CAED00);

#[allow(clippy::too_many_arguments)]
type Mp4SizeFn = unsafe extern "C" fn(
    u32,
    u32,
    *const u8,
    usize,
    *const u8,
    usize,
    *const u8,
    usize,
    *const u64,
    usize,
    *const u64,
    usize,
    *const i64,
    usize,
    *const u8,
    usize,
    i64,
    *const u8,
    usize,
    *const u64,
    usize,
    *const u64,
    usize,
    u32,
    u16,
) -> i64;

#[allow(clippy::too_many_arguments)]
type Mp4WriteFn = unsafe extern "C" fn(
    u32,
    u32,
    *const u8,
    usize,
    *const u8,
    usize,
    *const u8,
    usize,
    *const u64,
    usize,
    *const u64,
    usize,
    *const i64,
    usize,
    *const u8,
    usize,
    i64,
    *const u8,
    usize,
    *const u64,
    usize,
    *const u64,
    usize,
    u32,
    u16,
    *mut u8,
    usize,
) -> i64;

type ThreadEnterFn = unsafe extern "C" fn() -> i32;
type ThreadLeaveFn = unsafe extern "C" fn();

#[derive(Clone, Copy)]
struct BloodMux {
    size: Mp4SizeFn,
    write: Mp4WriteFn,
    thread_enter: ThreadEnterFn,
    thread_leave: ThreadLeaveFn,
}

struct ThreadGuard {
    mux: &'static BloodMux,
    entered: bool,
}

impl ThreadGuard {
    fn enter(mux: &'static BloodMux) -> Self {
        let rc = unsafe { (mux.thread_enter)() };
        Self { mux, entered: rc == 0 }
    }
}

impl Drop for ThreadGuard {
    fn drop(&mut self) {
        if self.entered {
            unsafe { (self.mux.thread_leave)() };
        }
    }
}

#[cfg(has_embedded_blood_mux)]
const EMBEDDED_BLOOD_MUX_DLL: &[u8] = include_bytes!(concat!(env!("OUT_DIR"), "/blippy_mp4_mux.dll"));

#[cfg(has_embedded_blood_mux)]
fn fnv1a_64(bytes: &[u8]) -> u64 {
    let mut h: u64 = 0xcbf29ce484222325;
    for &b in bytes {
        h ^= b as u64;
        h = h.wrapping_mul(0x100000001b3);
    }
    h
}

#[cfg(has_embedded_blood_mux)]
fn extract_embedded_mux() -> Option<PathBuf> {
    let dir = crate::log::app_dir().join("bin");
    std::fs::create_dir_all(&dir).ok()?;
    let hash = fnv1a_64(EMBEDDED_BLOOD_MUX_DLL);
    let target = dir.join(format!("blippy_mp4_mux-{hash:016x}.dll"));
    if std::fs::metadata(&target).is_ok_and(|m| m.len() == EMBEDDED_BLOOD_MUX_DLL.len() as u64) {
        return Some(target);
    }
    let tmp = dir.join(format!("blippy_mp4_mux-{hash:016x}.{}.tmp", std::process::id()));
    std::fs::write(&tmp, EMBEDDED_BLOOD_MUX_DLL).ok()?;
    if std::fs::rename(&tmp, &target).is_err() {
        let _ = std::fs::remove_file(&tmp);
        if std::fs::metadata(&target).is_ok_and(|m| m.len() == EMBEDDED_BLOOD_MUX_DLL.len() as u64) {
            return Some(target);
        }
        return None;
    }
    Some(target)
}

static BLOOD_MUX: OnceLock<Option<BloodMux>> = OnceLock::new();

impl BloodMux {
    fn get() -> Option<&'static BloodMux> {
        BLOOD_MUX
            .get_or_init(|| {
                if let Some(side) = std::env::current_exe().ok().and_then(|e| e.parent().map(|p| p.join("blippy_mp4_mux.dll"))) {
                    if let Some(m) = unsafe { Self::load_from(&side) } {
                        return Some(m);
                    }
                }
                #[cfg(has_embedded_blood_mux)]
                if let Some(extracted) = extract_embedded_mux() {
                    return unsafe { Self::load_from(&extracted) };
                }
                None
            })
            .as_ref()
    }

    /// Loads `blippy_mp4_mux.dll` and leaves the module loaded for process lifetime.
    unsafe fn load_from(path: &Path) -> Option<BloodMux> {
        if !path.is_file() {
            return None;
        }
        let module = LoadLibraryW(&HSTRING::from(path.as_os_str())).ok()?;
        let size = GetProcAddress(module, PCSTR::from_raw(c"blippy_mp4_size".as_ptr() as *const u8))?;
        let write = GetProcAddress(module, PCSTR::from_raw(c"blippy_mp4_write".as_ptr() as *const u8))?;
        let thread_enter = GetProcAddress(module, PCSTR::from_raw(c"blood_thread_enter".as_ptr() as *const u8))?;
        let thread_leave = GetProcAddress(module, PCSTR::from_raw(c"blood_thread_leave".as_ptr() as *const u8))?;
        Some(BloodMux {
            size: std::mem::transmute::<unsafe extern "system" fn() -> isize, Mp4SizeFn>(size),
            write: std::mem::transmute::<unsafe extern "system" fn() -> isize, Mp4WriteFn>(write),
            thread_enter: std::mem::transmute::<unsafe extern "system" fn() -> isize, ThreadEnterFn>(thread_enter),
            thread_leave: std::mem::transmute::<unsafe extern "system" fn() -> isize, ThreadLeaveFn>(thread_leave),
        })
    }
}

#[inline]
fn slice_ptr<T>(s: &[T]) -> (*const T, usize) {
    if s.is_empty() {
        (std::ptr::null(), 0)
    } else {
        (s.as_ptr(), s.len())
    }
}

pub struct AacFrames {
    pub data: Vec<u8>,
    pub offsets: Vec<u64>,
    pub lengths: Vec<u64>,
}

/// RAII wrapper that shuts down the AAC MFT cleanly when streaming save finishes.
struct MftGuard(IMFTransform);

impl Drop for MftGuard {
    fn drop(&mut self) {
        unsafe {
            let _ = self.0.ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            let _ = self.0.ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
            if let Ok(sd) = self.0.cast::<IMFShutdown>() {
                let _ = sd.Shutdown();
            }
        }
    }
}

/// Streams a compressed `QoaSnapshot` straight through `CLSID_AAC_MFT_ENCODER` on the save thread
/// using fixed stack buffers (~8 KB) so saving a clip never expands 60 s of PCM into RAM.
fn encode_qoa_to_aac(snap: &QoaSnapshot) -> Result<AacFrames> {
    let Some(first) = snap.meta.first() else {
        return Ok(AacFrames { data: Vec::new(), offsets: Vec::new(), lengths: Vec::new() });
    };

    unsafe {
        const AAC_CHUNK: usize = 1024;
        const AAC_BYTES: usize = AAC_CHUNK * FRAME_BYTES;
        let mft: IMFTransform = CoCreateInstance(&CLSID_AAC_MFT_ENCODER, None, CLSCTX_INPROC_SERVER)?;
        let _guard = MftGuard(mft.clone());

        let in_type = mf::pcm_type()?;
        mft.SetInputType(0, &in_type, 0)?;

        let out_type = mf::aac_type()?;
        // Payload type 0 = raw AAC-LC frames (no ADTS header), matching MP4 esds/mdat.
        out_type.SetUINT32(&MF_MT_AAC_PAYLOAD_TYPE, 0)?;
        mft.SetOutputType(0, &out_type, 0)?;

        let info = mft.GetOutputStreamInfo(0)?;
        let provides = info.dwFlags
            & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES.0 as u32 | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES.0 as u32)
            != 0;
        let in_buf = MFCreateMemoryBuffer(AAC_BYTES as u32)?;
        let in_sample = MFCreateSample()?;
        in_sample.AddBuffer(&in_buf)?;
        let out_buf_size = info.cbSize.max(4096);
        let out_sample = if provides {
            None
        } else {
            let s = MFCreateSample()?;
            s.AddBuffer(&MFCreateMemoryBuffer(out_buf_size)?)?;
            Some(s)
        };

        let _ = mft.ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        let _ = mft.ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

        let mut frames = AacFrames { data: Vec::new(), offsets: Vec::new(), lengths: Vec::new() };
        let mut acc = [0i16; AAC_CHUNK * 2];
        let mut acc_frames = 0usize;
        let mut out_frame = 0i64;
        let mut decoded = [0i16; QOA_CHUNK_FRAMES * 2];

        let mut submit_acc = |pcm: &[i16; AAC_CHUNK * 2], start_frame: i64| -> Result<()> {
            let t = time_of(start_frame);
            let d = time_of(start_frame + AAC_CHUNK as i64) - t;
            let mut p = std::ptr::null_mut();
            in_buf.Lock(&mut p, None, None)?;
            std::ptr::copy_nonoverlapping(pcm.as_ptr() as *const u8, p, AAC_BYTES);
            in_buf.Unlock()?;
            in_buf.SetCurrentLength(AAC_BYTES as u32)?;
            in_sample.SetSampleTime(t)?;
            in_sample.SetSampleDuration(d)?;
            match mft.ProcessInput(0, &in_sample, 0) {
                Ok(()) => {}
                Err(e) if e.code() == MF_E_NOTACCEPTING => {
                    drain_aac_output_zero_alloc(&mft, provides, out_sample.as_ref(), &mut frames)?;
                    mft.ProcessInput(0, &in_sample, 0)?;
                }
                Err(e) => return Err(e.into()),
            }
            drain_aac_output_zero_alloc(&mft, provides, out_sample.as_ref(), &mut frames)
        };

        // Prepend leading silence if audio started mid-session after video `base`.
        let mut gap_frames = frames_at((first.pts - snap.from_pts).max(0)).max(0) as usize;
        while gap_frames > 0 {
            let take = gap_frames.min(AAC_CHUNK - acc_frames);
            acc[acc_frames * 2..(acc_frames + take) * 2].fill(0);
            acc_frames += take;
            gap_frames -= take;
            if acc_frames == AAC_CHUNK {
                submit_acc(&acc, out_frame)?;
                out_frame += AAC_CHUNK as i64;
                acc_frames = 0;
            }
        }

        // Stream each QOA chunk into the 1024-frame AAC accumulator.
        for m in &snap.meta {
            qoa::decode_stereo_chunk(snap.chunk_slice(m), &mut decoded);
            let mut src_off = 0usize;
            while src_off < QOA_CHUNK_FRAMES {
                let take = (QOA_CHUNK_FRAMES - src_off).min(AAC_CHUNK - acc_frames);
                acc[acc_frames * 2..(acc_frames + take) * 2]
                    .copy_from_slice(&decoded[src_off * 2..(src_off + take) * 2]);
                acc_frames += take;
                src_off += take;
                if acc_frames == AAC_CHUNK {
                    submit_acc(&acc, out_frame)?;
                    out_frame += AAC_CHUNK as i64;
                    acc_frames = 0;
                }
            }
        }

        if acc_frames > 0 {
            acc[acc_frames * 2..].fill(0);
            submit_acc(&acc, out_frame)?;
        }

        let _ = mft.ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        drain_aac_output_zero_alloc(&mft, provides, out_sample.as_ref(), &mut frames)?;

        if frames.offsets.is_empty() && !snap.meta.is_empty() {
            bail!("AAC encoder produced 0 frames for {} QOA chunks", snap.meta.len());
        }
        Ok(frames)
    }
}

unsafe fn drain_aac_output_zero_alloc(
    mft: &IMFTransform,
    provides: bool,
    out_sample: Option<&IMFSample>,
    frames: &mut AacFrames,
) -> Result<()> {
    loop {
        let own = if provides {
            None
        } else if let Some(s) = out_sample {
            let _ = s.DeleteAllItems();
            if let Ok(mb) = s.GetBufferByIndex(0) {
                let _ = mb.SetCurrentLength(0);
            }
            Some(s.clone())
        } else {
            None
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
            Ok(()) => {
                if let Some(s) = sample {
                    let b = if s.GetBufferCount().unwrap_or(0) == 1 {
                        s.GetBufferByIndex(0)?
                    } else {
                        s.ConvertToContiguousBuffer()?
                    };
                    let mut p = std::ptr::null_mut();
                    let mut len = 0u32;
                    b.Lock(&mut p, None, Some(&mut len))?;
                    if len > 0 && !p.is_null() {
                        frames.offsets.push(frames.data.len() as u64);
                        frames.lengths.push(len as u64);
                        frames.data.extend_from_slice(std::slice::from_raw_parts(p, len as usize));
                    }
                    let _ = b.Unlock();
                }
            }
            Err(e) if e.code() == MF_E_TRANSFORM_NEED_MORE_INPUT => break,
            Err(e) => return Err(e.into()),
        }
    }
    Ok(())
}

enum BloodAttempt {
    Written(&'static str),
    Fallback(String),
}

/// Canales de audio ya recortados al tramo del clip, listos para mezclar en el hilo de escritura.
pub struct AudioMix {
    pub game: Option<(AudioBuf, f32)>,
    pub mic: Option<(AudioBuf, f32)>,
    pub desktop: Option<(AudioBuf, f32)>,
    pub from: i64,
    pub to: i64,
    /// Ventanas (100 ns) donde sonó el aviso de "clip guardado": se silencian en el canal escritorio.
    pub masks: Vec<(i64, i64)>,
}

pub struct Job {
    pub path: PathBuf,
    pub video_type: Vec<u8>,
    pub video_data: Vec<u8>,
    pub video_meta: Vec<PacketMeta>,
    pub base: i64,
    pub frame_dur: i64,
    /// Audio QOA comprimido en Rust puro (se decodifica y pasa a AAC en streaming al guardar).
    pub qoa_audio: Option<QoaSnapshot>,
    /// Fallback PCM cuando el ring QOA no está activo.
    pub audio: Option<AudioMix>,
}

/// Mezcla juego, micrófono y escritorio con sus volúmenes (el aviso de guardado se silencia en escritorio).
/// Corre en el hilo de escritura para no frenar la captura ni asignar el PCM completo en `blippy-rec`.
pub fn mix_audio(spec: &AudioMix) -> Vec<i16> {
    const CHUNK: usize = 4096; // frames por tramo
    let from = spec.from;
    let n = (spec.to - from).max(0) as usize;
    // Partes del canal escritorio donde no sonó el aviso de guardado (los avisos ya están en orden).
    let mut desktop = Vec::new();
    if spec.desktop.is_some() {
        let frame = |t: i64| ((frames_at(t) - from).max(0) as usize).min(n);
        let mut at = 0;
        for (a, b) in spec.masks.iter().map(|&(a, b)| (frame(a), frame(b))).chain([(n, n)]) {
            if a > at {
                desktop.push((at, a));
            }
            at = at.max(b);
        }
    }

    let mut out = Vec::with_capacity(n * 2);
    let mut buf = [0f32; CHUNK * 2];
    for c0 in (0..n).step_by(CHUNK) {
        let c1 = (c0 + CHUNK).min(n);
        let mix = &mut buf[..(c1 - c0) * 2];
        mix.fill(0.0);
        let f = from + c0 as i64;
        if let Some((game, gain)) = &spec.game {
            game.mix_into(mix, f, *gain);
        }
        if let Some((mic, gain)) = &spec.mic {
            mic.mix_into(mix, f, *gain);
        }
        if let Some((desk, gain)) = &spec.desktop {
            for &(a, b) in &desktop {
                let (a, b) = (a.max(c0), b.min(c1));
                if a < b {
                    desk.mix_into(&mut mix[(a - c0) * 2..(b - c0) * 2], from + a as i64, *gain);
                }
            }
        }
        out.extend(mix.iter().map(|x| x.clamp(i16::MIN as f32, i16::MAX as f32) as i16));
    }
    out
}

pub fn write(job: Job) -> Result<PathBuf> {
    let pre_aac: Option<AacFrames> = if let Some(ref qoa) = job.qoa_audio {
        let mf = Mf::init();
        let res = encode_qoa_to_aac(qoa);
        drop(mf);
        match res {
            Ok(frames) if !frames.offsets.is_empty() => Some(frames),
            Ok(_) => None,
            Err(e) => {
                crate::log::log(&format!("mux: error al decodificar QOA -> AAC ({e})"));
                None
            }
        }
    } else {
        None
    };
    let audio = if job.qoa_audio.is_none() {
        job.audio.as_ref().map(mix_audio)
    } else {
        None
    };
    let r = match try_write_blood(&job, pre_aac.as_ref(), audio.as_deref()) {
        Ok(BloodAttempt::Written(mode)) => {
            crate::log::log(&format!("mux: blood mp4_mux ({mode})"));
            Ok(())
        }
        Ok(BloodAttempt::Fallback(reason)) => {
            crate::log::log(&format!("mux: IMFSinkWriter fallback ({reason})"));
            let mf = Mf::init();
            let r = write_inner(&job, pre_aac.as_ref(), audio.as_deref());
            drop(mf);
            r
        }
        Err(e) => Err(e),
    };
    if r.is_err() {
        let _ = std::fs::remove_file(&job.path);
    } else {
        // Forma de onda y fotogramas clave listos para el editor (así abre el clip al instante).
        let wave = audio.as_deref().map(crate::clipcache::wave_from_pcm).unwrap_or_default();
        let kf: Vec<i64> = job.video_meta.iter().filter(|p| p.key).map(|p| p.pts - job.base).collect();
        crate::clipcache::save(&job.path, &wave, &kf);
    }
    r.map(|_| job.path)
}

fn try_write_blood(job: &Job, pre_aac: Option<&AacFrames>, audio: Option<&[i16]>) -> Result<BloodAttempt> {
    let Some(mux) = BloodMux::get() else {
        return Ok(BloodAttempt::Fallback("blippy_mp4_mux.dll unavailable".into()));
    };
    if job.video_meta.is_empty() {
        return Ok(BloodAttempt::Fallback("no video packets".into()));
    }
    let Some((sps, pps)) = extract_sps_pps(&job.video_data, &job.video_meta) else {
        return Ok(BloodAttempt::Fallback("SPS/PPS not found in video packets".into()));
    };
    let Some((width, height)) = parse_sps_dimensions(&sps) else {
        return Ok(BloodAttempt::Fallback("failed to parse SPS dimensions".into()));
    };

    let owned_aac;
    let aac: Option<&AacFrames> = if let Some(pre) = pre_aac.filter(|a| !a.offsets.is_empty()) {
        Some(pre)
    } else if let Some(pcm) = audio.filter(|a| a.len() >= 2) {
        let mf = Mf::init();
        let encoded = encode_aac_frames(pcm);
        drop(mf);
        match encoded {
            Ok(frames) => {
                owned_aac = frames;
                Some(&owned_aac)
            }
            Err(e) => {
                return Ok(BloodAttempt::Fallback(format!("AAC encode failed: {e}")));
            }
        }
    } else {
        None
    };

    // Zero extra copy of the video stream: feed `job.video_data` directly using metadata offsets!
    let mut v_offsets = Vec::with_capacity(job.video_meta.len());
    let mut v_lengths = Vec::with_capacity(job.video_meta.len());
    let mut v_pts = Vec::with_capacity(job.video_meta.len());
    let mut v_flags = Vec::with_capacity(job.video_meta.len());
    for p in &job.video_meta {
        v_offsets.push(p.offset as u64);
        v_lengths.push(p.len as u64);
        v_pts.push(p.pts - job.base);
        v_flags.push(u8::from(p.key));
    }

    let (a_data, a_offsets, a_lengths, sample_rate, channels) = if let Some(a) = aac {
        (a.data.as_slice(), a.offsets.as_slice(), a.lengths.as_slice(), mf::RATE as u32, 2u16)
    } else {
        (&[][..], &[][..], &[][..], 0u32, 0u16)
    };
    let last_dur = job.frame_dur.max(1);

    let (sps_ptr, sps_len) = slice_ptr(&sps);
    let (pps_ptr, pps_len) = slice_ptr(&pps);
    let (vd_ptr, vd_len) = slice_ptr(&job.video_data);
    let (vo_ptr, vo_len) = slice_ptr(&v_offsets);
    let (vl_ptr, vl_len) = slice_ptr(&v_lengths);
    let (vp_ptr, vp_len) = slice_ptr(&v_pts);
    let (vf_ptr, vf_len) = slice_ptr(&v_flags);
    let (ad_ptr, ad_len) = slice_ptr(a_data);
    let (ao_ptr, ao_len) = slice_ptr(a_offsets);
    let (al_ptr, al_len) = slice_ptr(a_lengths);

    let _guard = ThreadGuard::enter(mux);
    let sz = unsafe {
        (mux.size)(
            width, height, sps_ptr, sps_len, pps_ptr, pps_len, vd_ptr, vd_len, vo_ptr, vo_len, vl_ptr, vl_len,
            vp_ptr, vp_len, vf_ptr, vf_len, last_dur, ad_ptr, ad_len, ao_ptr, ao_len, al_ptr, al_len, sample_rate,
            channels,
        )
    };
    if sz <= 0 {
        return Ok(BloodAttempt::Fallback(format!("blippy_mp4_size returned {sz}")));
    }
    let mut mp4 = vec![0u8; sz as usize];
    let written = unsafe {
        (mux.write)(
            width,
            height,
            sps_ptr,
            sps_len,
            pps_ptr,
            pps_len,
            vd_ptr,
            vd_len,
            vo_ptr,
            vo_len,
            vl_ptr,
            vl_len,
            vp_ptr,
            vp_len,
            vf_ptr,
            vf_len,
            last_dur,
            ad_ptr,
            ad_len,
            ao_ptr,
            ao_len,
            al_ptr,
            al_len,
            sample_rate,
            channels,
            mp4.as_mut_ptr(),
            mp4.len(),
        )
    };
    if written != sz {
        return Ok(BloodAttempt::Fallback(format!("blippy_mp4_write returned {written}, expected {sz}")));
    }

    if let Some(dir) = job.path.parent() {
        std::fs::create_dir_all(dir)?;
    }
    std::fs::write(&job.path, &mp4)?;
    Ok(BloodAttempt::Written(if aac.is_some() { "video+aac" } else { "video-only" }))
}

fn find_start_code(data: &[u8], from: usize) -> Option<(usize, usize)> {
    let mut i = from;
    while i + 3 <= data.len() {
        let b2 = data[i + 2];
        if b2 > 1 {
            i += 3;
        } else if b2 == 0 {
            i += 1;
        } else if data[i] == 0 && data[i + 1] == 0 {
            if i > from && data[i - 1] == 0 {
                return Some((i - 1, 4));
            }
            return Some((i, 3));
        } else {
            i += 3;
        }
    }
    None
}

fn extract_sps_pps(video_data: &[u8], meta: &[PacketMeta]) -> Option<(Vec<u8>, Vec<u8>)> {
    let mut sps: Option<Vec<u8>> = None;
    let mut pps: Option<Vec<u8>> = None;
    for p in meta.iter().filter(|p| p.key).chain(meta.iter().take(8)) {
        let data = ring::slice(video_data, p);
        let mut pos = 0;
        while let Some((sc, sc_len)) = find_start_code(data, pos) {
            let nal_start = sc + sc_len;
            let raw_end = find_start_code(data, nal_start).map_or(data.len(), |(next, _)| next);
            let mut nal_end = raw_end;
            while nal_end > nal_start && data[nal_end - 1] == 0 {
                nal_end -= 1;
            }
            if nal_end > nal_start {
                let nal = &data[nal_start..nal_end];
                match nal[0] & 0x1F {
                    7 if sps.is_none() && nal.len() >= 4 => sps = Some(nal.to_vec()),
                    8 if pps.is_none() => pps = Some(nal.to_vec()),
                    _ => {}
                }
                if let (Some(s), Some(p)) = (&sps, &pps) {
                    return Some((s.clone(), p.clone()));
                }
            }
            pos = raw_end;
        }
    }
    None
}

struct BitReader<'a> {
    data: &'a [u8],
    bit_pos: usize,
}

impl<'a> BitReader<'a> {
    fn new(data: &'a [u8]) -> Self {
        Self { data, bit_pos: 0 }
    }

    fn read_bit(&mut self) -> Option<u32> {
        let byte_idx = self.bit_pos / 8;
        let bit_idx = 7 - (self.bit_pos % 8);
        let b = *self.data.get(byte_idx)?;
        self.bit_pos += 1;
        Some(((b >> bit_idx) & 1) as u32)
    }

    fn read_bits(&mut self, n: usize) -> Option<u32> {
        if n > 32 {
            return None;
        }
        let mut v = 0u32;
        for _ in 0..n {
            v = (v << 1) | self.read_bit()?;
        }
        Some(v)
    }

    fn read_ue(&mut self) -> Option<u32> {
        let mut zeros = 0usize;
        while self.read_bit()? == 0 {
            zeros += 1;
            if zeros >= 32 {
                return None;
            }
        }
        if zeros == 0 {
            return Some(0);
        }
        let suffix = self.read_bits(zeros)?;
        ((1u32).checked_shl(zeros as u32)?.checked_sub(1))?.checked_add(suffix)
    }

    fn read_se(&mut self) -> Option<i32> {
        let k = self.read_ue()?;
        let mag = k.div_ceil(2) as i32;
        Some(if k & 1 == 1 { mag } else { -mag })
    }
}

fn parse_sps_dimensions(sps: &[u8]) -> Option<(u32, u32)> {
    if sps.len() < 4 || (sps[0] & 0x1F) != 7 {
        return None;
    }
    // Strip H.264 emulation prevention bytes (00 00 03 -> 00 00).
    let mut rbsp = Vec::with_capacity(sps.len());
    let mut zeros = 0usize;
    for &b in &sps[1..] {
        if zeros >= 2 && b == 3 {
            zeros = 0;
            continue;
        }
        rbsp.push(b);
        zeros = if b == 0 { zeros + 1 } else { 0 };
    }

    let mut br = BitReader::new(&rbsp);
    let profile_idc = br.read_bits(8)?;
    let _constraints_and_reserved = br.read_bits(8)?;
    let _level_idc = br.read_bits(8)?;
    let _sps_id = br.read_ue()?;

    let mut chroma_format_idc = 1u32;
    let mut separate_colour_plane_flag = 0u32;
    if matches!(profile_idc, 100 | 110 | 122 | 244 | 44 | 83 | 86 | 118 | 128 | 138 | 139 | 134 | 135) {
        chroma_format_idc = br.read_ue()?;
        if chroma_format_idc == 3 {
            separate_colour_plane_flag = br.read_bit()?;
        }
        let _bit_depth_luma = br.read_ue()?;
        let _bit_depth_chroma = br.read_ue()?;
        let _qpprime = br.read_bit()?;
        if br.read_bit()? != 0 {
            let count = if chroma_format_idc != 3 { 8 } else { 12 };
            for i in 0..count {
                if br.read_bit()? != 0 {
                    let size = if i < 6 { 16 } else { 64 };
                    let mut last_scale = 8i32;
                    let mut next_scale = 8i32;
                    for _ in 0..size {
                        if next_scale != 0 {
                            let delta = br.read_se()?;
                            next_scale = (last_scale + delta + 256) % 256;
                        }
                        if next_scale != 0 {
                            last_scale = next_scale;
                        }
                    }
                }
            }
        }
    }

    let _log2_max_frame_num = br.read_ue()?;
    let pic_order_cnt_type = br.read_ue()?;
    if pic_order_cnt_type == 0 {
        let _log2_max_poc_lsb = br.read_ue()?;
    } else if pic_order_cnt_type == 1 {
        let _delta_pic_order_always_zero = br.read_bit()?;
        let _offset_non_ref = br.read_se()?;
        let _offset_top_to_bottom = br.read_se()?;
        let n = br.read_ue()?;
        for _ in 0..n {
            let _ = br.read_se()?;
        }
    }
    let _max_num_ref_frames = br.read_ue()?;
    let _gaps_allowed = br.read_bit()?;
    let pic_width_in_mbs_minus1 = br.read_ue()?;
    let pic_height_in_map_units_minus1 = br.read_ue()?;
    let frame_mbs_only_flag = br.read_bit()?;
    if frame_mbs_only_flag == 0 {
        let _mb_adaptive = br.read_bit()?;
    }
    let _direct_8x8 = br.read_bit()?;

    let (crop_left, crop_right, crop_top, crop_bottom) = if br.read_bit()? != 0 {
        (br.read_ue()?, br.read_ue()?, br.read_ue()?, br.read_ue()?)
    } else {
        (0, 0, 0, 0)
    };

    let chroma_array_type = if separate_colour_plane_flag != 0 { 0 } else { chroma_format_idc };
    let (sub_width_c, sub_height_c) = match chroma_array_type {
        1 => (2u32, 2u32),
        2 => (2u32, 1u32),
        _ => (1u32, 1u32),
    };
    let crop_unit_x = if chroma_array_type == 0 { 1 } else { sub_width_c };
    let crop_unit_y = if chroma_array_type == 0 {
        2 - frame_mbs_only_flag
    } else {
        sub_height_c.checked_mul(2 - frame_mbs_only_flag)?
    };

    let coded_w = pic_width_in_mbs_minus1.checked_add(1)?.checked_mul(16)?;
    let coded_h = (2 - frame_mbs_only_flag)
        .checked_mul(pic_height_in_map_units_minus1.checked_add(1)?)?
        .checked_mul(16)?;
    let crop_x = crop_left.checked_add(crop_right)?.checked_mul(crop_unit_x)?;
    let crop_y = crop_top.checked_add(crop_bottom)?.checked_mul(crop_unit_y)?;
    let width = coded_w.checked_sub(crop_x)?;
    let height = coded_h.checked_sub(crop_y)?;
    (width > 0 && height > 0 && width <= 16384 && height <= 16384).then_some((width, height))
}

fn encode_aac_frames(pcm: &[i16]) -> Result<AacFrames> {
    unsafe {
        let mft: IMFTransform = CoCreateInstance(&CLSID_AAC_MFT_ENCODER, None, CLSCTX_INPROC_SERVER)?;
        let in_type = mf::pcm_type()?;
        mft.SetInputType(0, &in_type, 0)?;

        let out_type = mf::aac_type()?;
        // Payload type 0 = raw AAC-LC frames (no ADTS header), matching MP4 esds/mdat.
        out_type.SetUINT32(&MF_MT_AAC_PAYLOAD_TYPE, 0)?;
        mft.SetOutputType(0, &out_type, 0)?;

        let info = mft.GetOutputStreamInfo(0)?;
        let provides = info.dwFlags
            & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES.0 as u32 | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES.0 as u32)
            != 0;
        let out_buf_size = info.cbSize.max(4096);
        let out_sample = if provides {
            None
        } else {
            let s = MFCreateSample()?;
            s.AddBuffer(&MFCreateMemoryBuffer(out_buf_size)?)?;
            Some(s)
        };

        let _ = mft.ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        let _ = mft.ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

        let mut frames = AacFrames { data: Vec::new(), offsets: Vec::new(), lengths: Vec::new() };
        const CHUNK_FRAMES: usize = 1024;
        let total_af = pcm.len() / 2;
        let mut ai = 0usize;
        while ai < total_af {
            let count = CHUNK_FRAMES.min(total_af - ai);
            let bytes = std::slice::from_raw_parts(pcm[ai * 2..].as_ptr() as *const u8, count * FRAME_BYTES);
            let t = time_of(ai as i64);
            let d = time_of((ai + count) as i64) - t;
            let sample = mf::sample(bytes, t, d)?;
            match mft.ProcessInput(0, &sample, 0) {
                Ok(()) => {}
                Err(e) if e.code() == MF_E_NOTACCEPTING => {
                    drain_aac_output(&mft, provides, out_sample.as_ref(), &mut frames)?;
                    mft.ProcessInput(0, &sample, 0)?;
                }
                Err(e) => return Err(e.into()),
            }
            drain_aac_output(&mft, provides, out_sample.as_ref(), &mut frames)?;
            ai += count;
        }

        let _ = mft.ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        drain_aac_output(&mft, provides, out_sample.as_ref(), &mut frames)?;

        if frames.offsets.is_empty() && total_af > 0 {
            bail!("AAC encoder produced 0 frames for {total_af} PCM frames");
        }
        Ok(frames)
    }
}

unsafe fn drain_aac_output(
    mft: &IMFTransform,
    provides: bool,
    out_sample: Option<&IMFSample>,
    frames: &mut AacFrames,
) -> Result<()> {
    loop {
        let own = if provides {
            None
        } else if let Some(s) = out_sample {
            let _ = s.DeleteAllItems();
            if let Ok(mb) = s.GetBufferByIndex(0) {
                let _ = mb.SetCurrentLength(0);
            }
            Some(s.clone())
        } else {
            None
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
            Ok(()) => {
                if let Some(s) = sample {
                    let bytes = mf::sample_bytes(&s)?;
                    if !bytes.is_empty() {
                        frames.offsets.push(frames.data.len() as u64);
                        frames.lengths.push(bytes.len() as u64);
                        frames.data.extend_from_slice(&bytes);
                    }
                }
            }
            Err(e) if e.code() == MF_E_TRANSFORM_NEED_MORE_INPUT => break,
            Err(e) => return Err(e.into()),
        }
    }
    Ok(())
}

fn write_inner(job: &Job, pre_aac: Option<&AacFrames>, audio: Option<&[i16]>) -> Result<()> {
    if let Some(dir) = job.path.parent() {
        std::fs::create_dir_all(dir)?;
    }
    unsafe {
        let vtype = MFCreateMediaType()?;
        MFInitAttributesFromBlob(&vtype, &job.video_type)?;

        let mut attrs = None;
        MFCreateAttributes(&mut attrs, 2)?;
        let attrs = attrs.unwrap();
        attrs.SetGUID(&MF_TRANSCODE_CONTAINERTYPE, &MFTranscodeContainerType_MPEG4)?;
        attrs.SetUINT32(&MF_SINK_WRITER_DISABLE_THROTTLING, 1)?;

        let url = HSTRING::from(job.path.as_os_str());
        let writer = MFCreateSinkWriterFromURL(&url, None, &attrs)?;
        let vs = writer.AddStream(&vtype)?;
        writer.SetInputMediaType(vs, &vtype, None)?;

        let pre_aac = pre_aac.filter(|_| audio.is_none()).filter(|a| !a.offsets.is_empty());
        let a_stream = if audio.is_some() {
            let s = writer.AddStream(&mf::aac_type()?)?;
            writer.SetInputMediaType(s, &mf::pcm_type()?, None)?;
            Some(s)
        } else if pre_aac.is_some() {
            let aac_t = mf::aac_type()?;
            aac_t.SetUINT32(&MF_MT_AAC_PAYLOAD_TYPE, 0)?;
            let s = writer.AddStream(&aac_t)?;
            writer.SetInputMediaType(s, &aac_t, None)?;
            Some(s)
        } else {
            None
        };

        writer.BeginWriting()?;

        const CHUNK: usize = 1024; // frames de audio por muestra
        let audio = audio.unwrap_or(&[]);
        let total_af = audio.len() / 2;
        let total_pre = pre_aac.map_or(0, |a| a.offsets.len());
        let n = job.video_meta.len();
        let (mut vi, mut ai, mut aaci) = (0usize, 0usize, 0usize);
        loop {
            let vt = (vi < n).then(|| job.video_meta[vi].pts - job.base);
            let at = if let Some(s) = a_stream {
                let _ = s;
                if pre_aac.is_some() {
                    (aaci < total_pre).then(|| time_of(aaci as i64 * CHUNK as i64))
                } else {
                    (ai < total_af).then(|| time_of(ai as i64))
                }
            } else {
                None
            };
            let write_audio = match (vt, at) {
                (None, None) => break,
                (Some(v), Some(a)) => a < v,
                (None, Some(_)) => true,
                (Some(_), None) => false,
            };
            if write_audio {
                if let Some(pre) = pre_aac {
                    let off = pre.offsets[aaci] as usize;
                    let len = pre.lengths[aaci] as usize;
                    let bytes = &pre.data[off..off + len];
                    let t = time_of(aaci as i64 * CHUNK as i64);
                    let d = time_of((aaci as i64 + 1) * CHUNK as i64) - t;
                    writer.WriteSample(a_stream.unwrap(), &mf::sample(bytes, t, d)?)?;
                    aaci += 1;
                } else {
                    let frames = CHUNK.min(total_af - ai);
                    let bytes = std::slice::from_raw_parts(audio[ai * 2..].as_ptr() as *const u8, frames * FRAME_BYTES);
                    let t = time_of(ai as i64);
                    let d = time_of((ai + frames) as i64) - t;
                    writer.WriteSample(a_stream.unwrap(), &mf::sample(bytes, t, d)?)?;
                    ai += frames;
                }
            } else {
                let p = &job.video_meta[vi];
                let t = p.pts - job.base;
                let d = if vi + 1 < n { job.video_meta[vi + 1].pts - p.pts } else { job.frame_dur };
                let s = mf::sample(ring::slice(&job.video_data, p), t, d.max(1))?;
                if p.key {
                    s.SetUINT32(&MFSampleExtension_CleanPoint, 1)?;
                }
                writer.WriteSample(vs, &s)?;
                vi += 1;
            }
        }
        writer.Finalize()?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::{mix_audio, AudioMix};
    use crate::record::audio::AudioBuf;

    fn buf_from_pairs(start: i64, pairs: &[(i16, i16)]) -> AudioBuf {
        let mut data = std::collections::VecDeque::with_capacity(pairs.len() * 2);
        for &(l, r) in pairs {
            data.push_back(l);
            data.push_back(r);
        }
        AudioBuf { start, data }
    }

    #[test]
    fn mix_audio_combines_channels_applies_masks_and_clamps() {
        let game = buf_from_pairs(
            0,
            &[
                (1000, -2000),   // 0..3: normal
                (1000, -2000),
                (1000, -2000),
                (1000, -2000),   // 3..6: desktop masked
                (1000, -2000),
                (1000, -2000),
                (30000, 30000),  // 6..9: high values scaled below saturation
                (30000, 30000),
                (30000, 30000),
                (-30000, -30000), // 9..12: negative values scaled below saturation
                (-30000, -30000),
                (-30000, -30000),
            ],
        );
        let mic = buf_from_pairs(
            0,
            &[
                (200, 300),
                (200, 300),
                (200, 300),
                (200, 300),
                (200, 300),
                (200, 300),
                (10000, 10000),
                (10000, 10000),
                (10000, 10000),
                (-10000, -10000),
                (-10000, -10000),
                (-10000, -10000),
            ],
        );
        let desktop = buf_from_pairs(
            0,
            &[
                (4000, -1000),
                (4000, -1000),
                (4000, -1000),
                (4000, -1000),
                (4000, -1000),
                (4000, -1000),
                (20000, 20000),
                (20000, 20000),
                (20000, 20000),
                (-20000, -20000),
                (-20000, -20000),
                (-20000, -20000),
            ],
        );
        // 625 * 48_000 / 10_000_000 == 3; 1250 * 48_000 / 10_000_000 == 6 (exact).
        let mix = AudioMix {
            game: Some((game, 0.5)),
            mic: Some((mic, 1.0)),
            desktop: Some((desktop, 0.25)),
            from: 0,
            to: 12,
            masks: vec![(625, 1250)],
        };
        let out = mix_audio(&mix);
        let mut expected = Vec::with_capacity(24);
        for _ in 0..3 {
            // game*0.5 + mic*1.0 + desktop*0.25 = (500+200+1000, -1000+300-250)
            expected.extend([1700, -950]);
        }
        for _ in 3..6 {
            // desktop muted: (500+200, -1000+300)
            expected.extend([700, -700]);
        }
        for _ in 6..9 {
            // 30000*0.5 + 10000*1.0 + 20000*0.25 = 30000
            expected.extend([30000, 30000]);
        }
        for _ in 9..12 {
            expected.extend([-30000, -30000]);
        }
        assert_eq!(out, expected);

        // Verify hard clamping when mixed sum exceeds i16 bounds.
        let hi_game = buf_from_pairs(0, &[(30000, -30000), (20000, -20000)]);
        let hi_mic = buf_from_pairs(0, &[(10000, -10000), (15000, -15000)]);
        let hi_desk = buf_from_pairs(0, &[(5000, -5000), (5000, -5000)]);
        let clamped = mix_audio(&AudioMix {
            game: Some((hi_game, 1.0)),
            mic: Some((hi_mic, 1.0)),
            desktop: Some((hi_desk, 1.0)),
            from: 0,
            to: 2,
            masks: Vec::new(),
        });
        assert_eq!(clamped, vec![i16::MAX, i16::MIN, i16::MAX, i16::MIN]);
    }

    #[test]
    fn mix_audio_respects_snapshot_and_partial_mask() {
        let game = buf_from_pairs(0, &[(1000, 2000); 12]);
        let desktop = buf_from_pairs(0, &[(4000, 8000); 12]);
        let game_snap = game.snapshot(3, 9);
        let desk_snap = desktop.snapshot(3, 9);
        assert_eq!(game_snap.start, 3);
        assert_eq!(game_snap.end(), 9);
        // Mask (0, 1250) covers frames 0..6, overlapping [3, 9) at [3, 6).
        let out = mix_audio(&AudioMix {
            game: Some((game_snap, 1.0)),
            mic: None,
            desktop: Some((desk_snap, 0.5)),
            from: 3,
            to: 9,
            masks: vec![(0, 1250)],
        });
        let mut expected = Vec::with_capacity(12);
        for _ in 0..3 {
            expected.extend([1000, 2000]);
        }
        for _ in 3..6 {
            expected.extend([3000, 6000]);
        }
        assert_eq!(out, expected);
    }

    #[test]
    fn blood_mp4_mux_produces_valid_boxes() {
        use super::{slice_ptr, BloodMux, ThreadGuard};
        use std::path::PathBuf;

        let dll_path = option_env!("BLIPPY_MP4_MUX_DLL")
            .map(PathBuf::from)
            .filter(|p| p.is_file())
            .or_else(|| {
                std::env::current_exe()
                    .ok()
                    .and_then(|exe| exe.parent().map(|dir| dir.join("blippy_mp4_mux.dll")))
                    .filter(|p| p.is_file())
            })
            .expect("blippy_mp4_mux.dll not found for test");

        // SAFETY: `dll_path` points to the Blood cdylib built by `build.rs`.
        let mux = Box::leak(Box::new(unsafe { BloodMux::load_from(&dll_path) }.expect("failed to load blippy_mp4_mux.dll")));
        let _guard = ThreadGuard::enter(mux);

        let sps: [u8; 6] = [0x67, 0x64, 0x00, 0x28, 0xAC, 0xD9];
        let pps: [u8; 4] = [0x68, 0xCE, 0x38, 0x80];
        let v_data: [u8; 7] = [0, 0, 0, 1, 0x65, 0x88, 0x84];
        let v_offsets: [u64; 1] = [0];
        let v_lengths: [u64; 1] = [7];
        let v_pts: [i64; 1] = [0];
        let v_flags: [u8; 1] = [1];
        let empty_u8: [u8; 0] = [];
        let empty_u64: [u64; 0] = [];

        let (sps_p, sps_l) = slice_ptr(&sps);
        let (pps_p, pps_l) = slice_ptr(&pps);
        let (vd_p, vd_l) = slice_ptr(&v_data);
        let (vo_p, vo_l) = slice_ptr(&v_offsets);
        let (vl_p, vl_l) = slice_ptr(&v_lengths);
        let (vp_p, vp_l) = slice_ptr(&v_pts);
        let (vf_p, vf_l) = slice_ptr(&v_flags);
        let (ad_p, ad_l) = slice_ptr(&empty_u8);
        let (ao_p, ao_l) = slice_ptr(&empty_u64);
        let (al_p, al_l) = slice_ptr(&empty_u64);

        let sz = unsafe {
            (mux.size)(
                1920, 1080, sps_p, sps_l, pps_p, pps_l, vd_p, vd_l, vo_p, vo_l, vl_p, vl_l, vp_p, vp_l, vf_p, vf_l,
                166_667, ad_p, ad_l, ao_p, ao_l, al_p, al_l, 0, 0,
            )
        };
        assert!(sz > 0, "expected positive MP4 size, got {sz}");

        let mut mp4 = vec![0u8; sz as usize];
        let written = unsafe {
            (mux.write)(
                1920,
                1080,
                sps_p,
                sps_l,
                pps_p,
                pps_l,
                vd_p,
                vd_l,
                vo_p,
                vo_l,
                vl_p,
                vl_l,
                vp_p,
                vp_l,
                vf_p,
                vf_l,
                166_667,
                ad_p,
                ad_l,
                ao_p,
                ao_l,
                al_p,
                al_l,
                0,
                0,
                mp4.as_mut_ptr(),
                mp4.len(),
            )
        };
        assert_eq!(written, sz, "written byte count mismatch");

        for box_name in [b"ftyp", b"mdat", b"moov", b"avc1", b"avcC", b"stts", b"stss", b"stsz", b"stco"] {
            assert!(
                mp4.windows(4).any(|w| w == box_name),
                "missing MP4 box {}",
                std::str::from_utf8(box_name).unwrap()
            );
        }
    }

    #[test]
    fn qoa_snapshot_streams_to_valid_aac_frames() {
        use super::{encode_qoa_to_aac, Mf};
        use crate::record::qoa::{QoaRing, QOA_CHUNK_FRAMES};

        let mut qoa = QoaRing::new();
        let mut tone = [0i16; QOA_CHUNK_FRAMES * 2];
        for i in 0..QOA_CHUNK_FRAMES {
            let v = if (i / 16) % 2 == 0 { 4000i16 } else { -4000i16 };
            tone[i * 2] = v;
            tone[i * 2 + 1] = -v;
        }
        // Start audio 200 ms after video `base` to verify mid-session silence gap padding.
        let start = crate::mf::frames_at(2_000_000);
        let mut frame = start;
        for _ in 0..6 {
            qoa.push_chunk(frame, &tone);
            frame += QOA_CHUNK_FRAMES as i64;
        }
        for _ in 0..6 {
            qoa.push_silence(frame);
            frame += QOA_CHUNK_FRAMES as i64;
        }
        let snap = qoa.snapshot_from(0);
        let _mf = Mf::init();
        let aac = encode_qoa_to_aac(&snap).expect("encode_qoa_to_aac failed");
        assert!(aac.offsets.len() >= 18, "expected >=18 AAC frames incl. gap pad, got {}", aac.offsets.len());
        assert_eq!(aac.offsets.len(), aac.lengths.len());
        assert!(aac.lengths.iter().all(|&l| l > 0));
    }
}
