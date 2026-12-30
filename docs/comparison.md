# Performance Comparison — Clippy vs Blippy

All previous unverified claims in this document (such as `70 MB vs 180 MB` RAM, `~0% CPU`, `GPU mux`, and idle buffer reduction from 30 s to 10 s) were projections and have been removed. This document contains only verified build outputs and controlled runtime benchmark measurements with explicit methodology caveats.

## Build Configuration

All builds below were compiled with identical release settings:

- Toolchain: `rustc 1.100.1`, `cargo 1.100.1`
- Profile: `--release` (LTO, `codegen-units=1`, `panic=abort`, `strip=true`)

## Verified Build, Test, and Lint Comparison

| Build | Exe Size (Bytes) | Exe Size (MB) | Delta vs Clippy `0.5.1` | Delta vs Blippy Baseline | `cargo test` | `cargo clippy` |
|-------|------------------|---------------|-------------------------|--------------------------|--------------|----------------|
| `clippy-original` (upstream Clippy `0.5.1`) | `3,837,440` | `3.66` | baseline | `-34,816` B | `0 passed; 0 failed` | `0 warnings` (`--all-targets`) |
| Blippy `0.0.1` baseline (`c471b55` + uncommitted `recorder.rs`) | `3,872,256` | `3.69` | `+34,816` B (`+0.91%`) | baseline | `14 passed; 0 failed` (duplicated via `lib.rs` + `main.rs`, testing dead `highlights`/`game_score` code) | `2 warnings` in `examples/bench_baseline.rs` (`#![allow(dead_code)]` suppressed warnings in `src/main.rs` & `src/lib.rs`) |
| Blippy Phase 1 cleanup (`33ef599`) | `3,846,144` | `3.67` | `+8,704` B | `-26,112` B | `0 passed; 0 failed` | `0 warnings` (`--all-targets -- -D warnings`) |
| Blippy Phase 2 engine optimizations (`59aaac6`) | `3,854,336` | `3.68` | `+16,896` B | `-17,920` B | `9 passed; 0 failed` | `0 warnings` (`--all-targets -- -D warnings`) |
| Blippy Phase C hybrid (`f8e4fe7`, + `blippy_mp4_mux.dll` `107,008` B / `104.50` KB) | `3,905,536` | `3.72` | `+68,096` B (`+1.77%`, exe only) | `+33,280` B (exe only) | `14 passed; 0 failed` (incl. `blood_mp4_mux_produces_valid_boxes`) | `0 warnings` (`--all-targets -- -D warnings`; `cargo check --features devtools` exit `0`) |

Combined release footprint at `f8e4fe7`: `4,012,544` B (`3.83` MB = `blippy.exe` + `blippy_mp4_mux.dll`).

## Key Behavioral Differences (Phases 1–2 & A–C)

