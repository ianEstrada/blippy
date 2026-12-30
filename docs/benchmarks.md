# Benchmarks — Blippy

All previous micro-benchmark tables (`0.21-0.42 ns`, `1000x` speedups) and resource-usage estimates (`~180 MB vs ~70 MB`, `~12% vs ~5% CPU`, `~140 ms vs ~45 ms` cold start) have been removed. Those micro-benchmarks were unverified/constant-folded (and `examples/bench_baseline.rs` was removed in Phase 1). Only verified measurements are recorded below.

## Binary Size, Test, and Lint Measurements

Environment: `rustc 1.100.1`, `cargo 1.100.1`, `--release` (LTO, `codegen-units=1`, `panic=abort`, `strip=true`).

| Target | Exe Size (Bytes) | Exe Size (MB) | vs Clippy `0.5.1` | vs Blippy Baseline | `cargo test` | `cargo clippy` |
|--------|------------------|---------------|-------------------|--------------------|--------------|----------------|
| `clippy-original` (`0.5.1`) | `3,837,440` | `3.66` | — | `-34,816` B | `0 passed; 0 failed` | `0 warnings` |
| Blippy `0.0.1` baseline (`c471b55` + uncommitted `recorder.rs`) | `3,872,256` | `3.69` | `+34,816` B (`+0.91%`) | — | `14 passed; 0 failed` (duplicated via `lib.rs` + `main.rs`, dead code tests) | `2 warnings` (`examples/bench_baseline.rs`; `#![allow(dead_code)]` active in `src/main.rs` & `src/lib.rs`) |
| Blippy Phase 1 cleanup (`33ef599`) | `3,846,144` | `3.67` | `+8,704` B | `-26,112` B | `0 passed; 0 failed` | `0 warnings` (`--all-targets -- -D warnings`) |
| Blippy Phase 2 optimizations (`59aaac6`) | `3,854,336` | `3.68` | `+16,896` B | `-17,920` B | `9 passed; 0 failed` | `0 warnings` (`--all-targets -- -D warnings`) |
| Blippy Phase C hybrid (`f8e4fe7`, + `blippy_mp4_mux.dll` `107,008` B / `104.50` KB) | `3,905,536` | `3.72` | `+68,096` B (`+1.77%`, exe only) | `+33,280` B (exe only) | `14 passed; 0 failed` (incl. `blood_mp4_mux_produces_valid_boxes`) | `0 warnings` (`--all-targets -- -D warnings`; `cargo check --features devtools` exit `0`) |

Combined release footprint at `f8e4fe7`: `4,012,544` B (`3.83` MB = `blippy.exe` + `blippy_mp4_mux.dll`).

## Structural Changes by Phase

- **Phase 2 (`59aaac6`, verifier: PASS)**: `GamesOnly` idle pause (`wait_for_game` + `End::Idle` after 5 s), `last_not_game_hwnd` foreground cache, reusable output `IMFSample` when `!provides_samples` + zero-alloc Annex-B scanning (`for_each_nal` / `trim_nal`), bounded `Vec<i16>` audio recycling pool (`MAX_POOL = 16`), and off-thread `mix_audio()` on `mux::write` via `AudioBuf::snapshot(from, to)` + `mux::AudioMix`.
- **Phase A (`08c49b8`, verifier: PASS)**: VFR on-change capture (`dirty` + 50 ms idle cap + `FEED_EVERY = 4 ms`), `SetWinEventHook(EVENT_SYSTEM_FOREGROUND)`, single-thread WASAPI `AudioHub` (`WaitForMultipleObjects`), and `CREATE_NO_WINDOW`.
- **Phase B (`aed1c8f`, verifier caught partial-file cleanup, fixed & verified)**: Zero-alloc Blood ISO BMFF MP4 muxer `cdylib` (`blood/mp4_mux`, `@budget(max_heap_allocs: 0)`) + `build.rs` + `src/record/mux.rs` bridge with `IMFSinkWriter` fallback.
- **Phase C (`f8e4fe7`, verifier caught NV12 `Converter` drop order, fixed & verified)**: Self-contained Direct NVENC C11 host (`native/nvenc_host.{h,c}`, ABI v12.1 verified on driver API 13.1 / RTX 2080) with 32-slot COM `AddRef`/`Release` texture cache and BGRA direct path bypassing `ID3D11VideoProcessor`/16× NV12 (NV12 fallback when scaling/rotating/stretching), bypassing Media Foundation MFT on NVIDIA.

