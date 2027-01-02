# Blippy v1.2 — Details, Benchmarks & Credits

> Back to [README](../README.md) · See [Architecture](ARCHITECTURE.md)

## Download & Verification

1. Download **`Blippy.exe`** from **[Releases](https://github.com/ianEstrada/blippy/releases/latest)**.
2. Run it — single standalone **`2.02 MiB`** `.exe` (`2,117,632 B`, **100% Blood + C11 GPU**, 0% Rust), no installer or extra files.
3. Press **`F9`** (or your custom hotkey) anytime to save your clip.

| Field | Value |
|---|---|
| **File** | `Blippy.exe` (`2,117,632` bytes / `2.02 MiB`) |
| **SHA-256** | `F61B7F9A6394BCF40C1006A030AB3E41045FD43F22F26F1B0FA7EB3F0D50BFC1` |
| **Compiler / Runtime** | `blood` branch `blippy-d3d11` (`4d55bedc1c1ea7350016d24d6d8c0ac650610ad6`) |
| **Requirements** | Windows 10 / 11 (x64) · NVIDIA, AMD, or Intel GPU |

---

## Benchmarks (Clippy 0.5.1 vs Blippy v1.2)

Measured on the same Windows 11 machine using **Working Set RAM** (Task Manager) plus standalone `.exe` size. Recorder rows sum both processes (`tray + --record`) at `1080p · 60 fps · 60 s · 60 Mbps · H.264`. Lower is better.

| Scenario | Clippy 0.5.1 | Blippy v1.2 | vs Clippy |
|---|---:|---:|---:|
| **`.exe` Size** | `3.66 MiB` | **`2.02 MiB`** | **`-45%`** |
| **Tray Idle (RAM)** | `58.1 MB` | **`1.6 MB`** | **`-97%`** |
| **Settings UI (RAM)** | `70.2 MB` | **`52.8 MB`** | **`-25%`** |
| **Editor UI, 0 clips (RAM)** | `70.4 MB` | **`52.1 MB`** | **`-26%`** |
| **Recorder: 2ch (RAM)** | `74.4 MB` | **`48.2 MB`** | **`-35%`** |
| **Recorder: 3ch +Mic (RAM)** | `76.8 MB` | **`51.7 MB`** | **`-33%`** |

### Fluid Motion UI (`v1.2`)
- **`--settings` pacing:** `238.1 FPS` (`4.20 ms` p50, `4.34 ms` p95, `0` DWM drops)
- **Timeline `scrub` (`1080p120`):** `119.0 FPS` (`8.40 ms` p50, `0` backwards snaps)
- **Timeline `trim` (`1080p120`):** `119.2 FPS` (`8.39 ms` p50, `0` DWM drops)
- **Fullscreen toggle while playing:** `33.48 ms` max transition gap

---

## v1.2 Verification

| Test | Measured Result |
|---|---|
| **4 Blood Test Suites** (`core`, `mp4_mux`, `editor_core`, `ui`) | **`21/21`** PASS each (including `@budget(max_heap_allocs: 0)`) + `engine ok: check` |
| **Mixed-Res/FPS GPU Cut** (`1080p120 → 640×480@60`) | **`289` frames** (`120.00 fps` uniform) · instant switch at `0.408 s` (`16,704 B`), no P-skip hold |
| **Sizing & Speed** (`Entera` / `Llenar` / `Estirar` / `200%`) | `t=0.80 s` (`bt709/tv`): `447×447` pillarbox · `595×595` fill · `595×447` stretch · `1.408 s` silent `200%` |
| **CPU Fallback Cancel** (`BLIPPY_FORCE_CPU_EXPORT=1`) | **×2 consecutive:** **`211.8 ms`** abort, `0` `.tmp.mp4` orphans · immediate retry OK (`4.91 s`) |
| **Multi-Track Audio Mix (GPU & CPU)** | **4/4 PASS** · GPU `1078 ms` / `419 ms` (`bt709/tv`, `dec=0`, `ΔAV = 9.0 / 1.8 ms`) · CPU `5240 ms` / `1219 ms` |
| **Live Shortcuts & `Freeze (F)`** | All 10 shortcuts verified (`Ctrl+D/Z/Shift+Z/L/A/N/=/−/0`, `Shift+M`) + mid-clip `Freeze` audio split (`+3000 ms`) |
| **Tray Parity & `/DELAYLOAD`** (`win_tray.c`) | 7-item menu, dual `HICON`, rich tooltip, `TaskbarCreated` recovery, **`3.65 MB` Priv / `1.57 MB` WS / `29` DLLs / `BELOW_NORMAL` + EcoQoS** |

### Capture & Audio Engine Metrics (`1080p120 · 60 Mbps · NVENC P3 + VBV 0.50 s`)

| Test | Measured Result |
|---|---|
| **120 FPS Frame Pacing** (`238 Hz` monitor, continuous 240 FPS stimulus) | **`97.86%`** in `[7.5, 9.5) ms` · `P50 = 8.400 ms` · `P95 = 8.534 ms` · compressed `< 4.5 ms`: **`4.55% → 0.00%`** · drops `> 12.5 ms`: **`3.82% → 1.46%`** · `max`: **`33.34 → 20.97 ms`** |
| **Game vs. Desktop Isolation** (dual-tone FFT: `440 Hz` vs `1000 Hz`) | **`111 dB`** isolation (`game=100%, desk=OFF`: `-9.03` vs `-120.04 dBFS`) · **`-10.45 dB`** independent desktop scaling (`30%`) · zero `+6 dB` doubling |
| **A/V Sync (Flash + Beep)** | **NVENC live**: mean **`+16.02 ms`**, max `17.16 ms`, drift `-0.41 ms` (`11/11` pulses, `bt709`) · **MF**: mean **`-33.06 ms`**, max `35.39 ms`, drift `+3.64 ms` |
| **3D Load Impact** (`30 s`, uncapped `1080p` 3D scene) | Avg FPS `293.25 → 287.09` (**`-2.1%`**) · 1% Low `202.22 → 204.66` (**`+1.2%`**) · `--record` CPU **`0.33%`** total · Video Encode ASIC `13.93%` |

---

## Key Features

- **100% Blood + C11 native app (0% Rust)** — both Settings (`--settings`) and the full NLE Video Editor (`--editor`) run natively in **Blood `pkg/ui`** on a shared `ID3D11Device` backend.
- **Full NLE Video Editor** — `Video 1..4` and `Audio 1..4` tracks, live zero-copy D3D11 GPU preview, GPU + CPU-fallback export (`H.264`/`H.265`, `BT.709/tv`), `fade_in`/`fade_out` curves, crossfade audio ramps, `Freeze (F)` with linked audio split/shift, `Sizing` (`Entera`/`Llenar`/`Estirar`), speed scaling, magnetic drag ghost, multi-selection (`Ctrl`/`Shift`/marquee), dynamic tooltips, `F1` help, and persistent `session.json` + 27 rebindable shortcuts.
- **Per-process Game vs. Desktop audio isolation** — dynamic `ActivateAudioInterfaceAsync` (`VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK`, Windows 10 2004+) with `INCLUDE_TREE`/`EXCLUDE_TREE`, anti-duplication guard, Alt+Tab PID grace, and legacy `eRender` fallback mixed into 1 stereo MP4 track.
- **VBlank phase-locked 120 FPS capture + NVENC `P3` (`VBV 0.50 s`)** — `win_dxgi_poll_ex(4)` with `90 kHz` PTS monotonicity floor (`0` B-frames, `0%` AQ/Lookahead shader tax).
- **Non-blocking async MP4 saves** — single-flight `std.tasks.PoolTasks` + `Channel<SaveSnapshot>(1)` worker on E-Cores with EcoQoS and BT.709 limited-range metadata.
- **Full 7-item Win32 tray** — localized (`es`/`en`/`pt`), dual active/paused `HICON`, rich tooltip, `TaskbarCreated` recovery, balloons, 4 live-rebindable hotkeys, real `mic_device` selection, and HTTPS-only `--apply-update`.

## What's Inside the Engine

| Layer | Implementation |
|---|---|
| **Core & Supervisor** | Pure **Blood** (`--opt z --lto full`): config/RAM formulas, tolerant JSON loader, `@budget(max_heap_allocs: 0)` hot paths, game detection, and child `--record` supervisor with exponential backoff. |
| **Capture & Encoding** | C11 (`-O3`) DXGI Desktop Duplication (`LastPresentTime`) + precompiled NV12 BT.709 DXBC shader, `FlsAlloc` high-res waitable timer, Direct NVENC `P3` + `VBV 0.50 s`, and delay-loaded MF H.264 HW → SW fallback. |
| **Video Buffer & Muxer** | Contiguous circular `VideoRing` (GOP-aligned trim, hysteresis shrink) + zero-alloc streaming **Blood** MP4 muxer (`ftyp`+`mdat`+`moov`). |
| **Live Audio** | Single C11 lock-free SPSC `wasapi_thread` (MMCSS `"Pro Audio"`) with `VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK`, `mic_device` selection, and seqlock `pu64QPCPosition` anchor/resync mixed into 1-track `RAW PCM i16` @ 48 kHz. |
| **Native UI & Editor** | **100% Blood `pkg/ui`** on native **D3D11** (`blood` `blippy-d3d11` `4d55bedc`) with shared `ID3D11Device`, lock-free seek/state atomics, zero-undo live trim window, and thin C11 bridges (`win_ui_bridge.c`, `win_editor_gpu.c`, `win_editor_mf.c`, `win_tray.c`). |

---

## Credits & License

- Built on **[Clippy](https://github.com/santiremedi/clippy)** by `santiremedi/clippy` (GPL-3.0-or-later).
- Engine, UI, editor & MP4 muxer powered by **[Blood](https://github.com/anomalyco/blood)** by `anomalyco/blood`.
- Licensed under **[GPL-3.0-or-later](../LICENSE)**.
