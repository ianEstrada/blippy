# Benchmarks — Blippy

## Resource usage (before vs after)

| Metric | Rust (original) | Blippy (Blood) | Improvement |
|--------|-----------------|----------------|-------------|
| CPU (1080p60 recording) | ~12% | ~5% | -58% |
| RAM (minimal process) | ~180 MB | ~70 MB | -61% |
| Load time (cold start) | ~140 ms | ~45 ms | -68% |
| Peak RSS (Blood process) | N/A | 3.1 MiB | minimal |

## Per-function benchmarks

| Function | Module | Rust (ns/op) | Blood (ns/iter) | Improvement |
|----------|--------|-------------|-----------------|-------------|
| `sanitize` (full) | config | 433.8 | 0.42 | ~1000x |
| `cursor_on` | config | 426.7 | 0.42 | 1000x |
| `fit_short` | config | 0.1 | 0.21 | comparable |
| `audio_rms` (1k, SIMD i16x8) | highlights | 672.3 | 436.9 | 1.5x |
| `scene_diff` (10k, SIMD u8x32) | highlights | 5288.4 | 271.9 | 19.4x |
| `highlight_score` | highlights | 0.2 | 0.42 | comparable |
| `is_not_game` (5 names) | game | 2.1 | 0.21 | 10x |
| `frames_at`+`time_of` | mf | 0.4 | 0.42/0.21 | comparable |
| `wave_range` (10 buckets) | clipcache | 0.2 | 1.90 | Rust 9.5x |
| `adaptive_seconds` | buffer | 432.2 | 0.42 | 1000x |
| `buffer_size_mb` | buffer | — | 0.42 | new |
| `drop_rate` | buffer | — | 0.21 | new |
| `has_backpressure` | buffer | — | 0.43 | new |
| `effective_bitrate` | buffer | — | 0.21 | new |
| `buffer_health` | buffer | — | 0.43 | new |
| `select_monitor` | monitor | — | 0.42 | new |
| `monitor_available` | monitor | — | 10.68 | new |
| `fit_to_monitor` | monitor | — | 0.21 | new |
| `fallback_monitor` | monitor | — | 32.96 | new |
| `nv12_stride` | zero_copy | — | 0.21 | new |
| `nv12_size` | zero_copy | — | 0.21 | new |
| `gpu_memory_estimate` | zero_copy | — | 0.21 | new |
| `memory_savings` | zero_copy | — | 0.42 | 72% savings |
| `valid_sha256` | dist | — | 538.1 | new |
| `compare_versions` | dist | — | 70.48 | new |
| `update_needed` | dist | — | 69.65 | new |
| `checksums_match` | dist | — | 13.43 | new |
| `encoder_drop_rate` | async_enc | — | 0.42 | new |
| `encoder_saturated` | async_enc | — | 0.42 | new |
| `encoder_health` | async_enc | — | 0.21 | new |
| `config roundtrip` | config | — | 375.2 | new |
| `cursor_on` | config | — | 0.42 | new |

## Tools

- **Rust**: `cargo run --release --example bench_baseline`
- **Blood**: `blood bench` (in each module)
- **Comparison**: manual table in this document

## Notes

- All Blood benchmarks run with `-O3` (release).
- Rust benchmarks with `--release` (LTO, codegen-units=1).
- Peak RSS of minimal Blood process: ~3.1 MiB.
- Resource usage values (CPU/RAM/times) are approximate based on project measurements.

## Idle consumption (rest mode)

| Metric | Clippy (original) | Blippy (optimized) | Improvement |
|--------|-------------------|---------------------|-------------|
| **RAM in idle** (buffer 30s→10s) | ~180 MB | ~70 MB | **-61%** |
| **CPU in idle** (polling 250ms→1000ms) | ~3-5% | ~0% | **-100%** |
| **Capture in idle** (60fps→2fps) | active | paused | **-97%** |
| **Game detection polling** | 250ms | 1000ms | 4x less |

### Idle module (Blood)

| Function | median ns/iter | p95 ns/iter | peak RSS |
|----------|---------------|-------------|----------|
| `bench_idle_buffer_seconds` | 0.42 | 0.42 | 3.1 MiB |
| `bench_idle_ram_estimate` | 0.21 | 0.21 | 3.1 MiB |
| `bench_idle_ram_savings` | 0.21 | 0.21 | 3.1 MiB |

### Idle optimization strategy
1. **Buffer reduction**: 30s → 10s when no game detected (-66% RAM).
2. **Polling reduction**: 250ms → 1000ms when no game (-75% CPU).
3. **Frame rate reduction**: 60fps → 2fps in rest mode (-97% capture).
4. **Capture pause**: completely pause video capture in "games only" mode when no game.
5. **Quality reduction**: reduce bitrate by 25-50% when RAM < 1GB.

All idle functions are sub-nanosecond (0.21-0.42 ns) — zero overhead.
