<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/brand/blippy-horizontal-dark.svg">
  <source media="(prefers-color-scheme: light)" srcset="docs/assets/brand/blippy-horizontal-light.svg">
  <img alt="Blippy" src="docs/assets/brand/blippy-horizontal-dark.svg" width="420">
</picture>

<br>

[![Latest Release / Download](https://img.shields.io/badge/Download-Latest%20Release-E11D48?style=flat-square&logo=windows&logoColor=white)](https://github.com/ianEstrada/blippy/releases/latest)
![Windows 10 / 11](https://img.shields.io/badge/Windows-10%20%2F%2011-0078D6?style=flat-square)
![GPUs: NVIDIA · AMD · Intel](https://img.shields.io/badge/GPUs-NVIDIA%20%C2%B7%20AMD%20%C2%B7%20Intel-1F1F24?style=flat-square)
![Built with Blood + Rust + C11](https://img.shields.io/badge/Built%20with-Blood%20%2B%20Rust%20%2B%20C11-E11D48?style=flat-square)
[![License: GPL-3.0](https://img.shields.io/badge/License-GPL--3.0-52525B?style=flat-square)](LICENSE)

</div>

<p align="center">
  Hit a crazy play and forgot to record? Blippy keeps a lightweight instant-replay buffer in RAM and saves your last moments as MP4 with a single keypress — zero bloat, zero FPS tax.
</p>

<div align="center">

[![Watch Blippy 60fps Launch Film](docs/assets/promo-poster.png)](https://ianestrada.github.io/blippy/watch.html)

</div>

---

## Download & Play

1. Download **`Blippy.exe`** from **[Releases](https://github.com/ianEstrada/blippy/releases/latest)**.
2. Run it — single standalone `.exe`, no installer or extra files.
3. Press **`F9`** (or your custom hotkey) anytime to save your clip.

## Why Blippy?

- **Zero-lag background recording** with VFR capture and Direct NVENC (BGRA) on NVIDIA GPUs.
- **Works on every GPU** with automatic AMD, Intel, and CPU fallback.
- **Pure-Rust QOA live audio ring** with adaptive ±2 scalefactor search, 0-byte silence markers, and streaming AAC transcode on save (`-35.7%` recording RAM at 60s, zero Media Foundation overhead while playing).
- **Zero-alloc contiguous `VideoRing`** with wrap re-linearization, smooth `+25%` growth, and instant `< 1s` clip saves via an embedded **Blood** MP4 muxer inside a single `2.67 MB` `.exe`.
- **Rock-solid stability** with single-lock WASAPI capture, bounded QPC gap protection (prevents RAM spikes after long silence/sleep), and Direct NVENC texture keepalive without session restarts.
- **Virtually invisible idle mode** (`3.5 MB` Private RAM, `0.08M` cycles/s, `414×` fewer context switches/s than Clippy) in Games Only mode — zero page-fault thrashing while waiting for a game.
- **Built-in 4K-capable clip editor** with native-resolution preview, trilinear mipmaps, and zero scrollbars.

## What's Inside the Engine

| Layer | How Blippy Keeps It Lightweight |
|---|---|
| **Capture & Game Detection** | VFR on-change capture, `SetWinEventHook` foreground tracking (`1500 ms` fallback poll, no idle thrashing), and DirectX texture keepalive (up to 4 textures, no needless restarts). |
| **Video Encoding** | Direct NVENC C11 host (`maxNumRefFrames=1`, tuned VBV, zero-double-memcpy callback) with automatic AMD, Intel, and CPU Media Foundation fallback. |
| **Video Buffer** | Contiguous circular `VideoRing` — 0 per-frame heap allocations in steady state, GOP-aligned trimming, wrap re-linearization before growing (`+25%` steps). |
| **Live Audio** | Single-thread WASAPI `AudioHub` (1 mutex per cycle per side), bounded 5 s QPC gap reset, and pure-Rust stereo **QOA** ring (`2.39 MB / 60 s`) decoded in ~8 KB stack chunks straight to AAC on save. |
| **MP4 Muxing** | Zero-alloc **Blood** MP4 muxer `cdylib` embedded directly inside `Blippy.exe` with automatic `IMFSinkWriter` fallback. |

## Performance

<div align="center">

![Blippy vs Clippy 0.5.1 Performance Highlights](docs/assets/perf-hero.svg)

<br>

![Verified 5-Round Benchmark Matrix: Blippy vs Clippy 0.5.1](docs/assets/perf-matrix.svg)

</div>

---

## Credits

- Built on **[Clippy](https://github.com/santiremedi/clippy)** by `santiremedi/clippy` (GPL-3.0-or-later).
- MP4 muxer powered by **[Blood](https://github.com/anomalyco/blood)** by `anomalyco/blood`.

<sub>Licensed under <a href="LICENSE">GPL-3.0-or-later</a>.</sub>
