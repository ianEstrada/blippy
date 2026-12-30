//! Íconos de la app: ventana y bandeja usan el logo oficial de Blippy (PNG embebido).

use windows::Win32::Graphics::Gdi::{CreateBitmap, DeleteObject};
use windows::Win32::UI::WindowsAndMessaging::{CreateIconIndirect, HICON, ICONINFO};

#[path = "icon_draw.rs"]
mod draw;

const ICON_PNG: &[u8] = include_bytes!("../../assets/blippy-icon-dark.png");

/// Ícono de la bandeja (estado grabando/pausado) usando el logo oficial de Blippy.
pub fn hicon(size: u32, on: bool) -> HICON {
    let px = tray_rgba(size, on);
    // BGRA premultiplicado para GDI.
    let mut bgra = vec![0u8; px.len()];
    for i in (0..px.len()).step_by(4) {
        let a = px[i + 3] as u32;
        bgra[i] = (px[i + 2] as u32 * a / 255) as u8;
        bgra[i + 1] = (px[i + 1] as u32 * a / 255) as u8;
        bgra[i + 2] = (px[i] as u32 * a / 255) as u8;
        bgra[i + 3] = a as u8;
    }
    let mask = vec![0u8; size.div_ceil(16) as usize * 2 * size as usize];
    unsafe {
        let color = CreateBitmap(size as i32, size as i32, 1, 32, Some(bgra.as_ptr() as *const _));
        let mask_bmp = CreateBitmap(size as i32, size as i32, 1, 1, Some(mask.as_ptr() as *const _));
        let ii = ICONINFO { fIcon: true.into(), xHotspot: 0, yHotspot: 0, hbmMask: mask_bmp, hbmColor: color };
        let icon = CreateIconIndirect(&ii).unwrap_or_default();
        let _ = DeleteObject(color);
        let _ = DeleteObject(mask_bmp);
        icon
    }
}

/// Decodifica y reduce el logo oficial por promedio de área (RGBA sin premultiplicar).
/// Cuando está en pausa (`on == false`) lo desatura y atenúa para distinguir el estado.
fn tray_rgba(size: u32, on: bool) -> Vec<u8> {
    let Ok(src) = eframe::icon_data::from_png_bytes(ICON_PNG) else {
        return draw::status_rgba(size, on);
    };
    if size == 0 || src.width == 0 || src.height == 0 {
        return draw::status_rgba(size, on);
    }
    let mut out = downsample_area(&src.rgba, src.width, src.height, size);
    if !on {
        for px in out.as_chunks_mut::<4>().0 {
            let lum = (77 * px[0] as u32 + 150 * px[1] as u32 + 29 * px[2] as u32) >> 8;
            let dimmed = (lum * 60 / 100) as u8;
            px[0] = dimmed;
            px[1] = dimmed;
            px[2] = dimmed;
            px[3] = (px[3] as u32 * 75 / 100) as u8;
        }
    }
    out
}

fn downsample_area(src: &[u8], sw: u32, sh: u32, dst: u32) -> Vec<u8> {
    let mut out = vec![0u8; (dst * dst * 4) as usize];
    for dy in 0..dst {
        let y0 = (dy as f32 * sh as f32 / dst as f32).floor() as u32;
        let y1 = (((dy + 1) as f32 * sh as f32 / dst as f32).ceil() as u32).clamp(y0 + 1, sh);
        for dx in 0..dst {
            let x0 = (dx as f32 * sw as f32 / dst as f32).floor() as u32;
            let x1 = (((dx + 1) as f32 * sw as f32 / dst as f32).ceil() as u32).clamp(x0 + 1, sw);
            let mut pr = 0u64;
            let mut pg = 0u64;
            let mut pb = 0u64;
            let mut pa = 0u64;
            let mut count = 0u64;
            for sy in y0..y1 {
                for sx in x0..x1 {
                    let i = ((sy * sw + sx) * 4) as usize;
                    let a = src[i + 3] as u64;
                    pr += src[i] as u64 * a;
                    pg += src[i + 1] as u64 * a;
                    pb += src[i + 2] as u64 * a;
                    pa += a;
                    count += 1;
                }
            }
            let o = ((dy * dst + dx) * 4) as usize;
            let avg_a = pa / count;
            out[o + 3] = avg_a as u8;
            if let Some(r) = pr.checked_div(pa) {
                out[o] = r.min(255) as u8;
                out[o + 1] = pg.checked_div(pa).unwrap_or(0).min(255) as u8;
                out[o + 2] = pb.checked_div(pa).unwrap_or(0).min(255) as u8;
            }
        }
    }
    out
}

/// Ícono de las ventanas (egui): usa el logo oficial de Blippy.
pub fn window_icon() -> eframe::egui::IconData {
    eframe::icon_data::from_png_bytes(ICON_PNG)
        .expect("no se pudo cargar el ícono de Blippy")
}
