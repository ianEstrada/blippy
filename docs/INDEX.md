# Technical documentation — Blippy

| Document | Description |
|----------|-------------|
| [architecture.md](architecture.md) | System architecture (Rust + Blood + egui) |
| [benchmarks.md](benchmarks.md) | Full before/after benchmarks (all variants) |
| [migration.md](migration.md) | Migration plan to Blood (9 modules) |

## Repository structure

```
blippy/
├── src/              # Rust code (capture, encoding, UI, settings)
├── blood/            # Blood modules (pure logic, 10 modules)
├── docs/             # Technical documentation
├── examples/         # Rust benchmarks
├── Cargo.toml        # Rust configuration
└── README.md         # Main page (end user)
```
