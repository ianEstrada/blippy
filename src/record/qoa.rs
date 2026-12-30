//! Pure-Rust Quite OK Audio (QOA) live ring buffer for ultra-low-CPU, ultra-low-RAM capture.
//!
//! Encodes stereo 48 kHz PCM into fixed-size 848-byte QOA chunks (1020 frames = 51 slices x 20
//! frames = 21.25 ms, ~2.39 MB per 60 s) with zero COM/Media Foundation allocations during recording.
//! Sustained silence stores 0-byte marker packets in `VideoRing`.

use super::ring::{self, PacketMeta, VideoRing};
use crate::mf::time_of;

/// Number of stereo frames per slice in QOA.
const QOA_SLICE_LEN: usize = 20;
/// Slices per live chunk (51 * 20 = 1020 frames ≈ 21.25 ms at 48 kHz).
const QOA_SLICES_PER_CHUNK: usize = 51;
/// Stereo frames per live QOA chunk.
pub const QOA_CHUNK_FRAMES: usize = QOA_SLICE_LEN * QOA_SLICES_PER_CHUNK;
/// Byte size of one encoded stereo QOA chunk (32-byte LMS header + 51 * 2 * 8 slice bytes).
pub const QOA_CHUNK_BYTES: usize = 32 + QOA_SLICES_PER_CHUNK * 2 * 8;

const QUANT_TAB: [i32; 17] = [
    7, 7, 7, 5, 5, 3, 3, 1, // -8..-1
    0,                      //  0
    0, 2, 2, 4, 4, 6, 6, 6, //  1.. 8
];

const RECIPROCAL_TAB: [i32; 16] = [
    65536, 9363, 3121, 1457, 781, 475, 311, 216, 156, 117, 90, 71, 57, 47, 39, 32,
];

const DEQUANT_TAB: [[i32; 8]; 16] = [
    [1, -1, 3, -3, 5, -5, 7, -7],
    [5, -5, 18, -18, 32, -32, 49, -49],
    [16, -16, 53, -53, 95, -95, 147, -147],
    [34, -34, 113, -113, 203, -203, 315, -315],
    [63, -63, 210, -210, 378, -378, 588, -588],
    [104, -104, 345, -345, 621, -621, 966, -966],
    [158, -158, 528, -528, 950, -950, 1477, -1477],
    [228, -228, 760, -760, 1368, -1368, 2128, -2128],
    [316, -316, 1053, -1053, 1895, -1895, 2947, -2947],
    [422, -422, 1405, -1405, 2529, -2529, 3934, -3934],
    [548, -548, 1828, -1828, 3290, -3290, 5117, -5117],
    [696, -696, 2320, -2320, 4176, -4176, 6496, -6496],
    [868, -868, 2893, -2893, 5207, -5207, 8099, -8099],
    [1064, -1064, 3548, -3548, 6386, -6386, 9933, -9933],
    [1286, -1286, 4288, -4288, 7718, -7718, 12005, -12005],
    [1536, -1536, 5120, -5120, 9216, -9216, 14336, -14336],
];

#[derive(Clone, Copy, Debug)]
struct Lms {
    history: [i32; 4],
    weights: [i32; 4],
}

impl Default for Lms {
    fn default() -> Self {
        Self { history: [0; 4], weights: [0, 0, -8192, 16384] }
    }
}

impl Lms {
    #[inline]
    fn predict(&self) -> i32 {
        let mut pred = 0i32;
        for i in 0..4 {
            pred = pred.wrapping_add(self.weights[i].wrapping_mul(self.history[i]));
        }
        pred >> 13
    }

    #[inline]
    fn update(&mut self, sample: i32, residual: i32) {
        let delta = residual >> 4;
        for i in 0..4 {
            self.weights[i] = self.weights[i].wrapping_add(if self.history[i] < 0 { -delta } else { delta });
        }
        self.history[0] = self.history[1];
        self.history[1] = self.history[2];
        self.history[2] = self.history[3];
        self.history[3] = sample;
    }

    #[inline]
    fn weight_penalty(&self) -> u64 {
        let mut sq = 0i64;
        for &w in &self.weights {
            let w = w as i64;
            sq += w * w;
        }
        ((sq >> 18) - 0x8ff).max(0) as u64
    }
}

#[inline]
fn qoa_div(v: i32, sf: usize) -> i32 {
    let reciprocal = RECIPROCAL_TAB[sf] as i64;
    let n = ((v as i64 * reciprocal + (1 << 15)) >> 16) as i32;
    n + i32::from(v > 0) - i32::from(v < 0) - i32::from(n > 0) + i32::from(n < 0)
}

#[inline]
fn clamp_i16(v: i32) -> i32 {
    v.clamp(i16::MIN as i32, i16::MAX as i32)
}

