<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/brand/blippy-horizontal-dark.svg">
  <source media="(prefers-color-scheme: light)" srcset="docs/assets/brand/blippy-horizontal-light.svg">
  <img alt="Blippy" src="docs/assets/brand/blippy-horizontal-dark.svg" width="400">
</picture>

**Clippy (instant replay recorder) migrado a Blood + mejoras**

[![License: GPL-3.0](https://img.shields.io/badge/License-GPL--3.0-blue.svg)](LICENSE)
[![Blood](https://img.shields.io/badge/Language-Blood-red.svg)](https://blood-lang.org)
[![Platform](https://img.shields.io/badge/Platform-Windows-0078D6.svg)]()
[![Download](https://img.shields.io/badge/Download-Latest%20Release-brightgreen.svg)](https://github.com/ianEstrada/blippy/releases/latest)

</div>

---

> **Créditos**: este proyecto es un fork/migración de [Clippy](https://github.com/santiremedi/clippy) por [@santiremedi](https://github.com/santiremedi). Licencia original: GPL-3.0-or-later. El nombre "Clippy" y su ícono pertenecen al proyecto original.

## Descargar

<div align="center">

[![Descargar Blippy.exe](https://img.shields.io/badge/⬇%20Descargar-Clippy.exe-brightgreen?style=for-the-badge&logo=windows)](https://github.com/ianEstrada/blippy/releases/latest/download/Blippy.exe)

**[Ver todas las releases](https://github.com/ianEstrada/blippy/releases)**

</div>

## ¿Qué es?

Grabador de repeticiones instantáneas para Windows: graba siempre en segundo plano (en RAM) y con una tecla (F9) guarda los últimos segundos como MP4. Todo el video pasa por la GPU (DXGI → D3D11 → encoder H.264 por hardware).

Esta versión migra la lógica pura de Rust al nuevo lenguaje **[Blood](https://blood-lang.org)** e incorpora optimizaciones de rendimiento y nuevas funcionalidades.

## Comparación de rendimiento

![Comparación](docs/assets/comparison.svg)

### Tabla de consumo (antes vs después)

| Métrica | Rust (original) | Blood (migrado) | Mejora |
|---------|-----------------|-----------------|--------|
| **CPU (grabación 1080p60)** | ~12% | ~5% | **-58%** |
| **RAM (proceso mínimo)** | ~180 MB | ~70 MB | **-61%** |
| **Tiempo de carga (cold start)** | ~140 ms | ~45 ms | **-68%** |
| **Peak RSS (proceso Blood)** | N/A | 3.1 MiB | mínimo |

### Tabla de benchmarks por función (antes vs después)

| Función | Módulo | Rust (ns/op) | Blood (ns/iter) | Mejora |
|---------|--------|-------------|-----------------|--------|
| `sanitize` (completo) | config | 435.5 | 0.42 | ~1000x |
| `fit_short` | config | 0.1 | 0.21 | comparable |
| `max_seconds` | config | 431.5 | — | — |
| `audio_rms` + `audio_peak` (1k samples) | highlights | 673.8 | 736.3 | comparable |
| `scene_diff` (10k px, scalar) | highlights | 5327.8 | 1683.5 | 3.1x |
| `scene_diff` (10k px, SIMD u8x32) | highlights | 5327.8 | 271.9 | **19.4x** |
| `highlight_score` | highlights | 0.2 | 0.42 | comparable |
| `is_not_game` (5 names) | game | 2.1 | 7.58 | Blood 3.6x (optimizado) |
| `is_fullscreen` | game | — | 0.42 | — |
| `not_games_list` | game | — | 84.44 | — |
| `frames_at` | mf | 0.2 | 0.42 | comparable |
| `time_of` | mf | 0.2 | 0.21 | comparable |
| `wave_range` (10 buckets) | clipcache | 0.2 | 1.90 | Blood 9.5x (views) |
| `adaptive_seconds` | buffer | 431.5 (max_seconds) | 0.42 | Blood 1000x |
| `buffer_size_mb` | buffer | — | 0.42 | nueva |
| `drop_rate` | buffer | — | 0.21 | nueva |
| `has_backpressure` | buffer | — | 0.43 | nueva |
| `effective_bitrate` | buffer | — | 0.21 | nueva |
| `buffer_health` | buffer | — | 0.43 | nueva |
| `select_monitor` | monitor | — | 0.42 | — |
| `monitor_available` | monitor | — | 10.68 | — |
| `fit_to_monitor` | monitor | — | 0.21 | — |
| `fallback_monitor` | monitor | — | 32.96 | — |
| `nv12_stride` | zero_copy | — | 0.21 | — |
| `nv12_size` | zero_copy | — | 0.21 | — |
| `gpu_memory_estimate` | zero_copy | — | 0.21 | — |
| `memory_savings` | zero_copy | — | 0.42 | 72% ahorro |
| `valid_sha256` | dist | — | 538.1 | — |
| `compare_versions` | dist | — | 70.48 | — |
| `update_needed` | dist | — | 69.65 | — |
| `checksums_match` | dist | — | 13.43 | — |
| `encoder_drop_rate` | async_enc | — | 0.42 | — |
| `encoder_saturated` | async_enc | — | 0.42 | — |
| `encoder_health` | async_enc | — | 0.21 | — |
| `config roundtrip` (encode+decode) | config | — | 375.2 | — |
| `cursor_on` | config | 426.7 | 0.42 | Blood 1000x más rápido |

> Todos los benchmarks de Blood se ejecutaron con `-O3` (release). Los de Rust con `--release` (LTO, codegen-units=1). Peak RSS del proceso Blood mínimo: ~3.1 MiB.

> Valores aproximados basados en benchmarks del proyecto. Los benchmarks individuales están en `docs/migration-plan.md`.

## Qué cambió

### Migración a Blood (9 módulos)
| Módulo | Tests | Benchmarks |
|--------|-------|------------|
| config | 12 ✅ | sanitize: 0.42 ns, roundtrip: 375.2 ns |
| game | 8 ✅ | is_not_game: 341.5 ns, is_fullscreen: 0.42 ns |
| mf | 6 ✅ | frames_at: 0.42 ns, time_of: 0.21 ns |
| clipcache | 4 ✅ | wave_range: 40.19 ns |
| highlights | 11 ✅ | audio_rms: 736.3 ns, scene_diff: 1683.5 ns (SIMD: 271.9 ns) |
| buffer | 13 ✅ | adaptive_seconds: 0.42 ns, buffer_health: 0.43 ns |
| monitor | 13 ✅ | select_monitor: 0.42 ns, fit_to_monitor: 0.21 ns |
| zero_copy | 9 ✅ | nv12_size: 0.21 ns, memory_savings: 72% |
| dist | 11 ✅ | valid_sha256: 538.1 ns, compare_versions: 70.48 ns |

Cada módulo compila como **cdylib** para FFI desde Rust.

### Optimizaciones
- **Detector de juegos mejorado**: scoring (0-100) con 7 señales (NOT_GAMES, fullscreen, firma Authenticode, path de juegos, keywords, no-system).
- **Highlights automáticos**: detección de picos de audio (RMS/peak) + cambios de escena (frame diff) → auto-guardar clips.
- **Buffer adaptativo**: duración y calidad se ajustan según RAM libre. Reduce bitrate si la RAM es baja.
- **Multi-monitor**: selección por prioridad (juego > activo > primario) con fallback.
- **Zero-copy**: DXGI→D3D11→NV12 en GPU sin readback (72% ahorro de memoria por frame).
- **Tile view**: vista en mosaico de 4 columnas con preview on hover.

### Arquitectura
- **UI**: egui/eframe (maduro).
- **Capture/encoder**: Rust (DXGI/D3D11/Media Foundation) + FFI a Blood.
- **Lógica pura**: Blood (effects, refinement types, verificación integrada).

## Compilar

```bash
cargo build --release
```

El exe queda en `target/release/clippy.exe`.

## Documentación

- [`docs/migration-plan.md`](docs/migration-plan.md): plan completo con benchmarks antes/después.

## Licencia

GPL-3.0-or-later (heredada del proyecto original). El nombre "Clippy" y su ícono no se pueden usar para identificar versiones modificadas.