- **Phase 1 cleanup (`33ef599`)**: Removed dead Rust modules (`src/record/async_encoder.rs`, `src/record/highlights.rs`, `src/lib.rs`, `examples/bench_baseline.rs`), unused `game.rs` scoring code (`has_signature`, `game_score`, `is_game_v2`, `score_tests`), unused dependencies (`image`, `Win32_Security_WinTrust`, `Win32_Security_Cryptography`), `#![allow(dead_code)]`, Settings PNG runtime decoding (replaced with `app_mark`), and Browser hover image preview / dead `tile_label`. Fixed a `keep` truncation bug that capped `Screen` mode buffering to 10 s when no game was detected, restored `AIM_EVERY` (250 ms), renamed `"clippy-rec"` to `"blippy-rec"`, updated `"clippy"` to `"blippy"` in `NOT_GAMES`, fixed a `Mode::ApplyUpdate` argument mismatch, and stopped copying `Blippy-update.exe` beside the installed binary.
- **Phase 2 engine optimizations (`59aaac6`, verifier: PASS)**:
  - **`GamesOnly` true idle pause**: Waits via `wait_for_game` and emits `End::Idle` after a 5 s grace period, releasing `Capture`, `Converter` (16x NV12 VRAM textures), `Encoder` (HW NVENC/AMF/QSV session), and WASAPI `Audio` threads when no game is running. `Screen` mode stays 100% active with the full `cfg.seconds` buffer.
  - **Foreground window caching**: `last_not_game_hwnd` in `game::Detector::poll` avoids redundant `foreground()`, `covers_monitor()`, and `open_game()` calls.
  - **Reusable encoder output & zero-alloc scanning**: Reuses the output `IMFSample` in `encoder.rs` when `!provides_samples` (avoiding per-frame >= 4 MB sample/buffer allocations) and replaces allocating scans with zero-alloc Annex-B helpers (`for_each_nal` / `trim_nal`) with early IDR short-circuit.
  - **Audio buffer pooling**: Bounded `Vec<i16>` recycling pool in `audio.rs` (`MAX_POOL = 16` per vec) removes steady-state per-packet heap allocations (~100-300 allocs/s across active channels).
  - **Off-thread audio mixing**: Moves `mix_audio()` off the `blippy-rec` thread onto the `mux::write` worker thread via `AudioBuf::snapshot(from, to)` + `mux::AudioMix`.
- **Phase A (`08c49b8`, verifier: PASS)**: VFR on-change capture (`dirty` flag + 50 ms idle cap + `FEED_EVERY = 4 ms`), event-driven foreground detection via `SetWinEventHook(EVENT_SYSTEM_FOREGROUND)`, single-thread WASAPI `AudioHub` using `WaitForMultipleObjects`, and `CREATE_NO_WINDOW` for child spawns.
- **Phase B (`aed1c8f`, verifier caught partial-file cleanup, fixed & verified)**: Zero-alloc Blood ISO BMFF MP4 muxer `cdylib` (`blood/mp4_mux`, `@budget(max_heap_allocs: 0)`) integrated via `build.rs` and `src/record/mux.rs` with `IMFSinkWriter` fallback.
- **Phase C (`f8e4fe7`, verifier caught NV12 `Converter` drop order, fixed & verified)**: Self-contained Direct NVENC C11 host (`native/nvenc_host.{h,c}`, ABI v12.1 verified on driver API 13.1 / RTX 2080) with a 32-slot COM `AddRef`/`Release` texture cache. BGRA direct input bypasses `ID3D11VideoProcessor` and the 16× NV12 texture pool (falling back to NV12 when scaling, rotating, or stretching), bypassing Media Foundation MFT on NVIDIA.

## Controlled Runtime Benchmarks (v2 — `clippy-original` vs `blippy` `f8e4fe7`)

Verified measurements collected sequentially from `C:\Users\Lightning\AppData\Local\Temp\blippy-bench-v2\results.json` (timestamp `2026-12-30T06:29:07Z`). Exit code `0`, `0` errors/panics, isolated `APPDATA`, and `0` leftover processes. Earlier Phase 2 v1 measurements (`b4945f8`) are retained in [benchmarks.md](benchmarks.md).

### Hardware & OS

- CPU: AMD Ryzen 5 7500F 6-Core Processor (6 physical cores / 12 logical processors)
- RAM: 31.61 GB
- OS: Microsoft Windows 11 Pro, Version `10.0.22631` (Build `22631`)
- GPUs: NVIDIA GeForce RTX 2080 (Driver `32.0.16.1714`); MuMuPlayer Virtual Display Adapter (Driver `22.3.52.447`)
- Display captured: `\\.\DISPLAY1` (1920×1080 native on NVIDIA GeForce RTX 2080; `resolution: 1440` clamped to `1920x1080`)
- Encoders used on active runs: `clippy-original` used `NVIDIA H.264 Encoder MFT`; `blippy` used `NVENC directo (BGRA)`.

