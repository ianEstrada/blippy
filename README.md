<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/brand/blippy-horizontal-dark.svg">
  <source media="(prefers-color-scheme: light)" srcset="docs/assets/brand/blippy-horizontal-light.svg">
  <img alt="Blippy" src="docs/assets/brand/blippy-horizontal-dark.svg" width="420">
</picture>

<br>

[![Latest Release / Download](https://img.shields.io/badge/Download-v1.0-E11D48?style=flat-square&logo=windows&logoColor=white)](https://github.com/ianEstrada/blippy/releases/latest)
![Windows 10 / 11](https://img.shields.io/badge/Windows-10%20%2F%2011-0078D6?style=flat-square)
![GPUs: NVIDIA · AMD · Intel](https://img.shields.io/badge/GPUs-NVIDIA%20%C2%B7%20AMD%20%C2%B7%20Intel-1F1F24?style=flat-square)
![Built with Blood + C11 + Rust UI](https://img.shields.io/badge/Built%20with-Blood%20%2B%20C11%20%2B%20Rust%20UI-E11D48?style=flat-square)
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
2. Run it — single standalone **`2.77 MB`** `.exe`, no installer or extra files.
3. Press **`F9`** (or your custom hotkey) anytime to save your clip.

## Performance

<div align="center">

![Blippy vs Clippy 0.5.1 Performance Highlights](docs/assets/perf-hero.svg)

<br>

![Verified Live Benchmark Matrix: Blippy v1.0 vs Clippy 0.5.1](docs/assets/perf-matrix.svg)

</div>

<sub>Measured on Ryzen 5 7500F · RTX 2080 · Windows 11 with Fortnite open in background (`4,863 MB` WS), identical config (`1920×1080 · 60 fps · 60 s · 60 Mbps`). Active desktop totals sum both Blippy processes (`tray + --record`).</sub>

## Why Blippy?

- **Blood + C11 native capture engine** linked with a thin Rust `egui` UI into a single **`2.77 MB`** `.exe` (`-24.3%` smaller than Clippy 0.5.1's `3.66 MB`).
- **Virtually invisible Games Only idle** — `0.59 MB` WS (`-98.9%`), `0.21 MB` private WS (`-99.2%`), `3.38 MB` private commit (`-97.9%`), `0.033M` cycles/s (`1,954×` less CPU), `158` handles, `4` threads while Fortnite runs in the background.
- **Non-blocking async MP4 saves** — single-flight `std.tasks.PoolTasks` + `Channel<SaveSnapshot>(1)` worker on E-Cores (`THREAD_PRIORITY_BELOW_NORMAL` + `ThreadPowerThrottling`) with join-on-exit, plus **BT.709 limited-range** color metadata on **both** NVENC VUI and Media Foundation H.264.
- **3-minute soak verified** — `0.00 MB` RAM drift (`125.43 MB` steady-state private commit with full 60 s ring), `448–452` handles, `19–23` threads, `1.1%` avg CPU, and `+33–48 ms` A/V delta across 62 s clips.
- **Child `--record` process isolation** — exiting capture reclaims 100% of GPU driver commit memory (no lingering D3D11/NVENC DLLs in the tray process; tray stays at `4` threads / `~3.4 MB` private).
- **Direct NVENC (1-copy bitstream + BT.709 DXBC) + delay-loaded Media Foundation fallback** — works on NVIDIA, AMD, Intel, and CPU fallback without loading `mfplat`/`mfreadwrite`/`winhttp` in the tray.
- **Lock-free single-writer SPSC `RAW PCM i16` @ 48 kHz live audio** — dynamic `avrt.dll` MMCSS `"Pro Audio"`, fused float volume scaling, `pu64QPCPosition` monotonic drift resync, and persistent COM buffers for AAC transcoding on save.
- **Zero-alloc hot paths verified by `@budget(max_heap_allocs: 0)`** — `VideoRing` (GOP-aligned trim, hysteresis shrink), zero-alloc `is_game_process`, and streaming **Blood** MP4 muxer straight from RAM.
- **Built-in 4K-capable clip editor** with native-resolution preview, trilinear mipmaps, and zero scrollbars.

## What's Inside the Engine

| Layer | How Blippy Keeps It Lightweight |
|---|---|
| **Core & Supervisor** | Written in **Blood** (`--opt z --lto full`): config/RAM formulas, `@budget(max_heap_allocs: 0)` hot-path tests, game detection, `fg_epoch` idle cache, and child `--record` supervisor with exponential backoff. |
| **Capture & Video Encoding** | Native C11 (`-O3`) DXGI Desktop Duplication with precompiled NV12 BT.709 DXBC shader (`0x8` flag, rotated display support), `FlsAlloc` high-res waitable timer, 1-copy Direct NVENC (`maxNumRefFrames=1`, BT.709 VUI), and delay-loaded MF H.264 HW → SW fallback (BT.709 attrs). |
| **Video Buffer & Muxer** | Contiguous circular `VideoRing` (GOP-aligned trim, hysteresis shrink) + zero-alloc streaming **Blood** MP4 muxer (`ftyp`+`mdat`+`moov`) dispatched on a low-priority `std.tasks.PoolTasks` worker. |
| **Live Audio** | Native C11 lock-free single-writer SPSC WASAPI capture (MMCSS `"Pro Audio"`, fused float volume, `pu64QPCPosition` monotonic resync) mixed into 1-track `RAW PCM i16` @ 48 kHz with persistent COM buffers for AAC encoding on save. |
| **UI Shell** | Thin Rust `eframe`/`egui` staticlib (`opt-level = "z"`, LTO) for Settings & Editor, calling Blood `@export` + C11 (`win_ui_bridge.c`) for config/RAM sanitization, IPC, autostart, logging, mic enumeration, and HTTPS-only updates. |

---

## Credits

- Built on **[Clippy](https://github.com/santiremedi/clippy)** by `santiremedi/clippy` (GPL-3.0-or-later).
- Engine & MP4 muxer powered by **[Blood](https://github.com/anomalyco/blood)** by `anomalyco/blood`.

<sub>Licensed under <a href="LICENSE">GPL-3.0-or-later</a>.</sub>
