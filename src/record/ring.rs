//! Zero-allocation-per-frame contiguous circular H.264 byte buffer.
//!
//! Every packet is stored contiguously inside `buf` (never split across the wrap boundary).
//! When a packet does not fit in the trailing region `[head, buf.len())`, tail-skip padding
//! is implicitly left unused and `head` wraps to `0`. Only when neither the trailing nor the
//! leading free span can hold the packet does the ring grow and re-linearize live packets.

use std::collections::VecDeque;

/// Metadata for a single encoded video packet inside a contiguous byte buffer.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PacketMeta {
    pub offset: u32,
    pub len: u32,
    pub pts: i64,
    pub key: bool,
}

/// Returns the byte slice described by `m` within `buf`.
#[inline]
pub fn slice<'a>(buf: &'a [u8], m: &PacketMeta) -> &'a [u8] {
    if m.len == 0 {
        return &[];
    }
    let start = m.offset as usize;
    let end = start + m.len as usize;
    &buf[start..end]
}

/// Contiguous circular buffer for encoded H.264 packets.
///
/// Spatial invariant (when `live_bytes > 0`):
/// Let `tail` be the offset of the oldest non-empty packet in `meta`.
/// - `head > tail`: live packets lie within `[tail, head)`; free spans are `[head, cap)` and `[0, tail)`.
/// - `head < tail`: live packets wrap across `[tail, cap)` and `[0, head)`; free span is `[head, tail)`.
/// - `head == tail`: the ring is spatially full and must grow/re-linearize before accepting bytes.
///
/// Zero-length packets always store `offset = 0, len = 0` and do not affect `head`, `tail`, or `live_bytes`.
pub struct VideoRing {
    buf: Vec<u8>,
    head: usize,
    live_bytes: usize,
    meta: VecDeque<PacketMeta>,
}

impl Default for VideoRing {
    fn default() -> Self {
        Self::new(0)
    }
}

impl VideoRing {
    /// Creates a ring pre-allocated with `initial_bytes` of contiguous backing storage.
    pub fn new(initial_bytes: usize) -> Self {
        let cap = initial_bytes.min(u32::MAX as usize);
        Self {
            buf: if cap > 0 { vec![0u8; cap] } else { Vec::new() },
            head: 0,
            live_bytes: 0,
            meta: VecDeque::new(),
        }
    }

    /// Appends a packet contiguously without heap allocation in steady state.
    pub fn push(&mut self, data: &[u8], pts: i64, key: bool) {
        if data.is_empty() {
            self.meta.push_back(PacketMeta { offset: 0, len: 0, pts, key });
            return;
        }
        let len = data.len();
        assert!(len <= u32::MAX as usize, "packet exceeds u32 ring offset limit");

        let offset = match self.find_slot(len) {
            Some(off) => off,
            None => {
                let needed = self.live_bytes.checked_add(len).expect("VideoRing size overflow");
                assert!(needed <= u32::MAX as usize, "VideoRing exceeds u32 offset limit");
                let cap = self.buf.len();
                let new_cap = if needed <= cap {
                    // Re-linearizing alone reclaims wrap fragmentation with zero growth.
                    cap
                } else {
                    let grown = cap.saturating_add((cap / 4).max(65_536)).min(u32::MAX as usize);
                    grown.max(needed)
                };
                self.relinearize(new_cap);
                self.head
            }
        };

        self.buf[offset..offset + len].copy_from_slice(data);
        self.head = offset + len;
        self.live_bytes += len;
        self.meta.push_back(PacketMeta {
            offset: offset as u32,
            len: len as u32,
            pts,
            key,
        });
    }

    /// Drops whole GOPs older than `cutoff_pts`, keeping from the last keyframe `<= cutoff_pts`
    /// (or the earliest keyframe if all keyframes are newer than `cutoff_pts`).
    pub fn trim_before(&mut self, cutoff_pts: i64) {
        while self.meta.front().is_some_and(|m| !m.key) {
            self.pop_front();
        }
        while let Some(second) = self.meta.iter().skip(1).position(|m| m.key).map(|i| i + 1) {
            if self.meta[second].pts > cutoff_pts {
                break;
            }
            for _ in 0..second {
                self.pop_front();
            }
        }
        if self.live_bytes == 0 {
            self.head = 0;
        }
    }