### Methodology & Caveats

- Single-run sequential measurements with isolated `APPDATA` (`$env:TEMP\blippy-bench-v2`).
- Warmup + measurement window: 4 s + 6 s for recorder scenarios, 3 s + 5 s for `settings_ui`.
- `TotalProcessorTime` uses Windows ~15.625 ms quantum accounting (coarse/0 ms readings over 5–6 s at low load); `QueryProcessCycleTime` (`Cycles/s (M)`) and `Ctx/s` are the reliable CPU comparisons.
- DPC/ISR counters (`% DPC Time`, `% Interrupt Time`, `DPCs/s`, `Ints/s`) are **system-wide Windows kernel counters**, not per-driver microsecond latency histograms (such as WPT/LatencyMon), so background host activity causes run-to-run variation.
- `screen_1080p60_cursor_all_audio` showed `+9` threads (`40→49`) in this single run; repeat runs are needed to separate host/driver audio-device variance from `AudioHub`/NVENC thread pools.
- `settings_ui` single-run gap (`116.21 → 0.61` M cyc/s) is a single-run outlier check target; multi-run re-measurement is recommended before attributing the full delta solely to Blippy changes.

### System Baseline (6 s, no Clippy/Blippy running)

- `% DPC Time`: avg `0.1301%`, max `0.7808%`
- `% Interrupt Time`: avg `0.1735%`, max `0.5204%`
- `DPCs/s`: avg `3,541.5` (max `3,609.7`)
- `Ints/s`: avg `24,683.1` (max `28,610.8`)

### Full Matrix (Benchmark v2)

| Scenario | Binary | CPU % | CPU (ms) | Cycles/s (M) | Ctx/s | WS (MB) | Private (MB) | Peak WS (MB) | Threads | Handles | DPC % avg (max) | ISR % avg (max) | DPCs/s | Ints/s |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `idle_games_only` (4s+6s) | `clippy-original` | 0.0867% | 62.50 | 65.02 | 678.8 | 55.84 | 164.35 | 57.50 | 31 | 651 | 0.0434 (0.1302) | 0.1952 (0.2603) | 4802.4 | 27078.4 |
| `idle_games_only` (4s+6s) | `blippy` | 0.0000% | 0.00 | 0.15 | 3.0 | 14.00 | 3.52 | 14.04 | 10 | 390 | 0.2169 (0.9108) | 0.1518 (0.3903) | 4245.7 | 26020.8 |
| `screen_1080p60_30mbps` (4s+6s) | `clippy-original` | 0.1085% | 78.12 | 106.69 | 872.7 | 106.21 | 212.08 | 106.21 | 27 | 515 | 0.2386 (0.5208) | 0.3254 (0.9114) | 6584.5 | 34096.0 |
| `screen_1080p60_30mbps` (4s+6s) | `blippy` | 0.1301% | 93.75 | 70.64 | 538.6 | 90.84 | 174.96 | 90.84 | 25 | 458 | 0.2820 (0.7806) | 0.3254 (0.5207) | 5648.4 | 28322.2 |
| `screen_1080p30_light` (4s+6s) | `clippy-original` | 0.0651% | 46.88 | 54.82 | 437.2 | 84.29 | 188.71 | 84.29 | 26 | 483 | 0.2820 (0.6510) | 0.3905 (0.6510) | 5184.7 | 29250.9 |
| `screen_1080p30_light` (4s+6s) | `blippy` | 0.0651% | 46.88 | 43.92 | 305.5 | 76.55 | 159.65 | 76.55 | 24 | 414 | 0.2603 (0.7809) | 0.2169 (0.5207) | 5518.7 | 27745.4 |
| `screen_1440p60_50mbps`* (4s+6s) | `clippy-original` | 0.1084% | 78.12 | 103.09 | 865.4 | 92.36 | 195.79 | 92.36 | 27 | 515 | 0.3037 (1.1716) | 0.4121 (0.7806) | 6901.3 | 39465.8 |
| `screen_1440p60_50mbps`* (4s+6s) | `blippy` | 0.1518% | 109.38 | 64.67 | 486.8 | 99.10 | 182.81 | 99.10 | 26 | 460 | 0.1519 (0.7812) | 0.1952 (0.3905) | 5212.8 | 27408.6 |
| `screen_1080p60_cursor_all_audio` (4s+6s) | `clippy-original` | 0.1085% | 78.12 | 99.61 | 947.4 | 114.91 | 217.05 | 114.91 | 40 | 561 | 0.3038 (0.7812) | 0.4556 (1.0416) | 5427.0 | 27951.6 |
| `screen_1080p60_cursor_all_audio` (4s+6s) | `blippy` | 0.1952% | 140.62 | 79.19 | 704.1 | 83.12 | 167.11 | 84.29 | 49 | 540 | 0.3253 (1.0407) | 0.2820 (0.7811) | 5825.0 | 31096.6 |
| `settings_ui` (3s+5s) | `clippy-original` | 0.2603% | 156.25 | 116.21 | 115.7 | 73.36 | 89.51 | 73.41 | 12 | 398 | 0.1301 (0.2604) | 0.2863 (0.6508) | 3747.9 | 20770.4 |
| `settings_ui` (3s+5s) | `blippy` | 0.0000% | 0.00 | 0.61 | 11.8 | 70.49 | 87.49 | 71.77 | 12 | 398 | 0.0781 (0.2604) | 0.2083 (0.5208) | 3888.5 | 20462.1 |