## Controlled Runtime Benchmarks v2 (Current — `f8e4fe7`)

Source: `C:\Users\Lightning\AppData\Local\Temp\blippy-bench-v2\results.json` (timestamp `2026-12-30T06:29:07Z`). Exit code `0`, `0` errors/panics, isolated `APPDATA`, and `0` leftover processes.

### Hardware & OS

- CPU: AMD Ryzen 5 7500F 6-Core Processor (6 physical cores / 12 logical processors)
- RAM: 31.61 GB
- OS: Microsoft Windows 11 Pro, Version `10.0.22631` (Build `22631`)
- GPUs: NVIDIA GeForce RTX 2080 (Driver `32.0.16.1714`); MuMuPlayer Virtual Display Adapter (Driver `22.3.52.447`)
- Display captured: `\\.\DISPLAY1` (1920×1080 native on NVIDIA GeForce RTX 2080; `resolution: 1440` clamped to `1920x1080`)
- Encoders used on active runs: `clippy-original` used `NVIDIA H.264 Encoder MFT`; `blippy` used `NVENC directo (BGRA)`.

### Methodology & Caveats

- Single-run sequential measurements with isolated `APPDATA` (`$env:TEMP\blippy-bench-v2`); warmup + measurement window: 4 s + 6 s for recorder scenarios, 3 s + 5 s for `settings_ui`.
- `TotalProcessorTime` uses Windows ~15.625 ms quantum accounting (coarse/0 ms readings over 5–6 s at low load); `QueryProcessCycleTime` (`Cycles/s (M)`) and `Ctx/s` are the reliable CPU comparisons.
- DPC/ISR counters (`% DPC Time`, `% Interrupt Time`, `DPCs/s`, `Ints/s`) are **system-wide Windows kernel counters**, not per-driver microsecond latency histograms (such as WPT/LatencyMon).
- `screen_1080p60_cursor_all_audio` recorded `+9` threads (`40→49`) in this single run; repeat runs are needed to separate host/driver audio-device variance from thread-pool differences.
- `settings_ui` (`116.21 → 0.61` M cyc/s) is a single-run outlier check target; multi-run re-measurement is recommended before attributing the full delta solely to Blippy changes.

### System Baseline (6 s, no Clippy/Blippy running)

- `% DPC Time`: avg `0.1301%`, max `0.7808%`
- `% Interrupt Time`: avg `0.1735%`, max `0.5204%`
- `DPCs/s`: avg `3,541.5` (max `3,609.7`)
- `Ints/s`: avg `24,683.1` (max `28,610.8`)

### Full Matrix (v2)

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

### Deltas (v2: `blippy` `f8e4fe7` vs `clippy-original` `0.5.1`)

- `idle_games_only`: Cycles/s `-99.8%` (`433×` lower), Ctx/s `-99.6%` (`226×` lower), WS `-74.9%`, Private `-97.9%`, Threads `-21` (`31→10`), Handles `-261` (`651→390`).
- `screen_1080p60_30mbps`: Cycles/s `-33.8%`, Ctx/s `-38.3%`, WS `-14.5%`, Private `-17.5%`, Threads `-2` (`27→25`), Handles `-57` (`515→458`).
- `screen_1080p30_light`: Cycles/s `-19.9%`, Ctx/s `-30.1%`, WS `-9.2%`, Private `-15.4%`, Threads `-2` (`26→24`), Handles `-69` (`483→414`).
- `screen_1440p60_50mbps`: Cycles/s `-37.3%`, Ctx/s `-43.7%`, WS `+7.3%`, Private `-6.6%`, Threads `-1` (`27→26`), Handles `-55` (`515→460`).
- `screen_1080p60_cursor_all_audio`: Cycles/s `-20.5%`, Ctx/s `-25.7%`, WS `-27.7%`, Private `-23.0%`, Threads `+9` (`40→49`), Handles `-21` (`561→540`).
- `settings_ui`: Cycles/s `-99.5%`, Ctx/s `-89.8%`, WS `-3.9%`, Private `-2.3%`, Threads `0`, Handles `0`.

