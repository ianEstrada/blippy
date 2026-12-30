# Performance Comparison — Clippy vs Blippy

All previous claims in this document (such as `70 MB vs 180 MB` RAM, `~0% CPU`, `GPU mux`, and idle buffer reduction from 30 s to 10 s) were unverified projections and have been removed. This document contains only verified build outputs and explicitly caveated runtime observations.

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

## Runtime Benchmark Caveat

A controlled 3-second idle spawn benchmark was **skipped** because pre-existing `Blippy`, `clippy`, and `Clippy` processes were already running on the machine.

An uncontrolled point-in-time snapshot was observed during baseline (unknown uptime, config, and active window state — **not** an apples-to-apples comparison):

| Process | PID | Path | Working Set | Private Memory | Threads |
|---------|-----|------|-------------|----------------|---------|
| `clippy` | 11840 | `clippy-original\target\release\clippy.exe` | `65.19` MB | `81.38` MB | `6` |
| `Blippy` | 1800 | `C:\Program Files\Blippy\Blippy.exe` | `87.84` MB | `190.05` MB | `25` |
| `Clippy` | 13392 | `C:\Users\Lightning\Documents\Clippy.exe` | `125.46` MB | `231.14` MB | `49` |

Re-run controlled idle and active measurements only after closing all existing recorder instances and using identical configs and capture states.