\* `resolution: 1440` clamped to native monitor `1920x1080 @ 60 fps, H.264 50 Mbps` by both binaries.

### Deltas (`blippy` `f8e4fe7` vs `clippy-original` `0.5.1`)

- `idle_games_only`: Cycles/s `-99.8%` (`433×` lower), Ctx/s `-99.6%` (`226×` lower), WS `-74.9%`, Private `-97.9%`, Threads `-21` (`31→10`), Handles `-261` (`651→390`).
- `screen_1080p60_30mbps`: Cycles/s `-33.8%`, Ctx/s `-38.3%`, WS `-14.5%`, Private `-17.5%`, Threads `-2` (`27→25`), Handles `-57` (`515→458`).
- `screen_1080p30_light`: Cycles/s `-19.9%`, Ctx/s `-30.1%`, WS `-9.2%`, Private `-15.4%`, Threads `-2` (`26→24`), Handles `-69` (`483→414`).
- `screen_1440p60_50mbps`: Cycles/s `-37.3%`, Ctx/s `-43.7%`, WS `+7.3%`, Private `-6.6%`, Threads `-1` (`27→26`), Handles `-55` (`515→460`).
- `screen_1080p60_cursor_all_audio`: Cycles/s `-20.5%`, Ctx/s `-25.7%`, WS `-27.7%`, Private `-23.0%`, Threads `+9` (`40→49`), Handles `-21` (`561→540`).
- `settings_ui`: Cycles/s `-99.5%`, Ctx/s `-89.8%`, WS `-3.9%`, Private `-2.3%`, Threads `0`, Handles `0`.

### Live End-to-End Save Smoke Tests (`blippy` `f8e4fe7`, RTX 2080)

- `screen_1080p60_30mbps_with_audio`: `encoder: NVENC directo (BGRA)`, `190 cuadros en 3.9 s (48.1 por segundo)`, `mux: blood mp4_mux (video+aac)`, saved `2,249,540` B MP4 in same second (`22:29:40`).
- `screen_1080p60_30mbps_video_only`: `encoder: NVENC directo (BGRA)`, `220 cuadros en 3.9 s (56.7 por segundo)`, `mux: blood mp4_mux (video-only)`, saved `2,181,865` B MP4 in same second (`22:29:50`).
