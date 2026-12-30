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

---

## Download & Play

1. Download the latest release zip from **[Releases](https://github.com/ianEstrada/blippy/releases/latest)** and extract it.
2. Keep `Blippy.exe` and `blippy_mp4_mux.dll` together in the same folder.
3. Run `Blippy.exe` and press **`F9`** anytime to save your clip.

## Why Blippy?

- **Zero-lag background recording** with VFR capture and Direct NVENC on NVIDIA GPUs.
- **Works on every GPU** with automatic AMD, Intel, and CPU fallback.
- **Instant `< 1s` clip saves** powered by a zero-alloc Blood MP4 muxer.
- **Built-in 4K-capable clip editor** with native-resolution preview, trilinear mipmaps, and zero scrollbars.
- **`3.5 MB` idle RAM** in Games Only mode — virtually invisible until you launch a game.

## Performance (Verified Benchmark v2)

<div align="center">

![Idle Footprint: Clippy 0.5.1 vs Blippy](docs/assets/perf-idle.svg)

<br>

![Active Recording 1080p60 & App Weight: Clippy 0.5.1 vs Blippy](docs/assets/perf-recording.svg)

</div>

### Head-to-Head Summary

| Metric | Clippy `0.5.1` | Blippy | Improvement |
| --- | ---: | ---: | ---: |
| **Idle Private RAM** (`Games Only`) | `164.4 MB` | **`3.5 MB`** | **`−97.9%`** |
| **Idle CPU Cycles/s** (`Games Only`) | `65.0M / s` | **`0.15M / s`** | **`−99.8%` (`433×`)** |
| **Idle Context Switches/s** | `678.8 / s` | **`3.0 / s`** | **`−99.6%` (`226×`)** |
| **Idle Threads / Handles** | `31 / 651` | **`10 / 390`** | **`−68% / −40%`** |
| **Active 1080p60 CPU Cycles/s** | `106.7M / s` | **`70.6M / s`** | **`−33.8%`** |
| **Active 1080p60 Ctx Switches/s** | `872.7 / s` | **`538.6 / s`** | **`−38.3%`** |
| **Active 1080p60 Private RAM** | `212.1 MB` | **`175.0 MB`** | **`−17.5%`** |
| **Clip Save Speed** (`Blood mp4_mux`) | SinkWriter | **`< 1 s`** | **Zero-alloc MP4** |
| **Release Binary** | `3.66 MB` | **`2.56 MB`** *(+`104.5 KB` DLL)* | **`−30.2%` exe** |

### All 5 Verified Recording Profiles

> Measured sequentially on AMD Ryzen 5 7500F · 31.6 GB RAM · NVIDIA RTX 2080 · Windows 11 Build 22631 with isolated `APPDATA`. `clippy-original` used `NVIDIA H.264 Encoder MFT`; Blippy used `NVENC directo (BGRA)`.

| Scenario | Cycles/s Δ | Ctx/s Δ | Private RAM Δ | Threads | Handles |
| --- | ---: | ---: | ---: | ---: | ---: |
| `idle_games_only` | **`−99.8%`** | **`−99.6%`** | **`−97.9%`** | `31 → 10` | `651 → 390` |
| `screen_1080p60_30mbps` | **`−33.8%`** | **`−38.3%`** | **`−17.5%`** | `27 → 25` | `515 → 458` |
| `screen_1080p30_light` | **`−19.9%`** | **`−30.1%`** | **`−15.4%`** | `26 → 24` | `483 → 414` |
| `screen_1440p60_50mbps`* | **`−37.3%`** | **`−43.7%`** | **`−6.6%`** | `27 → 26` | `515 → 460` |
| `screen_1080p60_cursor_all_audio` | **`−20.5%`** | **`−25.7%`** | **`−23.0%`** | `40 → 49` | `561 → 540` |

<sub>* `resolution: 1440` clamped to native monitor `1920×1080 @ 60 fps, 50 Mbps` by both binaries. Full raw tables and caveats in [`docs/benchmarks.md`](docs/benchmarks.md).</sub>

---

## Credits

- Built on **[Clippy](https://github.com/santiremedi/clippy)** by `santiremedi/clippy` (GPL-3.0-or-later).
- MP4 muxer powered by **[Blood](https://github.com/anomalyco/blood)** by `anomalyco/blood`.

## Technical Docs

[Comparison](docs/comparison.md) · [Benchmarks](docs/benchmarks.md) · [Architecture](docs/architecture.md) · [Migration](docs/migration.md)

<sub>Licensed under <a href="LICENSE">GPL-3.0-or-later</a>.</sub>
