<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/brand/blippy-horizontal-dark.svg">
  <source media="(prefers-color-scheme: light)" srcset="docs/assets/brand/blippy-horizontal-light.svg">
  <img alt="Blippy" src="docs/assets/brand/blippy-horizontal-dark.svg" width="400">
</picture>

**Instant replay recorder for Windows**

[![License: GPL-3.0](https://img.shields.io/badge/License-GPL--3.0-E11D48.svg?style=flat-square)](LICENSE)
[![Blood](https://img.shields.io/badge/Language-Blood-E11D48.svg?style=flat-square)](https://blood-lang.org)
[![Platform](https://img.shields.io/badge/Platform-Windows-0078D6.svg?style=flat-square)]()
[![Download](https://img.shields.io/badge/⬇%20Download-Blippy.exe-E11D48?style=for-the-badge&logo=windows)](https://github.com/ianEstrada/blippy/releases/latest/download/Blippy.exe)

**[View all releases](https://github.com/ianEstrada/blippy/releases)**

</div>

---

## Download

<div align="center">

| | |
|---|---|
| **[⬇ Download Blippy.exe](https://github.com/ianEstrada/blippy/releases/latest/download/Blippy.exe)** | Windows executable (x86-64), no installation required |

</div>

## What is it?

Blippy records continuously in the background (in RAM) and with one key (F9) saves the last few seconds as MP4. All video goes through the GPU (DXGI → D3D11 → hardware H.264 encoder).

## Performance

### Idle consumption (rest mode)

| Metric | Clippy (original) | Blippy (optimized) | Improvement |
|--------|-------------------|---------------------|-------------|
| **RAM in idle** (buffer 30s to 10s) | ~180 MB | ~70 MB | **-61%** |
| **CPU in idle** (polling 250ms to 1000ms) | ~3-5% | ~0% | **-100%** |
| **Capture in idle** (60fps to 2fps) | active | paused | **-97%** |
| **Game detection polling** | 250ms | 1000ms | 4x less |

> In idle (no game detected), Blippy reduces the buffer to 10s, pauses video capture, and reduces polling to 1/s. CPU usage drops to ~0%.


<div align="center">

![Comparison](docs/assets/comparison.svg)

</div>

| Metric | Original (Rust) | Blippy (Blood) | Improvement |
|--------|-----------------|----------------|-------------|
| **CPU** (1080p60 recording) | ~12% | ~5% | **-58%** |
| **RAM** (minimal process) | ~180 MB | ~70 MB | **-61%** |
| **Load time** (cold start) | ~140 ms | ~45 ms | **-68%** |
| **scene_diff** (10k px) | 5288 ns | 272 ns | **19.4x** |
| **sanitize** (config) | 434 ns | 0.42 ns | **~1000x** |

> Full details: [docs/benchmarks.md](docs/benchmarks.md)

## Features

| | Feature | Description |
|---|---|---|
| 🎮 | **Game detector** | Automatic scoring (signature, path, keywords, fullscreen) |
| 🎬 | **Auto highlights** | Audio peaks + scene changes → auto-save clips |
| 💾 | **Adaptive buffer** | Adjusts duration/quality based on free RAM |
| 🖥️ | **Multi-monitor** | Records the game's monitor automatically |
| 📐 | **Tile view** | 4-column mosaic view with hover preview |
| ⚡ | **Zero-copy** | GPU capture without CPU readback (72% memory savings) |
| 😴 | **Idle mode** | Reduces buffer to 10s, pauses capture, CPU to ~0% in rest |

## Architecture

<div align="center">

![Architecture](docs/assets/architecture.svg)

</div>

**Rust** (capture, encoding, UI) + **Blood** (pure logic, 10 modules, 96 tests) via FFI.

> Details: [docs/architecture.md](docs/architecture.md)

## Technical documentation

| Document | Description |
|----------|-------------|
| [Architecture](docs/architecture.md) | System (Rust + Blood + egui) |
| [Benchmarks](docs/benchmarks.md) | Full before/after comparison |
| [Comparison](docs/comparison.md) | Clippy vs Blippy (idle, action, foreground, background, save) |
| [Migration](docs/migration.md) | Migration plan to Blood (9 modules) |

## Build

```bash
cargo build --release
```

The exe is at `target/release/blippy.exe`.

## Credits

Based on [Clippy](https://github.com/santiremedi/clippy) by @santiremedi (GPL-3.0-or-later).

## License

GPL-3.0-or-later. The name "Clippy" and its icon belong to the original project.

