//! Grabación: captura de pantalla y audio, codificación en la GPU, buffer en RAM y guardado de clips.

pub mod audio;
mod capture;
pub mod clock;
mod convert;
mod cursor;
mod encoder;
pub mod game;
mod hdr;
pub mod mem;
mod mux;
pub mod qoa;
pub mod ring;
mod screen;
pub mod recorder;

pub use encoder::{Device, CPU_MAX_FPS, CPU_MAX_SHORT};
/// El juego de mentira de `devtools` compila su carga para la placa con lo mismo que el cursor.
#[cfg(feature = "devtools")]
pub use cursor::compile_shaders;
