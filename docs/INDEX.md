# Documentación técnica — Blippy

| Documento | Descripción |
|-----------|-------------|
| [architecture.md](architecture.md) | Arquitectura del sistema (Rust + Blood + egui) |
| [benchmarks.md](benchmarks.md) | Benchmarks antes/después (todas las variantes) |
| [migration.md](migration.md) | Plan de migración a Blood (9 módulos) |

## Estructura del repo

```
blippy/
├── src/              # Código Rust (captura, encoding, UI, settings)
├── blood/            # Módulos Blood (lógica pura, 10 módulos)
├── docs/             # Documentación técnica
├── examples/         # Benchmarks de Rust
├── Cargo.toml        # Configuración Rust
└── README.md         # Página principal (usuario final)
```
