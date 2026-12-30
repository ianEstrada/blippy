# Architecture — Blippy

## Overview

Blippy is an instant replay recorder for Windows shipping at `f8e4fe7` as a hybrid binary: a Rust host (`3,905,536` B / `3.72` MB release build), a linked self-contained Direct NVENC C11 host (`native/nvenc_host.{h,c}`), and a linked zero-alloc Blood ISO BMFF MP4 muxer `cdylib` (`blippy_mp4_mux.dll`, `107,008` B / `104.50` KB, built from `blood/mp4_mux`). The other 11 standalone `clippy/blood/*` packages remain unlinked.

```
┌──────────────────────────────────────────────────────────────┐
│                 Shipping Hybrid Binary (`f8e4fe7`)           │
│  DXGI -> D3D11 -> BGRA direct (or NV12 fallback)             │
│  Direct NVENC C11 host (`native/nvenc_host.{h,c}`, ABI v12.1)│
│  (Media Foundation H.264 fallback on non-NVIDIA / errors)    │
│  Single-thread WASAPI AudioHub -> PCM 48 kHz -> snapshot     │
│  mux::write worker -> blood/mp4_mux (`blippy_mp4_mux.dll`)   │
│  (IMFSinkWriter fallback on error, partial-file cleanup)     │
│  game::Detector (SetWinEventHook EVENT_SYSTEM_FOREGROUND)    │
│  UI (egui/eframe, settings, clip editor, i18n)               │
└──────────────────────────────────────────────────────────────┘
              (11 standalone packages not linked)
┌──────────────────────────────────────────────────────────────┐
│          Standalone blood/* packages (11)                    │
│  async_enc, buffer, clipcache, config, dist, game,           │
│  highlights, idle, mf, monitor, zero_copy                    │
│  1,767 lines | 94 tests | 38 benches | 2 @export symbols     │
│  0 Win32/COM/DXGI/D3D11/MF/WASAPI bindings                   │
└──────────────────────────────────────────────────────────────┘
```

## Shipping Engine (`f8e4fe7`)

- **Capture & VFR (`recorder.rs`, `blippy-rec` thread)**: DXGI Desktop Duplication with VFR on-change capture (`dirty` flag + 50 ms idle cap + `FEED_EVERY = 4 ms`, Phase A `08c49b8`). `CREATE_NO_WINDOW` prevents console flashes for child processes.
- **Encoding (`encoder.rs` + `native/nvenc_host.{h,c}`, Phase C `f8e4fe7`)**:
  - **Direct NVENC C11 host**: Self-contained C11 host targeting ABI v12.1 (verified on driver API 13.1, RTX 2080) with a 32-slot COM `AddRef`/`Release` texture cache. BGRA direct input bypasses `ID3D11VideoProcessor` and the 16× NV12 texture pool; falls back to NV12 conversion when scaling, rotating, or stretching (NV12 `Converter` drop order fixed after verifier review).
  - **Media Foundation fallback**: Hardware/CPU MF encoder retained for non-NVIDIA GPUs or fallback paths; reuses its output `IMFSample` when `!provides_samples` and performs zero-alloc Annex-B scanning (`for_each_nal` / `trim_nal`) with early IDR short-circuit.
- **Audio (`audio.rs`, Phase 2 + Phase A `08c49b8`)**: Single-thread WASAPI `AudioHub` driven by `WaitForMultipleObjects`, plus bounded `Vec<i16>` recycling pools (`MAX_POOL = 16` per vec).
- **Idle Pause (`recorder.rs`, Phase 2 `59aaac6`)**:
  - In `GamesOnly` mode, waits via `wait_for_game` and emits `End::Idle` after a 5 s grace period, releasing `Capture`, `Converter`, `Encoder`, and WASAPI `Audio` resources when no game is running.
  - In `Screen` mode, capture stays active with the full `cfg.seconds` buffer (Phase 1 removed an erroneous 10 s cap).
- **Muxing (`src/record/mux.rs` + `blood/mp4_mux`, Phase B `aed1c8f`)**: `mix_audio()` runs off the `blippy-rec` thread via `AudioBuf::snapshot(from, to)` + `mux::AudioMix`. Video/AAC MP4 muxing runs through the zero-alloc Blood `cdylib` (`blippy_mp4_mux.dll`, `@budget(max_heap_allocs: 0)`), built by `build.rs`, with `IMFSinkWriter` fallback and partial-file cleanup on failure.
- **Game Detection (`game.rs`, Phase 2 + Phase A `08c49b8`)**: `SetWinEventHook(EVENT_SYSTEM_FOREGROUND)` event-driven detection paired with `last_not_game_hwnd` caching. `NOT_GAMES` excludes `"blippy"`. Dead Authenticode/scoring helpers were removed in Phase 1.
- **UI (egui/eframe)**: Settings window (using `app_mark` instead of runtime PNG decoding) and clip editor/browser (heavy hover image preview and dead `tile_label` removed in Phase 1).
- **Updates**: `Mode::ApplyUpdate` argument mismatch fixed in Phase 1; installer no longer copies `Blippy-update.exe` beside the installed binary.

## Standalone Blood Packages (`blood/*`)

In addition to the integrated `blood/mp4_mux` muxer, there are **11** standalone pure-logic packages under `clippy/blood/`:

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

Ship the hybrid architecture (`f8e4fe7`): Rust host + self-contained C11 Direct NVENC host (`native/nvenc_host.{h,c}`) + zero-alloc Blood ISO BMFF MP4 muxer `cdylib` (`blood/mp4_mux`, `blippy_mp4_mux.dll`). Pure-logic/zero-alloc Blood `cdylib` modules are viable in production today; full native Blood Windows UI/host replacement remains deferred until Windows tooling and proofs pass CI (see [migration.md](migration.md)).