/// Evaluates one candidate scalefactor across a 20-sample slice with early exit.
#[inline(always)]
fn eval_slice(
    base_lms: Lms,
    pcm: &[i16],
    base_frame: usize,
    c: usize,
    sf: usize,
    best_rank: u64,
) -> Option<(u64, u64, Lms)> {
    let mut cur_lms = base_lms;
    let mut slice = (sf as u64) << 60;
    let mut cur_rank = 0u64;

    for s in 0..QOA_SLICE_LEN {
        let sample = pcm[(base_frame + s) * 2 + c] as i32;
        let predicted = cur_lms.predict();
        let residual = sample - predicted;
        let scaled = qoa_div(residual, sf);
        let clamped = scaled.clamp(-8, 8);
        let quantized = QUANT_TAB[(clamped + 8) as usize] as usize;
        let dequantized = DEQUANT_TAB[sf][quantized];
        let reconstructed = clamp_i16(predicted + dequantized);

        let wp = cur_lms.weight_penalty();
        let err = (sample - reconstructed) as i64;
        let err_sq = (err * err) as u64;
        cur_rank = cur_rank.saturating_add(err_sq).saturating_add(wp.saturating_mul(wp));
        if cur_rank >= best_rank {
            return None;
        }

        cur_lms.update(reconstructed, dequantized);
        slice |= (quantized as u64) << ((QOA_SLICE_LEN - 1 - s) * 3);
    }

    Some((cur_rank, slice, cur_lms))
}

/// Encodes exactly `QOA_CHUNK_FRAMES` interleaved stereo samples into `QOA_CHUNK_BYTES`.
fn encode_stereo_chunk(
    lms: &mut [Lms; 2],
    prev_sf: &mut [usize; 2],
    pcm: &[i16],
    out: &mut [u8; QOA_CHUNK_BYTES],
) {
    debug_assert_eq!(pcm.len(), QOA_CHUNK_FRAMES * 2);

    // 32-byte per-chunk LMS header makes every chunk independently decodable.
    let mut off = 0usize;
    for ch in &*lms {
        for &h in &ch.history {
            out[off..off + 2].copy_from_slice(&(clamp_i16(h) as i16).to_le_bytes());
            off += 2;
        }
        for &w in &ch.weights {
            out[off..off + 2].copy_from_slice(&(clamp_i16(w) as i16).to_le_bytes());
            off += 2;
        }
    }

    const TRANSIENT_RANK: u64 = 20 * 300 * 300;
    const COARSE_SFS: [usize; 5] = [5, 8, 11, 14, 15];

    for slice_idx in 0..QOA_SLICES_PER_CHUNK {
        let base_frame = slice_idx * QOA_SLICE_LEN;
        for c in 0..2 {
            let p = prev_sf[c];
            let mut best_rank = u64::MAX;
            let mut best_slice = 0u64;
            let mut best_lms = lms[c];
            let mut best_sf = p;
            let mut tested_mask = 0u16;

            // Search up to 5 closest candidates around `prev_sf` first so `best_rank` tightens fast.
            for &delta in &[0isize, 1, -1, 2, -2] {
                let sf_i = p as isize + delta;
                if !(0..16).contains(&sf_i) {
                    continue;
                }
                let sf = sf_i as usize;
                tested_mask |= 1u16 << sf;
                if let Some((rank, slice, next_lms)) = eval_slice(lms[c], pcm, base_frame, c, sf, best_rank) {
                    best_rank = rank;
                    best_slice = slice;
                    best_lms = next_lms;
                    best_sf = sf;
                }
            }

            // Transient safety valve: on sudden jumps (e.g. silence -> gunshot), probe coarse higher scales.
            if best_rank > TRANSIENT_RANK {
                for &sf in &COARSE_SFS {
                    if tested_mask & (1u16 << sf) != 0 {
                        continue;
                    }
                    if let Some((rank, slice, next_lms)) = eval_slice(lms[c], pcm, base_frame, c, sf, best_rank) {
                        best_rank = rank;
                        best_slice = slice;
                        best_lms = next_lms;
                        best_sf = sf;
                    }
                }
            }

            lms[c] = best_lms;
            prev_sf[c] = best_sf;
            out[off..off + 8].copy_from_slice(&best_slice.to_le_bytes());
            off += 8;
        }
    }
    debug_assert_eq!(off, QOA_CHUNK_BYTES);
}

