# Architecture — Blippy

## Overview

Blippy is an instant replay recorder for Windows shipping as a single Rust binary (`3,854,336` B / `3.68` MB release build at `59aaac6`). The standalone `blood/` packages in this repository are **not** linked into the Rust binary.

```
┌──────────────────────────────────────────────────────────┐
│                 Shipping Rust Binary                     │
│  DXGI -> D3D11 -> NV12 -> MF H.264 encoder               │
│  WASAPI audio -> PCM 48 kHz -> AudioBuf snapshot         │
│  mux::write worker (off-thread mix_audio + AAC/MP4 mux)  │
│  game::Detector (foreground HWND caching)                │
│  UI (egui/eframe, settings, clip editor, i18n)           │
└──────────────────────────────────────────────────────────┘
                 (no FFI / build integration)
┌──────────────────────────────────────────────────────────┐
│          Standalone blood/* packages (11)                │
│  async_enc, buffer, clipcache, config, dist, game,       │
│  highlights, idle, mf, monitor, zero_copy                │
│  1,767 lines | 94 tests | 38 benches | 2 @export symbols │
│  0 Win32/COM/DXGI/D3D11/MF/WASAPI bindings               │
└──────────────────────────────────────────────────────────┘
```

## Shipping Engine (Rust)

- **Capture & conversion**: DXGI Desktop Duplication and D3D11 NV12 conversion (`Converter` holds 16x NV12 VRAM textures when active).
- **Encoding (`encoder.rs`)**: Hardware H.264 (NVENC/AMF/QSV) or CPU Media Foundation. Reuses its output `IMFSample` when `!provides_samples` (avoiding per-frame >= 4 MB allocations) and performs zero-alloc Annex-B scanning (`for_each_nal` / `trim_nal`) with early IDR short-circuit.
- **Audio (`audio.rs`)**: WASAPI capture with bounded `Vec<i16>` recycling pools (`MAX_POOL = 16` per vec) to avoid steady-state per-packet heap allocations (~100-300 allocs/s across active channels).
- **Recorder & Idle Pause (`recorder.rs`, `blippy-rec` thread)**:
  - In `GamesOnly` mode, waits via `wait_for_game` and emits `End::Idle` after a 5 s grace period, releasing `Capture`, `Converter`, `Encoder`, and WASAPI `Audio` threads when no game is running.
  - In `Screen` mode, capture stays 100% active with the full `cfg.seconds` buffer (the Phase 1 fix removed an erroneous 10 s cap when no game was detected).
- **Muxing (`mux::write` worker)**: `mix_audio()` runs off the `blippy-rec` thread using `AudioBuf::snapshot(from, to)` and `mux::AudioMix`.
- **Game Detection (`game.rs`)**: `game::Detector::poll` caches `last_not_game_hwnd` to skip duplicate `foreground()`, `covers_monitor()`, and `open_game()` calls. `NOT_GAMES` excludes `"blippy"`. Dead Authenticode/scoring helpers (`has_signature`, `game_score`, `is_game_v2`, `score_tests`) were removed in Phase 1.
- **UI (egui/eframe)**: Settings window (using `app_mark` instead of runtime PNG decoding) and clip editor/browser (heavy hover image preview and dead `tile_label` removed in Phase 1).
- **Updates**: `Mode::ApplyUpdate` argument mismatch fixed in Phase 1; installer no longer copies `Blippy-update.exe` beside the installed binary.

## Standalone Blood Packages (`blood/*`)

There are **11** standalone pure-logic packages under `clippy/blood/`:

- `async_enc`, `buffer`, `clipcache`, `config`, `dist`, `game`, `highlights`, `idle`, `mf`, `monitor`, `zero_copy`
- Totals: `1,767` lines, `94` tests, `38` benches, `2` `@export` symbols (`default_seconds`, `sanitize_fps_ffi`).
- Bindings: `0` Win32/COM/DXGI/D3D11/MediaFoundation/WASAPI bindings.
- Integration: `0` references from `src/`, `Cargo.toml`, or `build.rs`.

## Removed Dead Code (Phase 1, `33ef599`)

- `src/record/async_encoder.rs`, `src/record/highlights.rs`, `src/lib.rs`, `examples/bench_baseline.rs`
- `has_signature`, `game_score`, `is_game_v2`, `score_tests` in `game.rs`
- `image` dependency, `Win32_Security_WinTrust`, `Win32_Security_Cryptography`
- `#![allow(dead_code)]` suppressions

## Architecture Decision

Keep the optimized Rust engine for shipping. Pure-logic Blood `cdylib` compilation is viable, but Windows x86-64 Blood tooling and UI/ABI proofs are not yet ready to replace the Rust host or capture pipeline (see [migration.md](migration.md)).
