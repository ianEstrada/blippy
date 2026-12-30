# Migration & Blood Windows Spike — Clippy to Blood

## Current Integration Status

Blippy (`f8e4fe7`) now ships as a **hybrid** build:
- **Rust host** (`blippy.exe`, `3,905,536` B / `3.72` MB release exe)
- **Linked Blood `cdylib`** (`blippy_mp4_mux.dll`, `107,008` B / `104.50` KB) — zero-alloc ISO BMFF MP4 muxer from `blood/mp4_mux` (`@budget(max_heap_allocs: 0)`), built by `build.rs` and bridged via `src/record/mux.rs` with `IMFSinkWriter` fallback and partial-file cleanup (`aed1c8f`)
- **Self-contained Direct NVENC C11 host** (`native/nvenc_host.{h,c}`, ABI v12.1 verified on driver API 13.1 / RTX 2080) bypassing Media Foundation MFT on NVIDIA (`f8e4fe7`)

## `clippy/blood/*` Inventory

- **Integrated package (1)**:
  - `blood/mp4_mux` — zero-alloc ISO BMFF MP4 muxer (`@budget(max_heap_allocs: 0)`), compiled to `blippy_mp4_mux.dll` (`107,008` B) and verified end-to-end in `cargo test` (`blood_mp4_mux_produces_valid_boxes`) and live RTX 2080 save smoke tests (both `video+aac` and `video-only`).
- **Standalone pure-logic packages (11, not linked)**: `async_enc`, `buffer`, `clipcache`, `config`, `dist`, `game`, `highlights`, `idle`, `mf`, `monitor`, `zero_copy`
  - Totals: `1,767` lines, `94` tests, `38` benches
  - FFI exports: `2` `@export` symbols (`default_seconds`, `sanitize_fps_ffi`)
  - Platform bindings: `0` Win32, COM, DXGI, D3D11, MediaFoundation, or WASAPI bindings
  - Rust integration: `0` references from `src/`, `Cargo.toml`, or `build.rs`

(The earlier revision of this document listed 10 modules / 96 tests and claimed `1000x` Blood speedups based on unverified micro-benchmarks; those claims have been removed.)

## Blood Windows Spike Results

### Environment

- Blood compiler: `blood 0.0.26 (#2be6ca2d, store vintage #33f2e756)` at `C:\Users\Lightning\AppData\Local\Programs\Blood\bin\blood.exe`
- Native toolchain: `clang 23.1.7`, `lld-link 23.1.7`, VS 2022 Build Tools
- Newer upstream release noted: `v0.0.27` includes `blood-0.0.27-windows-x86_64.zip` (not installed locally)
- Proof script gap: `pwsh` 7 is not installed locally, so `run_proof_windows.ps1` was not executed

### Verified Checks

| Command / Target | Result |
|------------------|--------|
| `config` (`blood check`, `blood test`) | `check` ok, `test` `11/11` |
| `idle` (`blood check`, `blood test`) | `check` ok, `test` `9/9` |
| `highlights` (`blood check`, `blood test`) | `check` ok, `test` `10/10` |
| `blood build clippy_config --emit cdylib --emit-header` | Built clean UCRT-only DLL `test_cfg.dll` (`65,536` B / `64` KB), `.lib` (`2,700` B), `.h` (`1,629` B) |

## Go / No-Go Recommendation

| Scope | Decision | Basis |
|-------|----------|-------|
| Pure-logic / zero-alloc `cdylib` modules | **GO (shipped for `blood/mp4_mux`)** | Toolchain builds cleanly on Windows into small UCRT-only DLLs (`test_cfg.dll` `64` KB; production `blippy_mp4_mux.dll` `104.50` KB) with generated C headers and import libraries. |
| Full native Blood replacement on Windows | **NO-GO (for now)** | Windows x86-64 is experimental in `0.x`. `pkg/ui` (D3D12 + DirectWrite + DirectComposition, 60 `blood_ui_*` host functions in `blood/pkg/ui/win/`) and the C ABI proof suite have not been re-run in CI since the store rewrite. DXGI, D3D11, MediaFoundation, and WASAPI capture still require a custom C/COM host layer. |

## Next Steps Before Revisiting Full Migration

1. Ship and maintain the hybrid engine (`f8e4fe7`: Rust host + Direct NVENC C11 host + `blood/mp4_mux` `cdylib`), next minimizing binary size (`T13`) and updating user-facing GitHub README/assets (`T14`–`T15`).
2. Wait until Windows `pkg/ui` and the Windows C ABI proof suite pass in CI on a current Blood release (and install `pwsh` 7 locally to run `run_proof_windows.ps1`).
3. Only then evaluate replacing additional Rust modules or moving the UI onto Blood.
4. For any future FFI integration, benchmark end-to-end workloads (not isolated pure functions) and track binary size and runtime overhead honestly in [benchmarks.md](benchmarks.md) and [comparison.md](comparison.md).
