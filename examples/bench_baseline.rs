//! Benchmark baseline para la lógica pura de Clippy (Rust).
//! Ejecutar: cargo run --release --example bench_baseline

use std::time::Instant;
use blippy::config::{Config, fit_short};

fn main() {
    // Warmup
    let mut c = Config::default();
    c.sanitize();
    let _ = fit_short((1920, 1080), 1080);

    // Benchmark sanitize (100k iteraciones)
    let n = 100_000;
    let t0 = Instant::now();
    for _ in 0..n {
        let mut c = Config::default();
        c.fps = 45; // fuerza sanitize
        c.bitrate_mbps = 200;
        c.resolution = 999;
        c.sanitize();
    }
    let dt = t0.elapsed();
    println!("sanitize: {} iters in {:.3} ms => {:.1} ns/op", n, dt.as_secs_f64()*1000.0, dt.as_nanos() as f64 / n as f64);

    // Benchmark fit_short (1M iteraciones)
    let n2 = 1_000_000;
    let t1 = Instant::now();
    for _ in 0..n2 {
        std::hint::black_box(fit_short((1920, 1080), 1080));
        std::hint::black_box(fit_short((3840, 2160), 1440));
        std::hint::black_box(fit_short((1280, 720), 720));
    }
    let dt2 = t1.elapsed();
    println!("fit_short: {} iters in {:.3} ms => {:.1} ns/op", n2*3, dt2.as_secs_f64()*1000.0, dt2.as_nanos() as f64 / (n2*3) as f64);

    // Benchmark max_seconds (100k)
    let n3 = 100_000;
    let t2 = Instant::now();
    for _ in 0..n3 {
        let c = Config::default();
        std::hint::black_box(c.max_seconds());
    }
    let dt3 = t2.elapsed();
    println!("max_seconds: {} iters in {:.3} ms => {:.1} ns/op", n3, dt3.as_secs_f64()*1000.0, dt3.as_nanos() as f64 / n3 as f64);

    // Benchmark highlights: audio_rms (1M samples)
    let samples: Vec<i16> = (0..1000).map(|i| (i as i16).wrapping_mul(100)).collect();
    let n4 = 100_000;
    let t3 = Instant::now();
    for _ in 0..n4 {
        std::hint::black_box(blippy::record::highlights::audio_rms(&samples));
        std::hint::black_box(blippy::record::highlights::audio_peak(&samples));
    }
    let dt4 = t3.elapsed();
    println!("audio_rms+peak: {} iters in {:.3} ms => {:.1} ns/op", n4, dt4.as_secs_f64()*1000.0, dt4.as_nanos() as f64 / n4 as f64);

    // Benchmark scene_diff (100k, 1920x1080 frame subset)
    let frame_a: Vec<u8> = vec![128u8; 10000];
    let frame_b: Vec<u8> = vec![130u8; 10000];
    let n5 = 100_000;
    let t4 = Instant::now();
    for _ in 0..n5 {
        std::hint::black_box(blippy::record::highlights::scene_diff(&frame_a, &frame_b, 10));
    }
    let dt5 = t4.elapsed();
    println!("scene_diff: {} iters in {:.3} ms => {:.1} ns/op", n5, dt5.as_secs_f64()*1000.0, dt5.as_nanos() as f64 / n5 as f64);

    // Benchmark highlight_score
    let n6 = 100_000;
    let t5 = Instant::now();
    for _ in 0..n6 {
        std::hint::black_box(blippy::record::highlights::highlight_score(0.5, 0.9, 0.4, true));
    }
    let dt6 = t5.elapsed();
    println!("highlight_score: {} iters in {:.3} ms => {:.1} ns/op", n6, dt6.as_secs_f64()*1000.0, dt6.as_nanos() as f64 / n6 as f64);

    // Tamaño del binario
    println!("---");
    println!("Baseline Rust (release, LTO) — ver tamaño del exe en target/release/clippy.exe");
    // --- Game detection benchmarks ---
    let names = ["chrome", "valorant", "explorer", "notepad", "firefox"];
    let n7 = 100_000;
    let t6 = Instant::now();
    for _ in 0..n7 {
        for name in &names {
            std::hint::black_box(!["chrome","msedge","firefox","explorer","clippy"].iter().any(|n| name.eq_ignore_ascii_case(n)));
        }
    }
    let dt7 = t6.elapsed();
    println!("game is_not_game (5 names): {} iters in {:.3} ms => {:.1} ns/op", n7 * 5, dt7.as_secs_f64() * 1000.0, dt7.as_nanos() as f64 / (n7 * 5) as f64);

    // --- mf benchmarks ---
    let n8 = 1_000_000;
    let t7 = Instant::now();
    for i in 0..n8 {
        std::hint::black_box(blippy::mf::frames_at(i as i64));
        std::hint::black_box(blippy::mf::time_of(i as i64));
    }
    let dt8 = t7.elapsed();
    println!("mf frames_at+time_of: {} iters in {:.3} ms => {:.1} ns/op", n8 * 2, dt8.as_secs_f64() * 1000.0, dt8.as_nanos() as f64 / (n8 * 2) as f64);

    // --- clipcache wave_range benchmark ---
    let peak: Vec<u8> = (0..1000).map(|i| (i % 256) as u8).collect();
    let rms: Vec<u8> = (0..1000).map(|i| (i % 128) as u8).collect();
    let n9 = 100_000;
    let t8 = Instant::now();
    for _ in 0..n9 {
        // Inline wave_range logic
        let n = peak.len().min(rms.len());
        let i0 = (0usize).min(n);
        let i1 = (10usize).min(n).max(i0 + 1);
        let pmax = peak[i0..i1].iter().copied().max().unwrap_or(0);
        let sq: u64 = rms[i0..i1].iter().map(|&v| (v as u32 * v as u32) as u64).sum();
        let rms_val = (sq as f32 / (i1 - i0).max(1) as f32).sqrt();
        std::hint::black_box((pmax as f32 / 255.0, rms_val / 255.0));
    }
    let dt9 = t8.elapsed();
    println!("clipcache wave_range (10 buckets): {} iters in {:.3} ms => {:.1} ns/op", n9, dt9.as_secs_f64() * 1000.0, dt9.as_nanos() as f64 / n9 as f64);

    // --- config cursor_on benchmark ---
    let n10 = 100_000;
    let t9 = Instant::now();
    for _ in 0..n10 {
        std::hint::black_box(blippy::config::Config::default().cursor_on());
    }
    let dt10 = t9.elapsed();
    println!("config cursor_on: {} iters in {:.3} ms => {:.1} ns/op", n10, dt10.as_secs_f64() * 1000.0, dt10.as_nanos() as f64 / n10 as f64);
}