    #[inline]
    pub fn is_empty(&self) -> bool {
        self.meta.is_empty()
    }

    #[cfg(test)]
    #[inline]
    pub fn len(&self) -> usize {
        self.meta.len()
    }

    #[inline]
    pub fn byte_len(&self) -> usize {
        self.live_bytes
    }

    #[inline]
    pub fn capacity(&self) -> usize {
        self.buf.len()
    }

    /// PTS of the most recent keyframe currently in the ring, if any.
    #[cfg(test)]
    #[inline]
    pub fn last_key_pts(&self) -> Option<i64> {
        self.meta.iter().rev().find(|m| m.key).map(|m| m.pts)
    }

    /// Alias for `last_key_pts`.
    #[cfg(test)]
    #[inline]
    pub fn latest_key_pts(&self) -> Option<i64> {
        self.last_key_pts()
    }

    /// Empties the ring and releases all heap capacity immediately.
    pub fn clear_and_release(&mut self) {
        self.buf = Vec::new();
        self.head = 0;
        self.live_bytes = 0;
        self.meta = VecDeque::new();
    }

    /// Re-linearizes live packets into a tight buffer when duration or bitrate decreases.
    pub fn shrink_to_fit(&mut self) {
        if self.live_bytes == 0 {
            self.buf = Vec::new();
            self.head = 0;
        } else if self.buf.len() > self.live_bytes {
            self.relinearize(self.live_bytes);
        }
        self.meta.shrink_to_fit();
    }

    /// Shrinks an over-allocated ring back down to `live_bytes + headroom_pct%` (at least `min_cap`)
    /// so peak memory from intense motion is released once the spike leaves the rolling window.
    pub fn shrink_with_headroom(&mut self, headroom_pct: usize, min_cap: usize) -> bool {
        if self.live_bytes == 0 {
            if self.buf.is_empty() {
                return false;
            }
            self.buf = Vec::new();
            self.head = 0;
            self.meta.shrink_to_fit();
            return true;
        }
        let target = self
            .live_bytes
            .saturating_add(self.live_bytes / 100 * headroom_pct)
            .max(self.live_bytes)
            .max(min_cap);
        if target >= self.buf.len() {
            return false;
        }
        self.relinearize(target);
        self.meta.shrink_to_fit();
        true
    }

    /// Copies packets starting from the last keyframe `<= from_pts` (or earliest keyframe)
    /// into a single contiguous byte buffer and metadata vector with offsets relative to it.
    pub fn snapshot_from(&self, from_pts: i64) -> (Vec<u8>, Vec<PacketMeta>) {
        let start = self
            .meta
            .iter()
            .rposition(|m| m.key && m.pts <= from_pts)
            .or_else(|| self.meta.iter().position(|m| m.key));
        let Some(start) = start else {
            return (Vec::new(), Vec::new());
        };

        let count = self.meta.len() - start;
        let total_bytes: usize = self.meta.iter().skip(start).map(|m| m.len as usize).sum();
        let mut out_buf = Vec::with_capacity(total_bytes);
        let mut out_meta = Vec::with_capacity(count);

        for m in self.meta.iter().skip(start) {
            if m.len == 0 {
                out_meta.push(PacketMeta { offset: 0, len: 0, pts: m.pts, key: m.key });
            } else {
                let offset = out_buf.len() as u32;
                out_buf.extend_from_slice(slice(&self.buf, m));
                out_meta.push(PacketMeta { offset, len: m.len, pts: m.pts, key: m.key });
            }
        }
        (out_buf, out_meta)
    }

    #[inline]
    fn tail(&self) -> Option<usize> {
        self.meta.iter().find(|m| m.len > 0).map(|m| m.offset as usize)
    }

    #[inline]
    fn pop_front(&mut self) {
        if let Some(m) = self.meta.pop_front() {
            self.live_bytes -= m.len as usize;
        }
    }

    /// Returns a contiguous start offset for `len > 0` bytes if available without growing.
    fn find_slot(&self, len: usize) -> Option<usize> {
        let cap = self.buf.len();
        if self.live_bytes == 0 {
            return (len <= cap).then_some(0);
        }
        let tail = self.tail()?;
        if self.head > tail {
            if cap - self.head >= len {
                Some(self.head)
            } else if tail >= len {
                Some(0)
            } else {
                None
            }
        } else if self.head < tail {
            (tail - self.head >= len).then_some(self.head)
        } else {
            // head == tail with live_bytes > 0: buffer is completely full.
            None
        }
    }

