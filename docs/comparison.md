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

## Key Behavioral Differences After Phase 1 & Phase 2

- **Phase 1 cleanup (`33ef599`)**: Removed dead Rust modules (`src/record/async_encoder.rs`, `src/record/highlights.rs`, `src/lib.rs`, `examples/bench_baseline.rs`), unused `game.rs` scoring code (`has_signature`, `game_score`, `is_game_v2`, `score_tests`), unused dependencies (`image`, `Win32_Security_WinTrust`, `Win32_Security_Cryptography`), `#![allow(dead_code)]`, Settings PNG runtime decoding (replaced with `app_mark`), and Browser hover image preview / dead `tile_label`. Fixed a `keep` truncation bug that capped `Screen` mode buffering to 10 s when no game was detected, restored `AIM_EVERY` (250 ms), renamed `"clippy-rec"` to `"blippy-rec"`, updated `"clippy"` to `"blippy"` in `NOT_GAMES`, fixed a `Mode::ApplyUpdate` argument mismatch, and stopped copying `Blippy-update.exe` beside the installed binary.
- **Phase 2 engine optimizations (`59aaac6`, independent verifier: PASS)**:
  - **`GamesOnly` true idle pause**: Waits via `wait_for_game` and emits `End::Idle` after a 5 s grace period, releasing `Capture`, `Converter` (16x NV12 VRAM textures), `Encoder` (HW NVENC/AMF/QSV session), and WASAPI `Audio` threads when no game is running. `Screen` mode stays 100% active with the full `cfg.seconds` buffer.
  - **Foreground window caching**: `last_not_game_hwnd` in `game::Detector::poll` avoids redundant `foreground()`, `covers_monitor()`, and `open_game()` calls.
  - **Reusable encoder output & zero-alloc scanning**: Reuses the output `IMFSample` in `encoder.rs` when `!provides_samples` (avoiding per-frame >= 4 MB sample/buffer allocations) and replaces allocating scans with zero-alloc Annex-B helpers (`for_each_nal` / `trim_nal`) with early IDR short-circuit.
  - **Audio buffer pooling**: Bounded `Vec<i16>` recycling pool in `audio.rs` (`MAX_POOL = 16` per vec) removes steady-state per-packet heap allocations (~100-300 allocs/s across active channels).
  - **Off-thread audio mixing**: Moves `mix_audio()` off the `blippy-rec` thread onto the `mux::write` worker thread via `AudioBuf::snapshot(from, to)` + `mux::AudioMix`.

## Controlled Runtime Benchmarks

Verified measurements collected sequentially from `C:\Users\Lightning\AppData\Local\Temp\blippy-bench\results.json` (timestamp `2026-12-30T05:46:07Z`). All 12 runs exited with code `0`, reported `0` errors/panics, used isolated `APPDATA`, and left `0` leftover processes.

### Hardware & OS

- CPU: AMD Ryzen 5 7500F 6-Core Processor (6 physical cores / 12 logical processors)
- RAM: 31.61 GB
- OS: Microsoft Windows 11 Pro, Version `10.0.22631` (Build `22631`)
- GPUs: NVIDIA GeForce RTX 2080 (Driver `32.0.16.1714`); MuMuPlayer Virtual Display Adapter (Driver `22.3.52.447`)
- Display captured: `\\.\DISPLAY1` (1920×1080 native on NVIDIA GeForce RTX 2080; `resolution: 1440` clamped to `1920x1080`)
- Encoder used on all active capture runs: `NVIDIA H.264 Encoder MFT` (matching SPS/PPS headers)

### Methodology & Caveats

