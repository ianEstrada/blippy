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
2. Run it — single standalone **`2.02 MiB`** `.exe` (`2,117,632 B`, SHA-256 `F61B7F9A6394BCF40C1006A030AB3E41045FD43F22F26F1B0FA7EB3F0D50BFC1`), **100% Blood + C11 GPU** (0% Rust), no installer or extra files.
3. Press **`F9`** (or your custom hotkey) anytime to save your clip.

## Performance (Live 3-Way Benchmark)

<div align="center">

![Clippy 0.5.1 vs Blippy v1.1 (Rust/egui) vs Blippy v1.2 (100% Blood D3D11)](docs/assets/perf-hero.svg)

<br>

![Verified 3-Way Benchmark Matrix](docs/assets/perf-matrix.svg)

</div>

<sub>Measured on the same Windows 11 machine using **Working Set RAM** (the memory column shown in Task Manager) plus standalone `.exe` size. Recorder rows sum both processes (`tray + --record`) at `1080p · 60 fps · 60 s · 60 Mbps · H.264`. Lower is better.</sub>

### Clippy 0.5.1 vs Blippy v1.1 vs Blippy v1.2

| Scenario | Clippy 0.5.1 | Blippy v1.1 | **Blippy v1.2** | vs Clippy |
|---|---:|---:|---:|---:|
| **`.exe` Size** | `3.66 MiB` | `2.79 MiB` | **`2.02 MiB`** | **`-45%`** |
| **Tray Idle (RAM)** | `58.1 MB` | `0.6 MB` | **`1.6 MB`** | **`-97%`** |
| **Settings UI (RAM)** | `70.2 MB` | `71.1 MB` | **`52.8 MB`** | **`-25%`** |
| **Editor UI, 0 clips (RAM)** | `70.4 MB` | `70.6 MB` | **`52.1 MB`** | **`-26%`** |
| **Recorder: 2ch (RAM)** | `74.4 MB` | `47.7 MB` | **`48.2 MB`** | **`-35%`** |
| **Recorder: 3ch +Mic (RAM)** | `76.8 MB` | `51.3 MB` | **`51.7 MB`** | **`-33%`** |

<sub>**Fluid Motion UI (`v1.2`):** `238.1 FPS` Settings (`4.20 ms` p50) · `119 FPS` scrub & trim (`0` backwards snaps) · `33.48 ms` fullscreen toggle gap. Built against `blood` branch `blippy-d3d11` commit `4d55bedc1c1ea7350016d24d6d8c0ac650610ad6` (`2,117,632 B`, SHA-256 `F61B7F9A6394BCF40C1006A030AB3E41045FD43F22F26F1B0FA7EB3F0D50BFC1`).</sub>

**v1.2 Highlights:**
- **100% Blood + native D3D11 UI backend (0% Rust)** — shared `ID3D11Device` across UI and video preview/decode cuts `.exe` size to **`2.02 MiB`** (`-45%` vs Clippy, `-28%` vs v1.1) and reduces Settings/Editor RAM to **`52.8 / 52.1 MB`** (`-25% / -26%` vs Clippy, `-26%` vs v1.1).
- **Lock-free seek & live trimming** — `0` backwards snaps, `0` DWM drops, **`119 FPS`** scrub/trim, and **`33.48 ms`** max gap when toggling fullscreen during playback.
- **UI polish** — hover-open context submenus, larger context menu / Inspector, and no overlay FPS badge.

### v1.2 Editor & Release Verification

| Test | Measured Result |
|---|---|
| **4 Blood Test Suites** (`core`, `mp4_mux`, `editor_core`, `ui`) | **`21/21`** PASS each (including `@budget(max_heap_allocs: 0)`) + `engine ok: check` |
| **Mixed-Res/FPS GPU Cut** (`1080p120 → 640×480@60`) | **`289` frames** (`120.00 fps` uniform) · instant switch at `0.408 s` (`16,704 B`), no P-skip hold |
| **Sizing & Speed** (`Entera` / `Llenar` / `Estirar` / `200%`) | `t=0.80 s` (`bt709/tv`): `447×447` pillarbox · `595×595` fill · `595×447` stretch · `1.408 s` silent `200%` |
| **CPU Fallback Cancel** (`BLIPPY_FORCE_CPU_EXPORT=1`) | **×2 consecutive:** **`211.8 ms`** abort, `0` `.tmp.mp4` orphans · immediate retry OK (`4.91 s`) |
| **Multi-Track Audio Mix (GPU & CPU)** | **4/4 PASS** · GPU `1078 ms` / `419 ms` (`bt709/tv`, `dec=0`, `ΔAV = 9.0 / 1.8 ms`) · CPU `5240 ms` / `1219 ms` |
| **Live Shortcuts & `Freeze (F)`** | All 10 shortcuts verified (`Ctrl+D/Z/Shift+Z/L/A/N/=/−/0`, `Shift+M`) + mid-clip `Freeze` audio split (`+3000 ms`) |
| **Tray Parity** (`win_tray.c`) | 7-item menu, dual active/paused `HICON`, rich tooltip, `TaskbarCreated` recovery, `3.65 MB` Priv / `29` DLLs / `BELOW_NORMAL` + EcoQoS |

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
- **Virtually invisible Games Only idle** — `1.57 MB` WS (`-97.3%`), `3.65 MB` private commit (`-97.8%`), `29` DLLs via `/DELAYLOAD`, `BELOW_NORMAL` + EcoQoS, `147` handles, `0.050M` cycles/s (`1,415×` less CPU).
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
