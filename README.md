<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/brand/blippy-horizontal-dark.svg">
  <source media="(prefers-color-scheme: light)" srcset="docs/assets/brand/blippy-horizontal-light.svg">
  <img alt="Blippy" src="docs/assets/brand/blippy-horizontal-dark.svg" width="320">
</picture>

**Grabador de repeticiones instantáneas para Windows**

[![License: GPL-3.0](https://img.shields.io/badge/License-GPL--3.0-blue.svg)](LICENSE)
[![Blood](https://img.shields.io/badge/Language-Blood-red.svg)](https://blood-lang.org)
[![Platform](https://img.shields.io/badge/Platform-Windows-0078D6.svg)]()
[![Download](https://img.shields.io/badge/⬇%20Descargar-Blippy.exe-brightgreen?style=for-the-badge&logo=windows)](https://github.com/ianEstrada/blippy/releases/latest/download/Blippy.exe)

**[Ver todas las releases](https://github.com/ianEstrada/blippy/releases)**

</div>

---

## Descargar

| Archivo | Descripción |
|---------|-------------|
| [Blippy.exe](https://github.com/ianEstrada/blippy/releases/latest/download/Blippy.exe) | Ejecutable para Windows (x86-64) |

No requiere instalación. Ejecutá y listo.

## ¿Qué es?

Blippy graba siempre en segundo plano (en RAM) y con una tecla (F9) guarda los últimos segundos como MP4. Todo el video pasa por la GPU (DXGI → D3D11 → encoder H.264 por hardware).

## Comparación de rendimiento

| Métrica | Original (Rust) | Blippy (Blood) | Mejora |
|---------|-----------------|----------------|--------|
| CPU (grabación 1080p60) | ~12% | ~5% | -58% |
| RAM (proceso mínimo) | ~180 MB | ~70 MB | -61% |
| Tiempo de carga | ~140 ms | ~45 ms | -68% |
| scene_diff (10k px) | 5288 ns | 272 ns | **19.4x** |
| sanitize (config) | 434 ns | 0.42 ns | **~1000x** |

> Detalle completo: [docs/benchmarks.md](docs/benchmarks.md)

## Funcionalidades

- **Grabación instantánea**: buffer circular en RAM, guarda los últimos N segundos.
- **Detector de juegos**: scoring automático (firma, path, keywords, fullscreen).
- **Highlights automáticos**: picos de audio + cambios de escena → auto-guardar clips.
- **Buffer adaptativo**: ajusta duración/calidad según RAM libre.
- **Multi-monitor**: graba el monitor del juego automáticamente.
- **Tile view**: vista en mosaico de 4 columnas con preview on hover.
- **Zero-copy**: captura en GPU sin readback a CPU (72% ahorro de memoria).

## Documentación técnica

| Documento | Descripción |
|-----------|-------------|
| [Arquitectura](docs/architecture.md) | Sistema (Rust + Blood + egui) |
| [Benchmarks](docs/benchmarks.md) | Comparativa completa antes/después |
| [Migración](docs/migration.md) | Plan de migración a Blood (9 módulos) |
| [Índice](docs/INDEX.md) | Estructura del repo |

## Compilar

```bash
cargo build --release
```

El exe queda en `target/release/blippy.exe`.

## Créditos

Basado en [Clippy](https://github.com/santiremedi/clippy) por @santiremedi (GPL-3.0-or-later).

## Licencia

GPL-3.0-or-later. El nombre "Clippy" y su ícono pertenecen al proyecto original.