    /// Rebuilds the backing storage with capacity `new_cap`, packing live packets from offset 0.
    fn relinearize(&mut self, new_cap: usize) {
        debug_assert!(new_cap >= self.live_bytes);
        let mut new_buf = if new_cap > 0 { vec![0u8; new_cap] } else { Vec::new() };
        let mut cursor = 0usize;
        for m in &mut self.meta {
            let len = m.len as usize;
            if len == 0 {
                m.offset = 0;
                continue;
            }
            let src = m.offset as usize;
            new_buf[cursor..cursor + len].copy_from_slice(&self.buf[src..src + len]);
            m.offset = cursor as u32;
            cursor += len;
        }
        self.buf = new_buf;
        self.head = cursor;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn collect_all(buf: &[u8], meta: &[PacketMeta]) -> Vec<(i64, bool, Vec<u8>)> {
        meta.iter().map(|m| (m.pts, m.key, slice(buf, m).to_vec())).collect()
    }

    #[test]
    fn basic_push_and_snapshot() {
        let mut ring = VideoRing::new(64);
        assert!(ring.is_empty());
        assert_eq!(ring.len(), 0);
        assert_eq!(ring.byte_len(), 0);
        assert_eq!(ring.capacity(), 64);
        assert_eq!(ring.last_key_pts(), None);
        assert_eq!(ring.latest_key_pts(), None);

        ring.push(b"pre", 0, false);
        ring.push(b"k1", 10, true);
        ring.push(b"p1", 20, false);
        ring.push(b"k2", 30, true);
        ring.push(b"p2", 40, false);

        assert_eq!(ring.len(), 5);
        assert_eq!(ring.byte_len(), 11);
        assert_eq!(ring.last_key_pts(), Some(30));
        assert_eq!(ring.latest_key_pts(), Some(30));

        // from_pts between k1 and k2 picks k1.
        let (buf, meta) = ring.snapshot_from(25);
        assert_eq!(
            collect_all(&buf, &meta),
            vec![
                (10, true, b"k1".to_vec()),
                (20, false, b"p1".to_vec()),
                (30, true, b"k2".to_vec()),
                (40, false, b"p2".to_vec()),
            ]
        );
        assert_eq!(buf, b"k1p1k2p2");
        assert_eq!(meta[0].offset, 0);
        assert_eq!(meta[1].offset, 2);
        assert_eq!(meta[2].offset, 4);
        assert_eq!(meta[3].offset, 6);

        // from_pts earlier than first keyframe falls back to first keyframe.
        let (buf2, meta2) = ring.snapshot_from(5);
        assert_eq!(buf2, b"k1p1k2p2");
        assert_eq!(meta2.len(), 4);

        // from_pts >= k2 starts at k2.
        let (buf3, meta3) = ring.snapshot_from(30);
        assert_eq!(buf3, b"k2p2");
        assert_eq!(meta3[0].offset, 0);
        assert_eq!(meta3[1].offset, 2);
    }

    #[test]
    fn wrap_around_with_contiguous_tail_skip() {
        let mut ring = VideoRing::new(16);
        ring.push(&[1u8; 6], 0, true);  // [0..6)
        ring.push(&[2u8; 6], 10, true); // [6..12), 4 bytes free at tail [12..16)
        assert_eq!(ring.capacity(), 16);

        // Drop first GOP -> tail is now 6, leading free is [0..6).
        ring.trim_before(10);
        assert_eq!(ring.byte_len(), 6);
        assert_eq!(ring.tail(), Some(6));

        // Packet of length 5 does NOT fit in trailing 4 bytes [12..16),
        // so it must skip the tail and wrap contiguously to [0..5) without growing.
        ring.push(&[3u8; 5], 20, false);
        assert_eq!(ring.capacity(), 16);
        assert_eq!(ring.byte_len(), 11);
        assert_eq!(ring.meta[0].offset, 6);
        assert_eq!(ring.meta[1].offset, 0);
        assert_eq!(ring.head, 5);

        // Packet of length 1 fits in middle gap [5..6) -> fills head == tail == 6.
        ring.push(&[4u8; 1], 30, true);
        assert_eq!(ring.capacity(), 16);
        assert_eq!(ring.head, 6);
        assert_eq!(ring.tail(), Some(6));
        assert_eq!(ring.byte_len(), 12);

        let (buf, meta) = ring.snapshot_from(0);
        assert_eq!(
            collect_all(&buf, &meta),
            vec![
                (10, true, vec![2u8; 6]),
                (20, false, vec![3u8; 5]),
                (30, true, vec![4u8; 1]),
            ]
        );

        // Trim again across the wrap boundary: should transition back to linear case.
        ring.trim_before(30);
        assert_eq!(ring.byte_len(), 1);
        assert_eq!(ring.tail(), Some(5));
        ring.push(&[5u8; 10], 40, false); // fits in [6..16) without growing
        assert_eq!(ring.capacity(), 16);
        assert_eq!(ring.meta[1].offset, 6);
        assert_eq!(ring.head, 16);
    }

    #[test]
    fn full_buffer_grows_without_losing_live_packets() {
        let mut ring = VideoRing::new(10);
        ring.push(b"AAAA", 0, true);  // [0..4)
        ring.push(b"BBBB", 10, true); // [4..8)
        // Drop AAAA so ring wraps when pushing CCCC.
        ring.trim_before(10);
        ring.push(b"CCCC", 20, false); // wraps to [0..4), head == tail == 4 (spatially full!)
        assert_eq!(ring.capacity(), 10);

        // Pushing DDDD forces growth + relinearization while keeping BBBB and CCCC intact.
        ring.push(b"DDDD", 30, true);
        assert!(ring.capacity() >= 12);
        let (buf, meta) = ring.snapshot_from(0);
        assert_eq!(
            collect_all(&buf, &meta),
            vec![
                (10, true, b"BBBB".to_vec()),
                (20, false, b"CCCC".to_vec()),
                (30, true, b"DDDD".to_vec()),
            ]
        );
    }

    #[test]
    fn trim_before_is_gop_aligned() {
        let mut ring = VideoRing::new(128);
        ring.push(b"orphan1", 1, false);
        ring.push(b"orphan2", 2, false);
        ring.push(b"k1", 10, true);
        ring.push(b"p1", 11, false);
        ring.push(b"k2", 20, true);
        ring.push(b"p2", 21, false);
        ring.push(b"k3", 30, true);
        ring.push(b"p3", 31, false);

        // Cutoff at 25 drops orphans and GOP1, keeping from k2 (last key <= 25).
        ring.trim_before(25);
        assert_eq!(ring.len(), 4);
        assert_eq!(ring.meta[0].pts, 20);
        assert_eq!(ring.last_key_pts(), Some(30));

        // Cutoff earlier than earliest key keeps from earliest key.
        ring.trim_before(5);
        assert_eq!(ring.len(), 4);
        assert_eq!(ring.meta[0].pts, 20);

        // Cutoff far in future keeps the last GOP.
        ring.trim_before(999);
        assert_eq!(ring.len(), 2);
        assert_eq!(ring.meta[0].pts, 30);
        assert_eq!(ring.meta[1].pts, 31);

        // Ring with only non-keyframes empties cleanly.
        let mut only_p = VideoRing::new(32);
        only_p.push(b"p1", 1, false);
        only_p.push(b"p2", 2, false);
        only_p.trim_before(100);
        assert!(only_p.is_empty());
        assert_eq!(only_p.byte_len(), 0);
        assert_eq!(only_p.head, 0);
    }

    #[test]
    fn clear_and_release_and_shrink_to_fit() {
        let mut ring = VideoRing::new(1024);
        ring.push(b"k1", 0, true);
        ring.push(b"p1", 10, false);
        ring.push(b"k2", 20, true);
        ring.push(b"p2", 30, false);

        ring.trim_before(20);
        assert_eq!(ring.byte_len(), 4);
        assert_eq!(ring.capacity(), 1024);

        ring.shrink_to_fit();
        assert_eq!(ring.capacity(), 4);
        assert_eq!(ring.byte_len(), 4);
        let (buf, meta) = ring.snapshot_from(0);
        assert_eq!(buf, b"k2p2");
        assert_eq!(meta.len(), 2);

        ring.clear_and_release();
        assert!(ring.is_empty());
        assert_eq!(ring.len(), 0);
        assert_eq!(ring.byte_len(), 0);
        assert_eq!(ring.capacity(), 0);
        assert_eq!(ring.buf.capacity(), 0);
        assert_eq!(ring.meta.capacity(), 0);
        assert_eq!(ring.last_key_pts(), None);

        // Reusable after clear_and_release.
        ring.push(b"after", 50, true);
        assert_eq!(ring.byte_len(), 5);
        assert_eq!(ring.snapshot_from(0).0, b"after");

        // Shrink on empty ring drops backing buffer.
        ring.trim_before(100);
        let mut empty = VideoRing::new(256);
        empty.shrink_to_fit();
        assert_eq!(empty.capacity(), 0);
        assert_eq!(empty.buf.capacity(), 0);
    }

    #[test]
    fn empty_packets_and_single_oversized_packet() {
        let mut ring = VideoRing::new(4);
        // Empty packets before any real data.
        ring.push(b"", 0, true);
        ring.push(b"", 1, false);
        assert_eq!(ring.len(), 2);
        assert_eq!(ring.byte_len(), 0);
        assert_eq!(ring.last_key_pts(), Some(0));

        // Single oversized packet grows buffer cleanly.
        let big: Vec<u8> = (0..100).map(|i| i as u8).collect();
        ring.push(&big, 10, true);
        ring.push(b"", 20, false);

        assert_eq!(ring.len(), 4);
        assert_eq!(ring.byte_len(), 100);
        assert!(ring.capacity() >= 100);

        let (buf, meta) = ring.snapshot_from(10);
        assert_eq!(buf, big);
        assert_eq!(meta.len(), 2);
        assert_eq!(slice(&buf, &meta[0]), big.as_slice());
        assert_eq!(slice(&buf, &meta[1]), b"");

        let (buf_all, meta_all) = ring.snapshot_from(0);
        assert_eq!(buf_all, big);
        assert_eq!(meta_all.len(), 4);
        assert_eq!(slice(&buf_all, &meta_all[0]), b"");
        assert_eq!(slice(&buf_all, &meta_all[2]), big.as_slice());
    }

    #[test]
    fn wrap_fragmentation_relinearizes_without_growing() {
        let mut ring = VideoRing::new(16);
        ring.push(&[1u8; 6], 0, true);  // [0..6)
        ring.push(&[2u8; 4], 10, true); // [6..10)
        // Drop first GOP -> tail is 6, free spans are [0..6) (6 B) and [10..16) (6 B) = 12 B total.
        ring.trim_before(10);
        assert_eq!(ring.byte_len(), 4);
        assert_eq!(ring.capacity(), 16);

        // A 10-byte packet fits in total free bytes (4 + 10 = 14 <= 16), but not in either span.
        // Re-linearizing packs [2; 4] at [0..4) and places [3; 10] at [4..14) without growing.
        ring.push(&[3u8; 10], 20, false);
        assert_eq!(ring.capacity(), 16);
        assert_eq!(ring.byte_len(), 14);
        let (buf, meta) = ring.snapshot_from(0);
        assert_eq!(
            collect_all(&buf, &meta),
            vec![
                (10, true, vec![2u8; 4]),
                (20, false, vec![3u8; 10]),
            ]
        );
    }

    #[test]
    fn shrink_with_headroom_reclaims_excess_and_preserves_packets() {
        let mut ring = VideoRing::new(1024);
        ring.push(&[1u8; 100], 0, true);
        ring.push(&[2u8; 100], 1, false);
        assert_eq!(ring.capacity(), 1024);
        assert!(ring.shrink_with_headroom(15, 256));
        assert_eq!(ring.capacity(), 256);
        assert_eq!(ring.byte_len(), 200);
        // Calling again when already tight is a no-op.
        assert!(!ring.shrink_with_headroom(15, 256));
        let (buf, meta) = ring.snapshot_from(0);
        assert_eq!(
            collect_all(&buf, &meta),
            vec![
                (0, true, vec![1u8; 100]),
                (1, false, vec![2u8; 100]),
            ]
        );
    }
}
