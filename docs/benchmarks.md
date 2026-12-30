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

## Structural Allocation & Overhead Changes (Phase 2, `59aaac6`)

No controlled CPU/RAM benchmark harness was run against live captures. The verified code-level changes in `59aaac6` (independent verifier: **PASS**) are:

- `GamesOnly` idle pause (`wait_for_game` + `End::Idle` after 5 s grace period) releases `Capture`, `Converter` (16x NV12 VRAM textures), `Encoder` (HW NVENC/AMF/QSV session), and WASAPI `Audio` threads when no game runs; `Screen` mode remains active with full `cfg.seconds`.
- `game::Detector::poll` caches `last_not_game_hwnd` to skip duplicate `foreground()`, `covers_monitor()`, and `open_game()` calls.
- `encoder.rs` reuses its output `IMFSample` when `!provides_samples` (eliminating per-frame >= 4 MB sample/buffer allocations) and scans Annex-B streams with zero-alloc `for_each_nal` / `trim_nal` with early IDR short-circuit.
- `audio.rs` uses a bounded `Vec<i16>` recycling pool (`MAX_POOL = 16` per vec), eliminating steady-state per-packet heap allocations (~100-300 allocs/s across active channels).
- `mix_audio()` moved off the `blippy-rec` thread onto `mux::write` via `AudioBuf::snapshot(from, to)` + `mux::AudioMix`.

## Controlled Runtime Benchmark Status

- **Controlled 3-second idle spawn benchmark**: **Skipped** — pre-existing `Blippy`, `clippy`, and `Clippy` processes were already running on the host.
- **Uncontrolled point-in-time snapshot** (baseline session, unknown uptime/config/active window — **not** apples-to-apples):
  - `clippy` (PID 11840, `clippy-original\target\release\clippy.exe`): WS `65.19` MB, Private `81.38` MB, `6` threads
  - `Blippy` (PID 1800, `C:\Program Files\Blippy\Blippy.exe`): WS `87.84` MB, Private `190.05` MB, `25` threads
  - `Clippy` (PID 13392, `C:\Users\Lightning\Documents\Clippy.exe`): WS `125.46` MB, Private `231.14` MB, `49` threads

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