/// Decodes one QOA chunk into `QOA_CHUNK_FRAMES` interleaved stereo samples.
/// An empty slice represents a silence fast-path marker and fills `out` with zeros.
pub fn decode_stereo_chunk(chunk: &[u8], out: &mut [i16]) {
    let total = QOA_CHUNK_FRAMES * 2;
    debug_assert!(out.len() >= total);
    if chunk.is_empty() || chunk.len() < QOA_CHUNK_BYTES {
        out[..total].fill(0);
        return;
    }

    let mut off = 0usize;
    let mut lms = [Lms::default(); 2];
    for ch in &mut lms {
        for h in &mut ch.history {
            *h = i16::from_le_bytes([chunk[off], chunk[off + 1]]) as i32;
            off += 2;
        }
        for w in &mut ch.weights {
            *w = i16::from_le_bytes([chunk[off], chunk[off + 1]]) as i32;
            off += 2;
        }
    }

    for slice_idx in 0..QOA_SLICES_PER_CHUNK {
        let base_frame = slice_idx * QOA_SLICE_LEN;
        for c in 0..2 {
            let mut slice = u64::from_le_bytes(chunk[off..off + 8].try_into().unwrap());
            off += 8;
            let sf = ((slice >> 60) & 0xF) as usize;
            slice <<= 4;
            for s in 0..QOA_SLICE_LEN {
                let predicted = lms[c].predict();
                let quantized = ((slice >> 61) & 0x7) as usize;
                let dequantized = DEQUANT_TAB[sf][quantized];
                let reconstructed = clamp_i16(predicted + dequantized);
                out[(base_frame + s) * 2 + c] = reconstructed as i16;
                lms[c].update(reconstructed, dequantized);
                slice <<= 3;
            }
        }
    }
}

/// Immutable snapshot of compressed QOA audio chunks ready for streaming AAC transcode on save.
pub struct QoaSnapshot {
    pub data: Vec<u8>,
    pub meta: Vec<PacketMeta>,
    pub from_pts: i64,
}

impl QoaSnapshot {
    /// Iterates over each encoded chunk slice (empty slice = silent chunk).
    #[inline]
    pub fn chunk_slice(&self, m: &PacketMeta) -> &[u8] {
        ring::slice(&self.data, m)
    }
}

/// Contiguous circular buffer of QOA-encoded 1020-frame stereo chunks.
/// Requires zero COM, Media Foundation, or heap allocation per chunk in steady state.
pub struct QoaRing {
    ring: VideoRing,
    lms: [Lms; 2],
    prev_sf: [usize; 2],
    next_frame: i64,
    scratch: [u8; QOA_CHUNK_BYTES],
}

impl Default for QoaRing {
    fn default() -> Self {
        Self::new()
    }
}

impl QoaRing {
    pub fn new() -> Self {
        Self {
            ring: VideoRing::new(0),
            lms: [Lms::default(); 2],
            prev_sf: [0; 2],
            next_frame: 0,
            scratch: [0u8; QOA_CHUNK_BYTES],
        }
    }

    #[inline]
    pub fn next_frame(&self) -> i64 {
        self.next_frame
    }

    /// Encodes exactly `QOA_CHUNK_FRAMES` interleaved stereo samples into the ring.
    pub fn push_chunk(&mut self, start_frame: i64, pcm: &[i16]) {
        if pcm.len() != QOA_CHUNK_FRAMES * 2 {
            return;
        }
        encode_stereo_chunk(&mut self.lms, &mut self.prev_sf, pcm, &mut self.scratch);
        self.ring.push(&self.scratch, time_of(start_frame), true);
        self.next_frame = start_frame + QOA_CHUNK_FRAMES as i64;
    }

    /// Records a silent chunk using 0 bytes in the backing ring and resets LMS state cleanly.
    pub fn push_silence(&mut self, start_frame: i64) {
        self.lms = [Lms::default(); 2];
        self.prev_sf = [0; 2];
        self.ring.push(&[], time_of(start_frame), true);
        self.next_frame = start_frame + QOA_CHUNK_FRAMES as i64;
    }

    pub fn trim_before(&mut self, cutoff_pts: i64) {
        self.ring.trim_before(cutoff_pts);
    }

    pub fn snapshot_from(&self, from_pts: i64) -> QoaSnapshot {
        let (data, meta) = self.ring.snapshot_from(from_pts);
        QoaSnapshot { data, meta, from_pts }
    }

    pub fn reset_cursor(&mut self, next_frame: i64) {
        self.next_frame = next_frame;
        self.lms = [Lms::default(); 2];
        self.prev_sf = [0; 2];
    }