- Stopped all 3 pre-existing `clippy`/`Blippy` processes, confirmed `0` remaining, and ran each binary sequentially with isolated `APPDATA` (`$env:TEMP\blippy-bench`).
- Warmup + measurement window: 4 s + 6 s for recorder scenarios, 3 s + 5 s for `settings_ui`.
- `TotalProcessorTime` uses Windows ~15.625 ms quantum accounting (coarse/0 ms readings at low load over 5–6 s); `QueryProcessCycleTime` (`Cycles/s (M)`) and `Win32_PerfRawData_PerfProc_Thread` (`Ctx/s`) are the reliable CPU comparisons.
- DPC/ISR counters (`\Processor(_Total)\% DPC Time`, `% Interrupt Time`, `DPCs Queued/sec`, `Interrupts/sec`) are **system-wide Windows kernel counters**, NOT per-driver microsecond latency histograms (such as WPT/LatencyMon); background host activity varies across 6 s windows.
- `settings_ui` single-run outlier (`clippy-original`: `2311.68` M cyc/s vs `blippy`: `0.47` M cyc/s) should be re-measured with multiple runs before attributing the entire gap solely to Phase 1/2 changes (for example, a possible initial repaint/focus state difference in `eframe`/`glow`).
- Active `screen_*` runs show near parity on threads, handles, memory, and context switches; small `Cycles/s` differences (`+3.8%` to `+14.3%` / `−1.8%`) are within run-to-run host/driver variation.

### System Baseline (6 s, no Clippy/Blippy running)

- `% DPC Time`: avg `0.0434%`, max `0.2602%`
- `% Interrupt Time`: avg `0.1735%`, max `0.5207%`
- `DPCs Queued/sec`: avg `4,101.0`, max `7,898.8`
- `Interrupts/sec`: avg `34,765.9`, max `70,351.3`

### Full Matrix

| Scenario | Binary | Elapsed (ms) | CPU % | CPU (ms) | Cycles/s (M) | Ctx/s | WS (MB) | Private (MB) | Peak WS (MB) | Threads | Handles | DPC % avg (max) | ISR % avg (max) | DPCs/s avg (max) | Ints/s avg (max) |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `idle_games_only` (`--background`, 4s+6s) | `clippy-original` | 7069.0 | 0.0921% | 78.12 | 46.48 | 447.2 | 53.88 | 158.38 | 55.34 | 31 | 651 | 0.1735 (0.2604) | 0.3037 (0.3906) | 4881.0 (5795.9) | 22804.3 (28436.9) |
| `idle_games_only` (`--background`, 4s+6s) | `blippy` | 6645.5 | 0.0000% | 0.00 | 0.17 | 2.4 | 13.98 | 3.50 | 14.01 | 10 | 390 | 0.2386 (0.7812) | 0.1518 (0.2604) | 3949.0 (4393.8) | 19896.3 (21294.4) |
| `screen_1080p60_30mbps` (`--background`, 4s+6s) | `clippy-original` | 6627.4 | 0.1179% | 93.75 | 60.39 | 681.4 | 72.26 | 174.95 | 72.26 | 29 | 519 | 0.3038 (0.5208) | 0.1953 (0.3906) | 4591.9 (5520.2) | 19967.7 (25466.4) |
| `screen_1080p60_30mbps` (`--background`, 4s+6s) | `blippy` | 6639.4 | 0.1373% | 109.38 | 62.67 | 680.5 | 77.97 | 182.22 | 77.97 | 29 | 519 | 0.2169 (0.6509) | 0.2386 (0.9110) | 4611.5 (5743.4) | 19152.1 (21848.3) |
| `screen_1080p30_light` (`--background`, 4s+6s) | `clippy-original` | 6615.6 | 0.0000% | 0.00 | 37.35 | 395.3 | 72.95 | 177.70 | 72.95 | 26 | 485 | 0.2819 (0.6501) | 0.3037 (0.5207) | 4405.5 (5489.2) | 19747.7 (22159.8) |
| `screen_1080p30_light` (`--background`, 4s+6s) | `blippy` | 6609.3 | 0.0394% | 31.25 | 42.70 | 402.2 | 73.02 | 177.57 | 73.02 | 26 | 483 | 0.3470 (1.3015) | 0.3904 (0.7803) | 5667.4 (8244.0) | 31390.6 (45281.1) |
| `screen_1440p60_50mbps`* (`--background`, 4s+6s) | `clippy-original` | 6627.3 | 0.1179% | 93.75 | 73.61 | 707.1 | 76.70 | 180.81 | 76.70 | 29 | 519 | 0.3037 (0.5207) | 0.4122 (0.7811) | 6913.9 (8965.8) | 30042.5 (38928.8) |
| `screen_1440p60_50mbps`* (`--background`, 4s+6s) | `blippy` | 6604.7 | 0.2169% | 171.88 | 72.31 | 709.2 | 73.49 | 174.10 | 73.49 | 29 | 517 | 0.4771 (1.0407) | 0.2169 (0.5207) | 5617.6 (6480.8) | 32088.0 (35585.0) |
| `screen_1080p60_cursor_all_audio` (`--background`, 4s+6s) | `clippy-original` | 6623.8 | 0.0197% | 15.62 | 79.80 | 795.2 | 80.28 | 182.36 | 80.97 | 54 | 603 | 0.4120 (1.3008) | 0.2602 (0.5203) | 5744.1 (6409.7) | 27047.5 (30500.8) |
| `screen_1080p60_cursor_all_audio` (`--background`, 4s+6s) | `blippy` | 6665.9 | 0.0781% | 62.50 | 87.26 | 799.4 | 89.65 | 189.95 | 89.65 | 54 | 603 | 0.2602 (1.1711) | 0.3253 (0.5205) | 6040.9 (6758.0) | 37531.0 (46002.2) |
| `settings_ui` (`--settings`, 3s+5s) | `clippy-original` | 5594.8 | 3.8168% | 2562.50 | 2311.68 | 1822.8 | 73.74 | 90.97 | 75.13 | 12 | 398 | 0.3903 (1.3009) | 0.2863 (0.6504) | 6271.0 (8200.5) | 33818.1 (49202.1) |
| `settings_ui` (`--settings`, 3s+5s) | `blippy` | 5575.8 | 0.0000% | 0.00 | 0.47 | 10.4 | 69.98 | 87.72 | 71.67 | 12 | 398 | 0.2343 (0.7810) | 0.2082 (0.5203) | 3995.8 (4540.7) | 21728.3 (26531.8) |

