//! Detección de highlights: picos de audio y cambios de escena para auto-guardar clips.

/// RMS (volumen medio) de un buffer PCM estéreo (i16), normalizado 0..1.
pub fn audio_rms(samples: &[i16]) -> f32 {
    if samples.is_empty() {
        return 0.0;
    }
    let sq: f64 = samples.iter().map(|&s| (s as f64) * (s as f64)).sum();
    let mean = sq / samples.len() as f64;
    (mean.sqrt() / 32768.0) as f32
}

/// Pico (máximo absoluto) de un buffer PCM, normalizado 0..1.
pub fn audio_peak(samples: &[i16]) -> f32 {
    if samples.is_empty() {
        return 0.0;
    }
    let max = samples.iter().map(|&s| s.unsigned_abs()).max().unwrap_or(0);
    max as f32 / 32768.0
}

/// Porcentaje de píxeles que cambiaron entre dos frames (0..1). Frames deben tener el mismo tamaño.
pub fn scene_diff(prev: &[u8], curr: &[u8], threshold: u8) -> f32 {
    if prev.is_empty() || prev.len() != curr.len() {
        return 0.0;
    }
    let mut changed = 0usize;
    for i in 0..prev.len() {
        let d = (prev[i] as i32 - curr[i] as i32).unsigned_abs();
        if d > threshold as u32 {
            changed += 1;
        }
    }
    changed as f32 / prev.len() as f32
}

/// Score de interés (0-100) combinando señales de audio y video.
pub fn highlight_score(audio_rms: f32, audio_peak: f32, scene_change: f32, game_detected: bool) -> u32 {
    let mut score: u32 = 0;
    // Pico de audio (disparo, kill, explosión)
    if audio_peak > 0.8 {
        score += 30;
    } else if audio_peak > 0.5 {
        score += 15;
    }
    // RMS alto (acción sostenida)
    if audio_rms > 0.4 {
        score += 20;
    } else if audio_rms > 0.2 {
        score += 10;
    }
    // Cambio de escena (muerte, menú, etc.)
    if scene_change > 0.3 {
        score += 25;
    } else if scene_change > 0.15 {
        score += 10;
    }
    // Juego detectado
    if game_detected {
        score += 15;
    }
    score.min(100)
}

/// Umbral para considerar un momento como highlight.
pub const HIGHLIGHT_THRESHOLD: u32 = 60;

/// ¿Es un highlight?
pub fn is_highlight(score: u32) -> bool {
    score >= HIGHLIGHT_THRESHOLD
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn audio_rms_silence() {
        let samples = vec![0i16; 100];
        assert!(audio_rms(&samples) < 0.01);
    }
    #[test]
    fn audio_rms_full_scale() {
        let samples = vec![i16::MAX; 100];
        let r = audio_rms(&samples);
        assert!(r > 0.9);
    }
    #[test]
    fn audio_peak_empty() {
        assert_eq!(audio_peak(&[]), 0.0);
    }
    #[test]
    fn audio_peak_max() {
        let samples = vec![0, i16::MAX, 0];
        assert!((audio_peak(&samples) - 1.0).abs() < 0.01);
    }
    #[test]
    fn scene_diff_identical() {
        let frame = vec![128u8; 100];
        assert_eq!(scene_diff(&frame, &frame, 10), 0.0);
    }
    #[test]
    fn scene_diff_all_changed() {
        let a = vec![0u8; 100];
        let b = vec![255u8; 100];
        assert!((scene_diff(&a, &b, 10) - 1.0).abs() < 0.01);
    }
    #[test]
    fn scene_diff_different_size() {
        let a = vec![0u8; 100];
        let b = vec![0u8; 50];
        assert_eq!(scene_diff(&a, &b, 10), 0.0);
    }
    #[test]
    fn highlight_score_high() {
        let s = highlight_score(0.5, 0.9, 0.4, true);
        assert!(s >= 60);
        assert!(is_highlight(s));
    }
    #[test]
    fn highlight_score_low() {
        let s = highlight_score(0.05, 0.1, 0.05, false);
        assert!(s < 60);
        assert!(!is_highlight(s));
    }
    #[test]
    fn highlight_threshold() {
        assert!(is_highlight(60));
        assert!(!is_highlight(59));
    }
}
