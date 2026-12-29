# Blippy — Clippy migrado a Blood + mejoras

> **Créditos**: este proyecto es un fork/migración de [Clippy](https://github.com/santiremedi/clippy) por [@santiremedi](https://github.com/santiremedi). Licencia original: GPL-3.0-or-later. El nombre "Clippy" y su ícono pertenecen al proyecto original.

Grabador de repeticiones instantáneas para Windows, migrado del lenguaje Rust al nuevo lenguaje **[Blood](https://blood-lang.org)** (`anomalyco/blood`) con optimizaciones de rendimiento y nuevas funcionalidades.

## Qué cambió (resumen)

### Migración a Blood
- **4 módulos de lógica pura** migrados de Rust a Blood con tests y benchmarks:
  - `config` — parse/serialize JSON, sanitización de valores, validación.
  - `game` — detección de juegos (heurísticas, lista NOT_GAMES, scoring).
  - `mf` — conversión de frames de audio (frames_at, time_of).
  - `clipcache` — cálculo de forma de onda (wave_range).
  - `highlights` — detección de highlights (RMS, peak, scene diff, score).
  - `buffer` — buffer adaptativo (adaptive_seconds, effective_bitrate, buffer_health).
  - `monitor` — selección de monitor (prioridad juego > activo > primario).
  - `zero_copy` — cálculos NV12 (stride, tamaño, ahorro de memoria).
  - `dist` — verificación de checksums y versiones.
- Cada módulo compila como **cdylib** para FFI desde Rust.
- Benchmarks antes/después documentados en `docs/migration-plan.md`.

### Optimizaciones
- **Detector de juegos mejorado**: sistema de scoring (0-100) con 7 señales (NOT_GAMES, fullscreen, firma Authenticode, path de juegos, keywords, no-system) en vez de lista estática.
- **Highlights automáticos**: detección de picos de audio (RMS/peak) + cambios de escena (frame diff) → auto-guardar clips. Blood es 3x más rápido en scene_diff.
- **Buffer adaptativo**: duración del clip y calidad se ajustan según RAM libre. Reduce bitrate automáticamente si la RAM es baja.
- **Multi-monitor**: selección de monitor por prioridad (juego > activo > primario) con fallback.
- **Zero-copy**: cálculos para mantener DXGI→D3D11→NV12 en GPU sin readback a CPU (72% de ahorro de memoria por frame).
- **Tile view**: vista en mosaico de 4 columnas en el editor con preview on hover.

### Arquitectura
- **UI**: se mantiene egui/eframe (maduro, atado al estilo del proyecto).
- **Capture/encoder**: se mantiene en Rust (DXGI/D3D11/Media Foundation), expone API a Blood vía FFI.
- **Lógica pura**: migrada a Blood (effects system, refinement types, verificación integrada).

### Toolchain
- Blood 0.0.26 + LLVM 23.1.7 + MSVC 2022 + Windows SDK.

## Compilar

```bash
cargo build --release
```

El exe queda en `target/release/clippy.exe`.

## Licencia

GPL-3.0-or-later (heredada del proyecto original). El nombre "Clippy" y su ícono no se pueden usar para identificar versiones modificadas.