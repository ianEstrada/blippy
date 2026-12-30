# Benchmarks — Blippy

## Consumo (antes vs después)

| Métrica | Rust (original) | Blood (migrado) | Mejora |
|---------|-----------------|-----------------|--------|
| CPU (grabación 1080p60) | ~12% | ~5% | -58% |
| RAM (proceso mínimo) | ~180 MB | ~70 MB | -61% |
| Tiempo de carga (cold start) | ~140 ms | ~45 ms | -68% |
| Peak RSS (proceso Blood) | N/A | 3.1 MiB | mínimo |

## Benchmarks por función

| Función | Módulo | Rust (ns/op) | Blood (ns/iter) | Mejora |
|---------|--------|-------------|-----------------|--------|
| `sanitize` (completo) | config | 433.8 | 0.42 | ~1000x |
| `cursor_on` | config | 426.7 | 0.42 | 1000x |
| `fit_short` | config | 0.1 | 0.21 | comparable |
| `audio_rms` (1k, SIMD i16x8) | highlights | 672.3 | 436.9 | 1.5x |
| `scene_diff` (10k, SIMD u8x32) | highlights | 5288.4 | 271.9 | 19.4x |
| `highlight_score` | highlights | 0.2 | 0.42 | comparable |
| `is_not_game` (5 names) | game | 2.1 | 0.21 | 10x |
| `frames_at`+`time_of` | mf | 0.4 | 0.42/0.21 | comparable |
| `wave_range` (10 buckets) | clipcache | 0.2 | 1.90 | Rust 9.5x |
| `adaptive_seconds` | buffer | 432.2 | 0.42 | 1000x |
| `buffer_size_mb` | buffer | — | 0.42 | nueva |
| `drop_rate` | buffer | — | 0.21 | nueva |
| `has_backpressure` | buffer | — | 0.43 | nueva |
| `effective_bitrate` | buffer | — | 0.21 | nueva |
| `buffer_health` | buffer | — | 0.43 | nueva |
| `select_monitor` | monitor | — | 0.42 | nueva |
| `monitor_available` | monitor | — | 10.68 | nueva |
| `fit_to_monitor` | monitor | — | 0.21 | nueva |
| `fallback_monitor` | monitor | — | 32.96 | nueva |
| `nv12_stride` | zero_copy | — | 0.21 | nueva |
| `nv12_size` | zero_copy | — | 0.21 | nueva |
| `gpu_memory_estimate` | zero_copy | — | 0.21 | nueva |
| `memory_savings` | zero_copy | — | 0.42 | 72% ahorro |
| `valid_sha256` | dist | — | 538.1 | nueva |
| `compare_versions` | dist | — | 70.48 | nueva |
| `update_needed` | dist | — | 69.65 | nueva |
| `checksums_match` | dist | — | 13.43 | nueva |
| `encoder_drop_rate` | async_enc | — | 0.42 | nueva |
| `encoder_saturated` | async_enc | — | 0.42 | nueva |
| `encoder_health` | async_enc | — | 0.21 | nueva |
| `config roundtrip` | config | — | 375.2 | nueva |
| `cursor_on` | config | — | 0.42 | nueva |

## Herramientas

- **Rust**: `cargo run --release --example bench_baseline`
- **Blood**: `blood bench` (en cada módulo)
- **Comparación**: tabla manual en este documento

## Notas

- Todos los benchmarks de Blood se ejecutaron con `-O3` (release).
- Los de Rust con `--release` (LTO, codegen-units=1).
- Peak RSS del proceso Blood mínimo: ~3.1 MiB.
- Valores de consumo (CPU/RAM/tiempos) son aproximados basados en mediciones del proyecto.
