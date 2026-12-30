# Architecture — Blippy

## Overview

Blippy is an instant replay recorder for Windows. The architecture is divided into 3 layers:

```
┌─────────────────────────────────────────────────┐
│                  Rust (host)                    │
│  DXGI → D3D11 → NV12 → MF H.264 encoder        │
│  WASAPI audio → PCM 48kHz → AAC                 │
│  Recorder (capture loop)                        │
│       │ FFI (cdylib)                            │
│  ┌────┴────────────────────────────────────┐    │
│  │         Blood (pure logic)              │    │
│  │  config, game, mf, clipcache,           │    │
│  │  highlights, buffer, monitor,           │    │
│  │  zero_copy, dist, async_enc            │    │
│  └────────────────────────────────────────┘    │
│                                                 │
│  ┌────────────────────────────────────────┐    │
│  │         UI (egui/eframe)               │    │
│  │  settings, editor, tile view, i18n     │    │
│  └────────────────────────────────────────┘    │
└─────────────────────────────────────────────────┘
```

## Layers

### 1. Rust (host) — Windows API, capture, encoding, UI
- **capture.rs**: DXGI Desktop Duplication, D3D11 textures.
- **encoder.rs**: Hardware H.264 (NVENC/AMF/QSV) or CPU (Media Foundation).
- **audio.rs**: WASAPI loopback, microphone capture.
- **recorder.rs**: Capture thread: capture → encoder → buffer → save.
- **game.rs**: Game detector (windows, processes, Authenticode signature).
- **editor/**: Clip editor (egui, timeline, export).
- **settings/**: Settings window (egui, i18n, config).
- **ui_kit/**: Theme, widgets, native windows, icons.

### 2. Blood (pure logic) — 10 modules, 96 tests, ~30 benchmarks
- **config**: JSON parse/serialize, sanitization, validation.
- **game**: game detection (heuristics, NOT_GAMES, scoring).
- **mf**: audio frame conversion (frames_at, time_of).
- **clipcache**: waveform calculation (wave_range).
- **highlights**: highlight detection (RMS, peak, SIMD scene diff, score).
- **buffer**: adaptive buffer (adaptive_seconds, effective_bitrate, buffer_health).
- **monitor**: monitor selection (priority, fallback, fit).
- **zero_copy**: NV12 calculations (stride, size, memory savings).
- **dist**: checksum and version verification.
- **async_enc**: async encoder metrics.

### 3. UI (egui/eframe)
- Settings window with side navigation.
- Clip editor with timeline, library, tile view.
- OLED black theme (#000000) + crimson (#E11D48).

## Architecture decisions
- **UI**: egui (mature, native, custom animations).
- **Capture/encoder**: Rust (DXGI/D3D11/MF) — cannot be migrated to Blood (Windows API).
- **Pure logic**: Blood (effects, refinement types, built-in verification, SIMD).
- **FFI**: Blood compiles as cdylib, Rust calls via FFI.

## Diagram
![Architecture](assets/architecture.svg)
