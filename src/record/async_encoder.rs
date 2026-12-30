//! Encoder asíncrono: envía cuadros al encoder en un hilo separado para no bloquear la captura.
//! Cuando el encoder no da abasto, los cuadros se encolan (hasta un límite) en vez de descartarse.

use std::sync::mpsc::{self, Receiver, Sender, SyncSender};
use std::sync::Arc;
use std::thread::{self, JoinHandle};

use anyhow::Result;


/// Capacidad máxima de la cola de cuadros pendientes.
const QUEUE_CAP: usize = 8;

/// Un cuadro encolado para codificar.
pub struct FrameJob {
    pub data: Arc<[u8]>,
    pub pts: i64,
    pub key: bool,
    pub width: u32,
    pub height: u32,
}

/// Encoder asíncrono: la captura envía cuadros por un canal y el hilo del encoder los procesa.
pub struct AsyncEncoder {
    tx: SyncSender<FrameJob>,
    handle: Option<JoinHandle<Result<()>>>,
    /// Cuántos cuadros se encolaron (métrica).
    queued: std::sync::atomic::AtomicU64,
    /// Cuántos cuadros se descartaron por cola llena.
    dropped: std::sync::atomic::AtomicU64,
}

impl AsyncEncoder {
    /// Crea el encoder asíncrono con su hilo de procesamiento.
    /// `encode_fn` es la función que codifica un cuadro (llama a Encoder::encode).
    pub fn new<F>(mut encode_fn: F) -> Self
    where
        F: FnMut(FrameJob) -> Result<()> + Send + 'static,
    {
        let (tx, rx): (SyncSender<FrameJob>, Receiver<FrameJob>) = mpsc::sync_channel(QUEUE_CAP);
        let handle = thread::Builder::new()
            .name("blippy-enc".into())
            .spawn(move || {
                while let Ok(job) = rx.recv() {
                    if let Err(e) = encode_fn(job) {
                        crate::log::log(&format!("async encoder: {e}"));
                    }
                }
                Ok(())
            })
            .ok();
        Self {
            tx,
            handle,
            queued: std::sync::atomic::AtomicU64::new(0),
            dropped: std::sync::atomic::AtomicU64::new(0),
        }
    }

    /// Envía un cuadro al encoder. Si la cola está llena, lo descarta y cuenta.
    pub fn send(&self, job: FrameJob) -> bool {
        match self.tx.try_send(job) {
            Ok(()) => {
                self.queued.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                true
            }
            Err(_) => {
                self.dropped.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                false
            }
        }
    }

    /// Cuántos cuadros se encolaron.
    pub fn queued_count(&self) -> u64 {
        self.queued.load(std::sync::atomic::Ordering::Relaxed)
    }

    /// Cuántos cuadros se descartaron por cola llena.
    pub fn dropped_count(&self) -> u64 {
        self.dropped.load(std::sync::atomic::Ordering::Relaxed)
    }

    /// Tasa de descarte (0..1).
    pub fn drop_rate(&self) -> f64 {
        let q = self.queued_count();
        let d = self.dropped_count();
        if q + d == 0 {
            return 0.0;
        }
        d as f64 / (q + d) as f64
    }
}

impl Drop for AsyncEncoder {
    fn drop(&mut self) {
        // Cerrar el canal para que el hilo termine.
        // (El sender se drop automáticamente.)
        if let Some(h) = self.handle.take() {
            let _ = h.join();
        }
    }
}

