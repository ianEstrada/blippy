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
  Hit a crazy play and forgot to record? Blippy keeps a lightweight instant-replay buffer in RAM and saves your last moments as MP4 with a single keypress — zero bloat, zero Rust, zero FPS tax.
</p>

<div align="center">

[![Watch Blippy 60fps Launch Film](docs/assets/promo-poster.png)](https://ianestrada.github.io/blippy/watch.html)

</div>

---

## Download & Play

1. Download **`Blippy.exe`** from **[Releases](https://github.com/ianEstrada/blippy/releases/latest)**.
2. Run it — single standalone **`2.02 MiB`** `.exe` (`2,116,096 B`, SHA-256 `E7957963E9607FFFC8A9D372BFAD41AD8B25705AB70A0BD19CF5828E4A8A7624`), **100% Blood + C11 GPU** (0% Rust), no installer or extra files.
3. Press **`F9`** (or your custom hotkey) anytime to save your clip.

## Performance (Live 3-Way Benchmark)

<div align="center">

![Clippy 0.5.1 vs Blippy v1.1 (Rust/egui) vs Blippy v1.2 (100% Blood D3D11)](docs/assets/perf-hero.svg)

<br>

![Verified 3-Way Benchmark Matrix](docs/assets/perf-matrix.svg)

</div>

<sub>Measured on the same Windows 11 machine across all three standalone binaries. Recorder rows (`Desktop 2ch` / `Desktop 3ch`) use identical capture config (`1920×1080 · 60 fps · 60 s · 60 Mbps · H.264`) and sum both processes (`tray + --record`). `v1.2` ships the native D3D11 + shared `ID3D11Device` UI renderer with lock-free scrub/trim and smooth fullscreen toggle (detailed below).</sub>

### Clippy 0.5.1 vs Blippy v1.1 (Rust/egui) vs Blippy v1.2 (100% Blood D3D11)

| Metric | Clippy 0.5.1 (Rust) | Blippy v1.1 (Rust/egui) | **Blippy v1.2 (100% Blood D3D11)** | v1.2 vs Clippy | v1.2 vs v1.1 |
|---|---:|---:|---:|---:|---:|
| **Standalone `.exe` Size** | `3,836,416 B` (`3.66 MiB`) | `2,921,472 B` (`2.79 MiB`) | **`2,116,096 B` (`2.02 MiB`)** | **`-44.8%`** | **`-27.6%`** |
| **Tray Idle (`games_only_idle`) — WS** | `58.08 MB` | `0.61 MB` | **`1.57 MB`** | **`-97.3%`** | `+0.96 MB` |
| **Tray Idle (`games_only_idle`) — Private Commit** | `163.09 MB` | `3.41 MB` | **`3.91 MB`** | **`-97.6%`** | `+0.50 MB` |
| **Tray Idle (`games_only_idle`) — CPU cycles/s** | `70.56M / s` | `0.052M / s` | **`0.050M / s`** | **`-99.93%` (`1,415×`)** | `-4.6%` |
| **Tray Idle (`games_only_idle`) — Handles / Threads** | `669 / 34` | `163 / 4` | **`166 / 4`** | **`-75.2% / -88.2%`** | `+3 / 0` |
| **Recorder: Desktop 2ch — WS** | `74.35 MB` | `47.72 MB` | **`48.22 MB`** | **`-35.1%`** | `+0.50 MB` |
| **Recorder: Desktop 2ch — Private WS** | `45.87 MB` | `21.87 MB` | **`22.03 MB`** | **`-52.0%`** | `+0.16 MB` |
| **Recorder: Desktop 2ch — Private Commit** | `174.95 MB` | `92.83 MB` | **`94.87 MB`** | **`-45.8%`** | `+2.04 MB` |
| **Recorder: Desktop 2ch — CPU cycles/s** | `54.44M / s` | `38.16M / s` | **`39.18M / s`** | **`-28.0%`** | `+2.7%` |
| **Recorder: Desktop 2ch — Handles / Threads** | `516 / 29` | `559 / 27` | **`565 / 27`** | `+9.5% / -6.9%` | `+6 / 0` |
| **Recorder: Desktop 3ch (+Mic) — WS** | `76.79 MB` | `51.28 MB` | **`51.69 MB`** | **`-32.7%`** | `+0.41 MB` |
| **Recorder: Desktop 3ch (+Mic) — Private WS** | `48.70 MB` | `25.35 MB` | **`25.46 MB`** | **`-47.7%`** | `+0.11 MB` |
| **Recorder: Desktop 3ch (+Mic) — Private Commit** | `181.35 MB` | `95.89 MB` | **`96.57 MB`** | **`-46.7%`** | `+0.68 MB` |
| **Recorder: Desktop 3ch (+Mic) — CPU cycles/s** | `58.02M / s` | `41.43M / s` | **`41.32M / s`** | **`-28.8%`** | `-0.3%` |
| **Recorder: Desktop 3ch (+Mic) — Handles / Threads** | `528 / 30` | `570 / 27` | **`576 / 27`** | `+9.1% / -10.0%` | `+6 / 0` |
| **Settings UI (`--settings` idle)\*** | `87.26 MB` Priv / `70.15 MB` WS / `43.48 MB` PrivWS (`14` th) | `70.89 MB` Priv / `71.10 MB` WS / `44.95 MB` PrivWS (`12` th) | **`84.61 MB` Priv / `52.79 MB` WS / `23.39 MB` PrivWS (`51` th†)** | **`-46.2%` PrivWS / `-24.7%` WS** | **`-48.0%` PrivWS / `-25.8%` WS** |
| **Editor UI (`--editor`, 0 clips)\*** | `88.36 MB` Priv / `70.38 MB` WS / `43.62 MB` PrivWS (`20` th) | `89.44 MB` Priv / `70.55 MB` WS / `44.27 MB` PrivWS (`18` th) | **`86.62 MB` Priv / `52.13 MB` WS / `23.38 MB` PrivWS** | **`-46.4%` PrivWS / `-25.9%` WS** | **`-47.2%` PrivWS / `-26.1%` WS** |

<sub>\* `Settings` and `Editor` run as isolated child processes and release **100%** of their memory when closed. Live `v1.2` resident tray (`--background`): **`3.91 MB` Private Commit / `1.57 MB` WS / `166` handles / `4` threads**. † On `--settings`, `43` of the `51` threads come from the NVIDIA `nvwgf2umx.dll` RTX 2080 driver pool; Blippy uses `1` app thread.</sub>

### v1.2 Native D3D11 + Shared Device + Lock-Free Benchmarks

<sub>Built against `blood` branch `blippy-d3d11` commit [`4d55bedc1c1ea7350016d24d6d8c0ac650610ad6`](https://github.com/anomalyco/blood) (`feat(ui/win): native D3D11 backend with shared device and dynamic monitor pacing`). Standalone binary: **`2,116,096 B`** (`2.02 MiB`), SHA-256 `E7957963E9607FFFC8A9D372BFAD41AD8B25705AB70A0BD19CF5828E4A8A7624`.</sub>

| Scenario | Clippy 0.5.1 | Blippy v1.1 (Rust/egui) | **Blippy v1.2 (100% Blood D3D11)** | v1.2 vs Clippy | v1.2 vs v1.1 |
|---|---:|---:|---:|---:|---:|
| **`--settings` idle** (Priv / WS / PrivWS) | `87.26 / 70.15 / 43.48 MB` | `70.89 / 71.10 / 44.95 MB` | **`84.61 / 52.79 / 23.39 MB`** | **`-3.0% / -24.7% / -46.2%`** | **`+19.4% / -25.8% / -48.0%`** |
| **`--editor` 0 clips** (Priv / WS / PrivWS) | `88.36 / 70.38 / 43.62 MB` | `89.44 / 70.55 / 44.27 MB` | **`86.62 / 52.13 / 23.38 MB`** | **`-2.0% / -25.9% / -46.4%`** | **`-3.2% / -26.1% / -47.2%`** |
| **`--editor 1080p120` paused** (Priv / WS / PrivWS) | — | — | **`168.48 / 87.38 / 46.96 MB`** | — | — |
| **`--editor 1080p120` playing** (Priv / WS / CPU) | — | — | **`188.53 MB / 113.62 MB / 0.955%` CPU** | — | — |
| **Tray `--background` (`games_only_idle`)** | `163.09 MB` Priv / `58.08 MB` WS / `34` th | `3.41 MB` Priv / `0.61 MB` WS / `4` th | **`3.91 MB` Priv / `1.57 MB` WS / `4` th** | **`-97.6%` Priv / `-97.3%` WS** | `+0.50 MB` Priv |

| Fluidity / Responsiveness (`v1.2`) | Measured Result |
|---|---|
| **`--settings` frame pacing** | **`238.1 FPS`** (`p50 = 4.20 ms`, `p95 = 4.34 ms`, `0` DWM drops) |
| **Timeline `scrub`** (`1080p120`) | **`119.0 FPS`** (`p50 = 8.40 ms`, `0` DWM drops, **`0` backwards snaps**) |
| **Timeline `trim`** (`1080p120`) | **`119.2 FPS`** (`p50 = 8.39 ms`, `0` DWM drops) |
| **Fullscreen toggle while playing** | **`33.48 ms` max transition gap**, `0` backwards snaps |

**v1.2 Highlights:**
- **Native D3D11 UI backend + shared `ID3D11Device` (UI + Video)** — single shared device across UI and video preview/decode (`blood` `blippy-d3d11` commit `4d55bedc1c1ea7350016d24d6d8c0ac650610ad6`), cutting `--settings` Private WS by **`-48.0%`** vs `v1.1` (`egui`) and **`-46.2%`** vs `Clippy 0.5.1`, and `--editor` 0-clip Working Set by **`-26.1%`** vs `v1.1` (`-25.9%` vs `Clippy 0.5.1`).
- **Lock-free seek/state atomics + abort-on-new-seek & scrub/fullscreen fix** — eliminates scrub stalls and backwards snaps (`0` backwards snaps, `0` DWM drops, **`33.48 ms`** max transition gap when toggling fullscreen during playback).
- **Smooth zero-undo live trimming** — `tl_trim_clip_no_undo` + frozen trim window keeps `trim` locked at **`119.2 FPS` (`8.39 ms` p50)**.
- **UI polish** — hover-open context submenus, larger context menu / Inspector, and removed the `D3D11 GPU · fps` overlay badge.

### v1.2 Editor & Release Verification

| Test | Measured Result |
|---|---|
| **4 Blood Test Suites** (`core`, `mp4_mux`, `editor_core`, `ui`) | **`21/21`** PASS each (including `@budget(max_heap_allocs: 0)`) + `engine ok: check` |
| **Mixed-Res/FPS GPU Cut** (`1080p120 → 640×480@60`) | **`289` frames** (`120.00 fps` uniform) · instant switch at `0.408 s` (`16,704 B`), no P-skip hold |
| **Sizing & Speed** (`Entera` / `Llenar` / `Estirar` / `200%`) | `t=0.80 s` (`bt709/tv`): `447×447` pillarbox · `595×595` fill · `595×447` stretch · `1.408 s` silent `200%` |
| **CPU Fallback Cancel** (`BLIPPY_FORCE_CPU_EXPORT=1`) | **×2 consecutive:** **`211.8 ms`** abort, `0` `.tmp.mp4` orphans · immediate retry OK (`4.91 s`) |
| **Multi-Track Audio Mix (GPU & CPU)** | **4/4 PASS** · GPU `1078 ms` / `419 ms` (`bt709/tv`, `dec=0`, `ΔAV = 9.0 / 1.8 ms`) · CPU `5240 ms` / `1219 ms` |
| **Live Shortcuts & `Freeze (F)`** | All 10 shortcuts verified (`Ctrl+D/Z/Shift+Z/L/A/N/=/−/0`, `Shift+M`) + mid-clip `Freeze` audio split (`+3000 ms`) |
| **Tray Parity** (`win_tray.c`) | 7-item menu, dual active/paused `HICON`, rich tooltip, `TaskbarCreated` recovery, `3.91 MB` Priv / `4` threads |

### v1.1 Capture & Audio Engine Metrics (`1080p120 · 60 Mbps · NVENC P3 + VBV 0.50 s`)

| Test | Measured Result |
|---|---|
| **120 FPS Frame Pacing** (`238 Hz` monitor, continuous 240 FPS stimulus) | **`97.86%`** of frames in `[7.5, 9.5) ms` · `P50 = 8.400 ms` · `P95 = 8.534 ms` · compressed `< 4.5 ms`: **`4.55% → 0.00%`** · drops `> 12.5 ms`: **`3.82% → 1.46%`** · `max`: **`33.34 → 20.97 ms`** |
| **Game vs. Desktop Isolation** (dual-tone FFT: `440 Hz` vs `1000 Hz`) | **`111 dB`** isolation (`game=100%, desk=OFF`: `-9.03` vs `-120.04 dBFS`) · **`-10.45 dB`** independent desktop scaling (`30%`) · zero `+6 dB` doubling |
| **A/V Sync (Flash + Beep)** | **NVENC live**: mean **`+16.02 ms`**, max `17.16 ms`, drift `-0.41 ms` (`11/11` pulses, `bt709`) · **MF**: mean **`-33.06 ms`**, max `35.39 ms`, drift `+3.64 ms` |
| **3D Load Impact** (`30 s`, uncapped `1080p` 3D scene) | Avg FPS `293.25 → 287.09` (**`-2.1%`**) · 1% Low `202.22 → 204.66` (**`+1.2%`**) · `--record` CPU **`0.33%`** total · Video Encode ASIC `13.93%` |

## Why Blippy?

- **100% Blood + C11 native app (v1.2 — 0% Rust!)** — both Settings (`--settings`) and the full NLE Video Editor (`--editor`) run natively in **Blood `pkg/ui`** on a **native D3D11 backend with shared `ID3D11Device` (UI + Video)** in a single **`2.02 MiB`** `.exe` (`-44.8%` vs Clippy 0.5.1, `-27.5%` vs v1.1).
- **Full 1:1 NLE Video Editor** — `Video 1..4` and `Audio 1..4` tracks, live zero-copy D3D11 GPU preview, GPU + CPU-fallback export (`H.264`/`H.265`, `BT.709/tv`), `fade_in`/`fade_out` curves, `crossfade` with smooth audio ramps, **`Freeze (F)`** with linked audio split/shift, **`Sizing`** (`Entera`/`Llenar`/`Estirar`), speed scaling (`!= 100%`), floating drag ghost with magnetic snap, multi-selection (`Ctrl`/`Shift`/marquee), dynamic tooltips, `F1` shortcut help, and persistent `session.json` + 27 rebindable shortcuts.
- **Per-process Game vs. Desktop audio isolation (v1.1)** — dynamic `ActivateAudioInterfaceAsync` (`VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK`, Windows 10 2004+) with `INCLUDE_TREE`/`EXCLUDE_TREE`, anti-duplication `desktop_masked` guard, Alt+Tab PID grace, and legacy `eRender` fallback — all on the single `wasapi_thread` mixed into **1 stereo MP4 track**.
- **VBlank phase-locked 120 FPS capture + NVENC `P3` (`VBV 0.50 s`)** — `win_dxgi_poll_ex(4)` with `90 kHz` PTS monotonicity floor eliminates compressed `< 4.5 ms` frames while keeping `0` B-frames and `0%` AQ/Lookahead shader tax.
- **Virtually invisible Games Only idle** — `1.57 MB` WS (`-97.3%`), `3.91 MB` private commit (`-97.6%`), `0.050M` cycles/s (`1,415×` less CPU), `166` handles, `4` threads.
- **Non-blocking async MP4 saves** — single-flight `std.tasks.PoolTasks` + `Channel<SaveSnapshot>(1)` worker on E-Cores with join-on-exit and **BT.709 limited-range** color metadata on both NVENC and MF.
- **Full 7-item Win32 tray** — localized (`es`/`en`/`pt`), dual active/paused `HICON`, rich tooltip (duration/hotkey/game), `TaskbarCreated` recovery, balloons, 4 live-rebindable hotkeys, real `mic_device` selection, and HTTPS-only `--apply-update`.

## What's Inside the Engine

| Layer | How Blippy Keeps It Lightweight |
|---|---|
| **Core & Supervisor** | Written in **Blood** (`--opt z --lto full`): config/RAM formulas (`max_seconds` clamp), tolerant JSON loader, `@budget(max_heap_allocs: 0)` hot-path tests, game detection + foreground PID polling, and child `--record` supervisor with exponential backoff. |
| **Capture & Video Encoding** | Native C11 (`-O3`) DXGI Desktop Duplication (`win_dxgi_poll_ex` kernel wait + `LastPresentTime`) with precompiled NV12 BT.709 DXBC shader, `FlsAlloc` high-res waitable timer, Direct NVENC **`P3` + `VBV 0.50 s`** (`0` B-frames, BT.709 VUI), and delay-loaded MF H.264 HW → SW fallback. |
| **Video Buffer & Muxer** | Contiguous circular `VideoRing` (GOP-aligned trim, hysteresis shrink) + zero-alloc streaming **Blood** MP4 muxer (`ftyp`+`mdat`+`moov`) dispatched on a low-priority `std.tasks.PoolTasks` worker. |
| **Live Audio** | Single C11 lock-free SPSC `wasapi_thread` (MMCSS `"Pro Audio"`) with dynamic **`VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK`** Game vs. Desktop isolation, `mic_device` selection, fused float volume, seqlock `pu64QPCPosition` anchor/resync, mixed into 1-track `RAW PCM i16` @ 48 kHz. |
| **Native UI & NLE Editor** | **100% Blood `pkg/ui`** (0% Rust) on native **D3D11** (`blood` `blippy-d3d11` `4d55bedc`) with a **shared `ID3D11Device`** for UI + Video, lock-free seek/state atomics + abort-on-new-seek (`0` backwards snaps, `33.48 ms` fullscreen toggle), `tl_trim_clip_no_undo` frozen trim window, backed by thin C11 bridges (`win_ui_bridge.c`, `win_editor_gpu.c`, `win_editor_mf.c`, `win_tray.c`), uniform-cadence composite GPU export, CPU MF fallback, and instant cancel (`< 250 ms`). |

---

## Credits

- Built on **[Clippy](https://github.com/santiremedi/clippy)** by `santiremedi/clippy` (GPL-3.0-or-later).
- Engine, UI, editor & MP4 muxer powered by **[Blood](https://github.com/anomalyco/blood)** by `anomalyco/blood`.

<sub>Licensed under <a href="LICENSE">GPL-3.0-or-later</a>.</sub>
