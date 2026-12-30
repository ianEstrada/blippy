# Migration plan — Clippy → Blood (with benchmarks)

## Objective
Migrate Clippy's pure logic (Rust) to Blood module by module, verifying
before/after memory consumption and performance with reproducible benchmarks.

## Migratable modules (pure logic, no Windows API)

| # | Module | Rust file | Blood file | Status |
|---|--------|-----------|------------|--------|
| 1 | Config (sanitize, fit_short, validation) | src/config.rs | blood/config/config.blood | ✅ done |
| 2 | Game detection (heuristics, NOT_GAMES, scoring) | src/record/game.rs | blood/game/game.blood | ✅ done |
| 3 | Video size (fit_short, video_size) | src/config.rs | blood/config/config.blood | ✅ done |
| 4 | Clip cache (hashing, keys) | src/clipcache.rs | blood/clipcache/clipcache.blood | ✅ done |
| 5 | Mux (A/V sync logic) | src/record/mux.rs | stays in Rust (FFI) | — |
| 6 | i18n keys (structure) | src/i18n.rs | stays in Rust (UI) | — |

## Modules that stay in Rust (FFI/Windows)
- capture.rs, encoder.rs, audio.rs, recorder.rs (DXGI/D3D11/MF)
- editor/* (egui)
- app/* (Windows API)

## Benchmark protocol

### Before (Rust baseline)
- Build with `cargo build --release` (LTO, codegen-units=1).
- Run `benches/baseline` (example binary) with manual timing.
- Measure: time per operation (ns/op), peak memory (MB), binary size (KB).

### After (Blood)
- Build module with `blood build ... --emit cdylib`.
- Run `blood bench`.
- Measure same metrics.

### Comparison
- Table per module: Rust vs Blood (time, memory, size).
- Acceptance criteria: Blood must not be >2x slower or use >2x memory.

## Steps per module
1. Baseline: benchmark current Rust code.
2. Migrate: create Blood module, port logic, write tests.
3. Verify: `blood check` + `blood test` pass.
4. Benchmark Blood: build cdylib, measure.
5. Compare: before/after table.
6. Integrate: FFI from Rust (optional).
7. Mark module as complete.

## Tools
- Rust: `cargo build --release`, timing with `std::time::Instant`.
- Blood: `blood check`, `blood test`, `blood bench`, `blood build --emit cdylib`.
- Comparison: manual table in this document.

## Results

See [benchmarks.md](benchmarks.md) for complete before/after results (34 functions measured).

### Summary
- **10 Blood modules** migrated with 96 tests and ~30 benchmarks.
- **Blood is faster** in sanitize (1000x), cursor_on (1000x), scene_diff (19.4x), adaptive_seconds (1000x), is_not_game (10x).
- **Rust is faster** in is_not_game (const slice) and wave_range (no alloc) — optimized with @inline and views.
- **New functionality** (buffer, monitor, zero_copy, dist, async_enc) has no Rust equivalent.

## Completed modules

| # | Module | Blood project | Tests | Status |
|---|--------|--------------|-------|--------|
| 1 | config | blood/config/ | 12 ✅ | done |
| 2 | game | blood/game/ | 7 ✅ | done |
| 3 | mf | blood/mf/ | 6 ✅ | done |
| 4 | clipcache | blood/clipcache/ | 4 ✅ | done |
| 5 | highlights | blood/highlights/ | 11 ✅ | done |
| 6 | buffer | blood/buffer/ | 13 ✅ | done |
| 7 | monitor | blood/monitor/ | 13 ✅ | done |
| 8 | zero_copy | blood/zero_copy/ | 9 ✅ | done |
| 9 | dist | blood/dist/ | 11 ✅ | done |
| 10 | async_enc | blood/async_enc/ | 9 ✅ | done |