### Live End-to-End Save Smoke Tests (`blippy` `f8e4fe7`, RTX 2080)

- `screen_1080p60_30mbps_with_audio`: `encoder: NVENC directo (BGRA)`, `190 cuadros en 3.9 s (48.1 por segundo)`, `mux: blood mp4_mux (video+aac)`, saved `2,249,540` B MP4 in same second (`22:29:40`).
- `screen_1080p60_30mbps_video_only`: `encoder: NVENC directo (BGRA)`, `220 cuadros en 3.9 s (56.7 por segundo)`, `mux: blood mp4_mux (video-only)`, saved `2,181,865` B MP4 in same second (`22:29:50`).

## Historical Reference: Controlled Runtime Benchmarks v1 (`59aaac6` / `b4945f8`)

Pre-Phase A/B/C baseline (both binaries used `NVIDIA H.264 Encoder MFT`). Source: `C:\Users\Lightning\AppData\Local\Temp\blippy-bench\results.json` (timestamp `2026-12-30T05:46:07Z`), 12 runs, exit `0`, `0` errors/panics, `0` leftover processes.

### System Baseline (v1, 6 s)

- `% DPC Time`: avg `0.0434%`, max `0.2602%`
- `% Interrupt Time`: avg `0.1735%`, max `0.5207%`
- `DPCs Queued/sec`: avg `4,101.0`, max `7,898.8`
- `Interrupts/sec`: avg `34,765.9`, max `70,351.3`

### Full Matrix (v1)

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

In `idle_games_only`, `blippy` stayed in `en espera: no hay juego detectado` with no capture, encoder, or audio pipeline created:

- Cycles/s: `46.48M → 0.17M` (**273× lower**)
- Ctx/s: `447.2 → 2.4` (**186× lower**)
- Private RAM: `158.38 MB → 3.50 MB` (**−97.8%**)
- Working Set: `53.88 MB → 13.98 MB` (**−74.1%**)
- Threads: `31 → 10` (**−21**)
- Handles: `651 → 390` (**−261**)

### Active Capture & Settings UI Summary

- Active `screen_*` scenarios show near parity on threads, handles, memory, and context switches; `Cycles/s` deltas (`+3.8%` to `+14.3%` / `−1.8%`) fall within run-to-run host/driver variation.
- `settings_ui` single-run outlier (`2311.68M → 0.47M` cyc/s, `1822.8 → 10.4` ctx/s, identical `12` threads and `398` handles) needs multi-run re-measurement before attributing the full gap to Phase 1/2 changes.

## Blood Windows Spike Measurements

Toolchain: `blood 0.0.26 (#2be6ca2d, store vintage #33f2e756)` at `C:\Users\Lightning\AppData\Local\Programs\Blood\bin\blood.exe`, `clang 23.1.7`, `lld-link 23.1.7`, VS 2022 Build Tools.

| Check | Result |
|-------|--------|
| `clippy_config` (`blood check`, `blood test`) | `check` ok, `test` `11/11` |
| `idle` (`blood check`, `blood test`) | `check` ok, `test` `9/9` |
| `highlights` (`blood check`, `blood test`) | `check` ok, `test` `10/10` |
| `blood build clippy_config --emit cdylib --emit-header` | `test_cfg.dll`: `65,536` B (`64` KB, clean UCRT-only DLL), `.lib`: `2,700` B, `.h`: `1,629` B |
| `run_proof_windows.ps1` | Not run (`pwsh` 7 is not installed locally) |

Note: Latest GitHub release `v0.0.27` includes `blood-0.0.27-windows-x86_64.zip`, which was not installed during this spike.