    pub fn clear_and_release(&mut self) {
        self.ring.clear_and_release();
        self.lms = [Lms::default(); 2];
        self.prev_sf = [0; 2];
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sine_chunk(freq_l: f64, freq_r: f64, amp: f64) -> [i16; QOA_CHUNK_FRAMES * 2] {
        let mut pcm = [0i16; QOA_CHUNK_FRAMES * 2];
        for i in 0..QOA_CHUNK_FRAMES {
            let t = i as f64 / 48_000.0;
            pcm[i * 2] = (amp * (2.0 * std::f64::consts::PI * freq_l * t).sin()) as i16;
            pcm[i * 2 + 1] = (amp * (2.0 * std::f64::consts::PI * freq_r * t).sin()) as i16;
        }
        pcm
    }

    #[test]
    fn round_trip_stereo_sine_high_snr() {
        let mut lms = [Lms::default(); 2];
        let mut prev_sf = [0usize; 2];
        let input = sine_chunk(440.0, 880.0, 20_000.0);
        let mut encoded = [0u8; QOA_CHUNK_BYTES];
        encode_stereo_chunk(&mut lms, &mut prev_sf, &input, &mut encoded);

        let mut decoded = [0i16; QOA_CHUNK_FRAMES * 2];
        decode_stereo_chunk(&encoded, &mut decoded);
        assert_eq!(decoded.len(), QOA_CHUNK_FRAMES * 2);

        let mut sig_pow = 0.0f64;
        let mut err_pow = 0.0f64;
        for (&orig, &rec) in input.iter().zip(decoded.iter()) {
            let o = orig as f64;
            let e = o - rec as f64;
            sig_pow += o * o;
            err_pow += e * e;
        }
        let snr_db = 10.0 * (sig_pow / err_pow.max(1e-12)).log10();
        assert!(snr_db > 45.0, "expected QOA SNR > 45 dB, got {snr_db:.2} dB");
    }

    #[test]
    fn silence_fast_path_stores_zero_bytes_and_decodes_zeros() {
        let mut ring = QoaRing::new();
        ring.push_silence(0);
        ring.push_silence(QOA_CHUNK_FRAMES as i64);
        assert_eq!(ring.next_frame(), (QOA_CHUNK_FRAMES * 2) as i64);

        let snap = ring.snapshot_from(0);
        assert_eq!(snap.meta.len(), 2);
        assert!(snap.data.is_empty());

        let mut out = [42i16; QOA_CHUNK_FRAMES * 2];
        for m in &snap.meta {
            decode_stereo_chunk(snap.chunk_slice(m), &mut out);
            assert!(out.iter().all(|&s| s == 0));
        }
    }

    #[test]
    fn ring_trim_snapshot_and_clear_and_release() {
        let mut ring = QoaRing::new();
        let tone = sine_chunk(440.0, 660.0, 12_000.0);
        ring.push_chunk(0, &tone);
        ring.push_silence(QOA_CHUNK_FRAMES as i64);
        ring.push_chunk((QOA_CHUNK_FRAMES * 2) as i64, &tone);
        assert_eq!(ring.next_frame(), (QOA_CHUNK_FRAMES * 3) as i64);

        ring.trim_before(time_of((QOA_CHUNK_FRAMES * 2) as i64));
        let snap = ring.snapshot_from(0);
        assert_eq!(snap.meta.len(), 1);
        assert_eq!(snap.data.len(), QOA_CHUNK_BYTES);

        let mut decoded = [0i16; QOA_CHUNK_FRAMES * 2];
        decode_stereo_chunk(snap.chunk_slice(&snap.meta[0]), &mut decoded);
        assert!(decoded.iter().any(|&s| s != 0));

        ring.clear_and_release();
        assert!(ring.snapshot_from(0).meta.is_empty());
        assert_eq!(ring.ring.capacity(), 0);
    }

    #[test]
    fn round_trip_silence_to_loud_transient_high_snr() {
        let mut lms = [Lms::default(); 2];
        let mut prev_sf = [0usize; 2];
        let mut input = [0i16; QOA_CHUNK_FRAMES * 2];
        // First 200 frames silence, then sudden loud 24,000-amplitude stereo tone (continuous phase onset).
        for i in 200..QOA_CHUNK_FRAMES {
            let t = (i - 200) as f64 / 48_000.0;
            input[i * 2] = (24_000.0 * (2.0 * std::f64::consts::PI * 520.0 * t).sin()) as i16;
            input[i * 2 + 1] = (24_000.0 * (2.0 * std::f64::consts::PI * 780.0 * t).sin()) as i16;
        }
        let mut encoded = [0u8; QOA_CHUNK_BYTES];
        encode_stereo_chunk(&mut lms, &mut prev_sf, &input, &mut encoded);

        let mut decoded = [0i16; QOA_CHUNK_FRAMES * 2];
        decode_stereo_chunk(&encoded, &mut decoded);

        let mut sig_pow = 0.0f64;
        let mut err_pow = 0.0f64;
        for (&orig, &rec) in input[200 * 2..].iter().zip(decoded[200 * 2..].iter()) {
            let o = orig as f64;
            let e = o - rec as f64;
            sig_pow += o * o;
            err_pow += e * e;
        }
        let snr_db = 10.0 * (sig_pow / err_pow.max(1e-12)).log10();
        assert!(snr_db > 40.0, "expected transient QOA SNR > 40 dB, got {snr_db:.2} dB");
    }
}
