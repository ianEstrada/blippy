# Arquitectura — Blippy

## Visión general

Blippy es un grabador de repeticiones instantáneas para Windows. La arquitectura se divide en 3 capas:

```
┌─────────────────────────────────────────────────┐
│                  Rust (host)                    │
│  DXGI → D3D11 → NV12 → MF H.264 encoder        │
│  WASAPI audio → PCM 48kHz → AAC                 │
│  Recorder (capture loop)                        │
│       │ FFI (cdylib)                            │
│  ┌────┴────────────────────────────────────┐    │
│  │         Blood (lógica pura)             │    │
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

## Capas

### 1. Rust (host) — Windows API, captura, encoding, UI
- **capture.rs**: DXGI Desktop Duplication, D3D11 textures.
- **encoder.rs**: H.264 por hardware (NVENC/AMF/QSV) o CPU (Media Foundation).
- **audio.rs**: WASAPI loopback, captura de micrófono.
- **recorder.rs**: Hilo de grabación: captura → encoder → buffer → guardar.
- **game.rs**: Detector de juegos (ventanas, procesos, firma Authenticode).
- **editor/**: Editor de clips (egui, timeline, export).
- **settings/**: Ventana de ajustes (egui, i18n, config).
- **ui_kit/**: Tema, widgets, ventanas nativas, íconos.

### 2. Blood (lógica pura) — 10 módulos, 96 tests, ~30 benchmarks
- **config**: parse/serialize JSON, sanitización, validación.
- **game**: detección de juegos (heurísticas, NOT_GAMES, scoring).
- **mf**: conversión de frames de audio (frames_at, time_of).
- **clipcache**: cálculo de forma de onda (wave_range).
- **highlights**: detección de highlights (RMS, peak, scene diff SIMD, score).
- **buffer**: buffer adaptativo (adaptive_seconds, effective_bitrate, buffer_health).
- **monitor**: selección de monitor (prioridad, fallback, fit).
- **zero_copy**: cálculos NV12 (stride, tamaño, ahorro de memoria).
- **dist**: verificación de checksums y versiones.
- **async_enc**: métricas del encoder asíncrono.

### 3. UI (egui/eframe)
- Ventana de ajustes con menú lateral.
- Editor de clips con timeline, biblioteca, tile view.
- Tema OLED negro (#000000) + crimson (#E11D48).

## Decisiones de arquitectura
- **UI**: egui (maduro, nativo, animaciones custom).
- **Capture/encoder**: Rust (DXGI/D3D11/MF) — no se puede migrar a Blood (API de Windows).
- **Lógica pura**: Blood (effects, refinement types, verificación integrada, SIMD).
- **FFI**: Blood compila como cdylib, Rust llama por FFI.

## Diagrama
![Arquitectura](assets/architecture.svg)