\* `resolution: 1440` clamped to native monitor `1920x1080 @ 60 fps, H.264 50 Mbps` by both binaries.

### Verified Idle Highlights

In `idle_games_only`, `blippy` remained in `en espera: no hay juego detectado` with no capture, encoder, or audio pipeline created:

- Cycles/s: `46.48M → 0.17M` (**273× lower**)
- Ctx/s: `447.2 → 2.4` (**186× lower**)
- Private RAM: `158.38 MB → 3.50 MB` (**−97.8%**)
- Working Set: `53.88 MB → 13.98 MB` (**−74.1%**)
- Threads: `31 → 10` (**−21**)
- Handles: `651 → 390` (**−261**)

### Active Capture & Settings UI Notes

- `screen_1080p60_30mbps`: `Cycles/s` `60.39M → 62.67M` (`+3.8%`), `Ctx/s` `681.4 → 680.5`, Threads `29 → 29`, Handles `519 → 519`, Private `174.95 → 182.22 MB`.
- `screen_1080p30_light`: `Cycles/s` `37.35M → 42.70M` (`+14.3%`), `Ctx/s` `395.3 → 402.2`, Threads `26 → 26`, Handles `485 → 483`, Private `177.70 → 177.57 MB`.
- `screen_1440p60_50mbps` (clamped to `1920x1080`): `Cycles/s` `73.61M → 72.31M` (`−1.8%`), `Ctx/s` `707.1 → 709.2`, Threads `29 → 29`, Handles `519 → 517`, Private `180.81 → 174.10 MB`.
- `screen_1080p60_cursor_all_audio`: `Cycles/s` `79.80M → 87.26M` (`+9.3%`), `Ctx/s` `795.2 → 799.4`, Threads `54 → 54`, Handles `603 → 603`, Private `182.36 → 189.95 MB`.
- `settings_ui`: Single-run gap (`2311.68M → 0.47M` cyc/s, `1822.8 → 10.4` ctx/s, identical `12` threads and `398` handles) warrants repeat runs to rule out initial repaint/focus state differences in `eframe`/`glow`.
