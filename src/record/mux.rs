//! Escribe el clip a MP4 con el Sink Writer de Media Foundation.
//! El video se copia tal cual (sin recodificar); el audio PCM se comprime a AAC.

use std::path::PathBuf;

use anyhow::Result;
use windows::core::HSTRING;
use windows::Win32::Media::MediaFoundation::*;

use super::audio::AudioBuf;
use super::encoder::Packet;
use crate::mf::{self, frames_at, time_of, Mf, FRAME_BYTES};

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
    pub packets: Vec<Packet>,
    pub base: i64,
    pub frame_dur: i64,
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
    let audio = job.audio.as_ref().map(mix_audio);
    let mf = Mf::init();
    let r = write_inner(&job, audio.as_deref());
    drop(mf);
    if r.is_err() {
        let _ = std::fs::remove_file(&job.path);
    } else {
        // Forma de onda y fotogramas clave listos para el editor (así abre el clip al instante).
        let wave = audio.as_deref().map(crate::clipcache::wave_from_pcm).unwrap_or_default();
        let kf: Vec<i64> = job.packets.iter().filter(|p| p.key).map(|p| p.pts - job.base).collect();
        crate::clipcache::save(&job.path, &wave, &kf);
    }
    r.map(|_| job.path)
}

fn write_inner(job: &Job, audio: Option<&[i16]>) -> Result<()> {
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

        let a_stream = if audio.is_some() {
            let s = writer.AddStream(&mf::aac_type()?)?;
            writer.SetInputMediaType(s, &mf::pcm_type()?, None)?;
            Some(s)
        } else {
            None
        };

        writer.BeginWriting()?;

        const CHUNK: usize = 1024; // frames de audio por muestra
        let audio = audio.unwrap_or(&[]);
        let total_af = audio.len() / 2;
        let n = job.packets.len();
        let (mut vi, mut ai) = (0usize, 0usize);
        loop {
            let vt = (vi < n).then(|| job.packets[vi].pts - job.base);
            let at = (a_stream.is_some() && ai < total_af).then(|| time_of(ai as i64));
            let write_audio = match (vt, at) {
                (None, None) => break,
                (Some(v), Some(a)) => a < v,
                (None, Some(_)) => true,
                (Some(_), None) => false,
            };
            if write_audio {
                let frames = CHUNK.min(total_af - ai);
                let bytes = std::slice::from_raw_parts(audio[ai * 2..].as_ptr() as *const u8, frames * FRAME_BYTES);
                let t = time_of(ai as i64);
                let d = time_of((ai + frames) as i64) - t;
                writer.WriteSample(a_stream.unwrap(), &mf::sample(bytes, t, d)?)?;
                ai += frames;
            } else {
                let p = &job.packets[vi];
                let t = p.pts - job.base;
                let d = if vi + 1 < n { job.packets[vi + 1].pts - p.pts } else { job.frame_dur };
                let s = mf::sample(&p.data, t, d.max(1))?;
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
}
