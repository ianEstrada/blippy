<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/brand/blippy-horizontal-dark.svg">
  <source media="(prefers-color-scheme: light)" srcset="docs/assets/brand/blippy-horizontal-light.svg">
  <img alt="Blippy" src="docs/assets/brand/blippy-horizontal-dark.svg" width="420">
</picture>

<br>

[![Latest Release / Download](https://img.shields.io/badge/Download-Latest%20Release-E11D48?style=flat-square&logo=windows&logoColor=white)](https://github.com/ianEstrada/blippy/releases/latest)
![Windows 10 / 11](https://img.shields.io/badge/Windows-10%20%2F%2011-0078D6?style=flat-square)
![GPUs: NVIDIA · AMD · Intel](https://img.shields.io/badge/GPUs-NVIDIA%20%C2%B7%20AMD%20%C2%B7%20Intel-1F1F24?style=flat-square)
![Built with Blood + Rust + C11](https://img.shields.io/badge/Built%20with-Blood%20%2B%20Rust%20%2B%20C11-E11D48?style=flat-square)
[![License: GPL-3.0](https://img.shields.io/badge/License-GPL--3.0-52525B?style=flat-square)](LICENSE)

</div>

<p align="center">
  Hit a crazy play and forgot to record? Blippy keeps a lightweight instant-replay buffer in RAM and saves your last moments as MP4 with a single keypress — zero bloat, zero FPS tax.
</p>

---

## Download & Play

1. Download the latest release zip from **[Releases](https://github.com/ianEstrada/blippy/releases/latest)** and extract it.
2. Keep `Blippy.exe` and `blippy_mp4_mux.dll` together in the same folder.
3. Run `Blippy.exe` and press **`F9`** anytime to save your clip.

## Why Blippy?

- **Zero-lag background recording** with VFR capture and Direct NVENC on NVIDIA GPUs.
- **Works on every GPU** with automatic AMD, Intel, and CPU fallback.
- **Instant `< 1s` clip saves** powered by a zero-alloc Blood MP4 muxer.
- **Built-in clip editor** to trim, browse, and review your plays without leaving the app.
- **`3.5 MB` idle RAM** in Games Only mode — virtually invisible until you launch a game.

<div align="center">

![Blippy vs Clippy Performance](docs/assets/comparison.svg)

</div>

---

## Credits

- Built on **[Clippy](https://github.com/santiremedi/clippy)** by `santiremedi/clippy` (GPL-3.0-or-later).
- MP4 muxer powered by **[Blood](https://github.com/anomalyco/blood)** by `anomalyco/blood`.

## Technical Docs

[Comparison](docs/comparison.md) · [Benchmarks](docs/benchmarks.md) · [Architecture](docs/architecture.md) · [Migration](docs/migration.md)

<sub>Licensed under <a href="LICENSE">GPL-3.0-or-later</a>.</sub>
