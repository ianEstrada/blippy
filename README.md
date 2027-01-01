<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/brand/blippy-horizontal-dark.svg">
  <source media="(prefers-color-scheme: light)" srcset="docs/assets/brand/blippy-horizontal-light.svg">
  <img alt="Blippy" src="docs/assets/brand/blippy-horizontal-dark.svg" width="420">
</picture>

<br>

[![Latest Release / Download](https://img.shields.io/badge/Download-v1.2-E11D48?style=flat-square&logo=windows&logoColor=white)](https://github.com/ianEstrada/blippy/releases/latest)
![Windows 10 / 11](https://img.shields.io/badge/Windows-10%20%2F%2011-0078D6?style=flat-square)
![GPUs: NVIDIA · AMD · Intel](https://img.shields.io/badge/GPUs-NVIDIA%20%C2%B7%20AMD%20%C2%B7%20Intel-1F1F24?style=flat-square)
![Built with 100% Blood + C11](https://img.shields.io/badge/Built%20with-100%25%20Blood%20%2B%20C11-E11D48?style=flat-square)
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
2. Run it — single standalone **`1.97 MB`** `.exe` (`2,065,920 B`), **100% Blood + C11** (zero Rust), no installer or extra files.
3. Press **`F9`** (or your custom hotkey) anytime to save your clip.

## Performance

<div align="center">

![Blippy vs Clippy 0.5.1 Performance Highlights](docs/assets/perf-hero.svg)

<br>

![Verified Live Benchmark Matrix: Blippy v1.1 vs Clippy 0.5.1](docs/assets/perf-matrix.svg)

</div>

<sub>Measured on Ryzen 5 7500F · RTX 2080 · Windows 11 with Fortnite open in background (`4,863 MB` WS), identical config (`1920×1080 · 60 fps · 60 s · 60 Mbps`). Active desktop totals sum both Blippy processes (`tray + --record`).</sub>

### v1.2 Verified Metrics (100% Blood UI + Zero-Copy D3D11 GPU Editor)

| Test | Measured Result |
|---|---|
| **Standalone Binary Size** (`--opt z --lto full`, 0% Rust) | **`1.97 MB`** (`2,065,920 B`, **`-29.3%`** vs v1.1's `2.79 MB`, **`-46.2%`** vs Clippy 0.5.1's `3.66 MB`) |
| **Editor Cold Boot** (20× `1080p120`, `BLIPPY_PROFILE_BOOT=1`) | **`20/20`** visible (`0` black) · median `t_first_present` **`56.25 ms`** (max `68.40 ms`) |
| **Editor Paused Idle** (`15 s` after 3 s play → pause) | **`0.08%`** total CPU (`0.94%` 1-core) · **`0.04%`** GPU 3D · **`0.00%`** Video Decode |
| **Editor GPU & CPU Fallback Export** (`1080p120` + mixed `Audio 2`) | GPU `1079 ms` / CPU `5502 ms` · **`bt709/tv`** · **`dec=0`** · FFT **`-24.2 / -24.1 dB`** (silent+WAV `ΔAV=1.8 ms`) |
| **Editor Safety & Stress** | `dst==src` overwrite guard (`-10`) · `no_audio.mp4` (`419 ms`, `dec=0`) · `10/10` GPU soak (`1075 ms` avg) · `Alt+Tab`/resize `MAE=0.0` · frame-step bit-exact |
| **Tray Footprint** (`--background`, `v1.2.0`) | **`1.57 MB` WS** · **`3.63 MB` private** · `172` handles · **`4` threads** |

### v1.1 Verified Metrics (`1080p120 · 60 Mbps · NVENC P3 + VBV 0.50 s`)

| Test | Measured Result |
|---|---|
| **120 FPS Frame Pacing** (`238 Hz` monitor, continuous 240 FPS stimulus) | **`97.86%`** of frames in `[7.5, 9.5) ms` · `P50 = 8.400 ms` · `P95 = 8.534 ms` · compressed `< 4.5 ms`: **`4.55% → 0.00%`** · drops `> 12.5 ms`: **`3.82% → 1.46%`** · `max`: **`33.34 → 20.97 ms`** |
| **Game vs. Desktop Isolation** (dual-tone FFT: `440 Hz` vs `1000 Hz`) | **`111 dB`** isolation (`game=100%, desk=OFF`: `-9.03` vs `-120.04 dBFS`) · **`-10.45 dB`** independent desktop scaling (`30%`) · zero `+6 dB` doubling · clean mid-session exit |
| **A/V Sync (Flash + Beep)** | **NVENC live** (`game=OFF, desk=ON`): mean **`+16.02 ms`**, max `17.16 ms`, drift `-0.41 ms` (`11/11` pulses, `bt709`) · **MF**: mean **`-33.06 ms`**, max `35.39 ms`, drift `+3.64 ms` |
| **3D Load Impact** (`30 s`, uncapped `1080p` 3D scene) | Avg FPS `293.25 → 287.09` (**`-2.1%`**) · 1% Low `202.22 → 204.66` (**`+1.2%`**) · `--record` CPU **`0.33%`** total · GPU 3D `+2.58%` · Video Encode ASIC `13.93%` |
| **Tray Footprint** (`--background`, `v1.1.0`) | `~1.55–1.58 MB` WS · `~3.39–3.45 MB` private commit · `166` handles · `4` threads |

<sub>Encoder preset A/B (`1,200` lossless FFV1 frames @ `1080p120`, `0` B-frames, no AQ/Lookahead): `P1 → P3 + VBV 0.50 s` adds only `0.17 ms/f` (`0.35 → 0.52 ms/f` vs `8.33 ms/f` budget) while lifting `40 Mbps` PSNR by `+0.36 dB` and worst-case foliage `ssim_min` (`0.9229 → 0.9282` @ 40M; `0.9414 → 0.9463` @ 60M).</sub>

## Why Blippy?

- **100% Blood + C11 native app (v1.2 — zero Rust!)** — both Settings (`--settings`) and the full Video Editor (`--editor`) run natively in **Blood `pkg/ui`** with a zero-copy D3D11 GPU video player, GPU + CPU-fallback export, multi-track `Audio 2..4` live/export mixing (drag any video or audio clip straight into `Audio 2`), floating drag ghost with magnetic edge-snap, and H.264/H.265 export — in a single **`1.97 MB`** `.exe` (`-46.2%` smaller than Clippy 0.5.1's `3.66 MB`).
- **Per-process Game vs. Desktop audio isolation (v1.1)** — dynamic `ActivateAudioInterfaceAsync` (`VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK`, Windows 10 2004+) with `INCLUDE_TREE`/`EXCLUDE_TREE`, anti-duplication `desktop_masked` guard, Alt+Tab PID grace, and legacy `eRender` fallback — all on the single `wasapi_thread` mixed into **1 stereo MP4 track** with lazy open and zero hot-path locks.
- **VBlank phase-locked 120 FPS capture + NVENC `P3` (`VBV 0.50 s`)** — `win_dxgi_poll_ex(4)` with `85%` early-VBlank filter and `90 kHz` PTS monotonicity floor eliminates compressed `< 4.5 ms` frames and non-monotonic DTS warnings, while keeping `0` B-frames and `0%` AQ/Lookahead shader tax.
- **Virtually invisible Games Only idle** — `0.59 MB` WS (`-98.9%`), `0.21 MB` private WS (`-99.2%`), `3.38 MB` private commit (`-97.9%`), `0.033M` cycles/s (`1,954×` less CPU), `158` handles, `4` threads while Fortnite runs in the background.
- **Non-blocking async MP4 saves** — single-flight `std.tasks.PoolTasks` + `Channel<SaveSnapshot>(1)` worker on E-Cores (`THREAD_PRIORITY_BELOW_NORMAL` + `ThreadPowerThrottling`) with join-on-exit, plus **BT.709 limited-range** color metadata on **both** NVENC VUI and Media Foundation H.264.
- **QPC-anchored A/V sync (`≤ 45 ms`) & 3-minute soak verified** — lazy first-packet WASAPI QPC anchor + DXGI `LastPresentTime` keeps Flash+Beep well inside `±45 ms` on both NVENC live (`+16.02 ms` mean, `-0.41 ms` drift) and MF (`-33.06 ms` mean), with `0.00 MB` RAM drift over 3-minute soaks.
- **4 configurable hotkeys, mic selector & built-in auto-updater** — Save, Toggle recording, Open Editor, and Open Folder hotkeys with live `WM_BLIPPY_RELOAD` rebind; real `mic_device` selection (`GetDevice` + default fallback); tolerant `config.json` loader; localized tray (`es`/`en`/`pt`); and HTTPS-only `--apply-update` (`v1.1.0`) with same-file guard and automatic cleanup.
- **Child `--record` process isolation** — exiting capture reclaims 100% of GPU driver commit memory (no lingering D3D11/NVENC DLLs in the tray process; tray stays at `4` threads / `~3.4 MB` private).
- **Zero-alloc hot paths verified by `@budget(max_heap_allocs: 0)`** — `VideoRing` (GOP-aligned trim, hysteresis shrink), zero-alloc `is_game_process`, and streaming **Blood** MP4 muxer straight from RAM.
- **Built-in 4K-capable clip editor** with native-resolution preview, trilinear mipmaps, and zero scrollbars.

## What's Inside the Engine

| Layer | How Blippy Keeps It Lightweight |
|---|---|
| **Core & Supervisor** | Written in **Blood** (`--opt z --lto full`): config/RAM formulas (`max_seconds` clamp), tolerant JSON loader, `@budget(max_heap_allocs: 0)` hot-path tests, game detection + foreground PID polling, `fg_epoch` idle cache, and child `--record` supervisor with exponential backoff. |
| **Capture & Video Encoding** | Native C11 (`-O3`) DXGI Desktop Duplication (`win_dxgi_poll_ex` kernel wait + `LastPresentTime`) with precompiled NV12 BT.709 DXBC shader (`0x8` flag, rotated display support), `FlsAlloc` high-res waitable timer, 1-copy Direct NVENC **`P3` + `VBV 0.50 s`** (`maxNumRefFrames=1`, `0` B-frames, BT.709 VUI), and delay-loaded MF H.264 HW → SW fallback (BT.709 attrs). |
| **Video Buffer & Muxer** | Contiguous circular `VideoRing` (GOP-aligned trim, hysteresis shrink) + zero-alloc streaming **Blood** MP4 muxer (`ftyp`+`mdat`+`moov`) dispatched on a low-priority `std.tasks.PoolTasks` worker. |
| **Live Audio** | Single C11 lock-free SPSC `wasapi_thread` (MMCSS `"Pro Audio"`) with dynamic **`VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK`** Game vs. Desktop isolation (lazy open, `desktop_masked` guard, legacy `eRender` fallback), `mic_device` selection (`GetDevice` + default fallback), fused float volume, seqlock `pu64QPCPosition` anchor/resync, mixed into 1-track `RAW PCM i16` @ 48 kHz for AAC encoding on save. |
| **UI Shell & Tray** | Localized Win32 tray (`es`/`en`/`pt`, 4 hotkeys with live reload) + thin Rust `eframe`/`egui` staticlib (`opt-level = "z"`, LTO) for Settings & Editor, calling Blood `@export` + C11 (`win_ui_bridge.c`) for config/RAM sanitization, IPC, autostart, logging, mic enumeration, and HTTPS-only `--apply-update`. |

---

## Credits

- Built on **[Clippy](https://github.com/santiremedi/clippy)** by `santiremedi/clippy` (GPL-3.0-or-later).
- Engine & MP4 muxer powered by **[Blood](https://github.com/anomalyco/blood)** by `anomalyco/blood`.

<sub>Licensed under <a href="LICENSE">GPL-3.0-or-later</a>.</sub>
