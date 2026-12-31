//! C-ABI bindings to Blood `@export` (`engine/bridge.blood`) and native C11 (`win_ui_bridge.c`).

extern "C" {
    pub fn bb_ram_active_base_mb(game_au: i32, desk_au: i32, mic_au: i32) -> u32;
    pub fn bb_ram_typical_mb(secs: u32, mbps: u32, game_au: i32, desk_au: i32, mic_au: i32) -> u32;
    pub fn bb_ram_high_motion_mb(secs: u32, mbps: u32, game_au: i32, desk_au: i32, mic_au: i32) -> u32;
    pub fn bb_ram_max_seconds(mbps: u32, game_au: i32, desk_au: i32, mic_au: i32, total_ram: u64) -> u32;
    pub fn bb_sanitize_fps(fps: u32) -> u32;
    pub fn bb_sanitize_mbps(mbps: u32) -> u32;
    pub fn bb_sanitize_res(res: u32) -> u32;
    pub fn bb_sanitize_secs(secs: u32) -> u32;
    pub fn bb_sanitize_vk(vk: u32) -> u32;
    pub fn bb_sanitize_mods(mods: u32) -> u32;
    pub fn bb_sanitize_vol(vol: u32, max_v: u32) -> u32;
    pub fn bb_wave_bucket_hns() -> i64;
    pub fn bb_mf_frames_at(t: i64) -> i64;
    pub fn bb_mf_time_of(frames: i64) -> i64;
    pub fn bb_ed_src_at(start: i64, src_in: i64, speed: f64, t: i64) -> i64;
    pub fn bb_ed_canvas_w(first_w: u32, first_h: u32, ratio_w: u32, ratio_h: u32, use_ratio: i32, short_h: u32) -> u32;
    pub fn bb_ed_canvas_h(first_w: u32, first_h: u32, ratio_w: u32, ratio_h: u32, use_ratio: i32, short_h: u32) -> u32;
    pub fn bb_ed_same_shape(aw: u32, ah: u32, bw: u32, bh: u32) -> i32;
    pub fn bb_ed_ramp(d: i64, f: i64) -> f32;
    pub fn bb_ed_curve_shape(curve: u32, x: f32) -> f32;
    pub fn bb_ed_bits_per_pixel(quality: u32) -> f64;
    pub fn bb_ed_export_bitrate(
        src_w: u32, src_h: u32, src_fps: f64, ratio_w: u32, ratio_h: u32,
        use_ratio: i32, total_hns: i64, out_short_h: u32, out_fps: u32,
        quality: u32, size_mb: u32,
    ) -> u32;
    pub fn bb_ed_export_constant(
        src_w: u32, src_h: u32, src_fps: f64, ratio_w: u32, ratio_h: u32,
        use_ratio: i32, total_hns: i64, out_short_h: u32, out_fps: u32,
        quality: u32, size_mb: u32,
    ) -> i32;

    pub fn bb_total_ram_bytes() -> u64;
    pub fn bb_user_lang_id() -> i32;
    pub fn bb_app_dir(dst: *mut u8, cap: usize, out_len: *mut u32) -> i32;
    pub fn bb_default_videos_dir(dst: *mut u8, cap: usize, out_len: *mut u32) -> i32;
    pub fn bb_file_mtime_unix(path: *const u8, len: usize, out_sec: *mut i64, out_nsec: *mut u32) -> i32;
    pub fn bb_atomic_write_file(path: *const u8, path_len: usize, data: *const u8, data_len: usize) -> i32;
    pub fn bb_log_append(msg: *const u8, len: usize) -> i32;
    pub fn bb_autostart_enabled() -> i32;
    pub fn bb_autostart_set(on: i32) -> i32;
    pub fn bb_key_down(vk: u32) -> i32;
    pub fn bb_vk_name(vk: u32, dst: *mut u8, cap: usize, out_len: *mut u32) -> i32;
    pub fn bb_tray_running() -> i32;
    pub fn bb_tray_pid() -> u32;
    pub fn bb_post_tray(msg: u32, wparam: u64) -> i32;
    pub fn bb_spawn_mode(mode: i32, arg: *const u8, arg_len: usize) -> i32;
    pub fn bb_list_mics_json(dst: *mut u8, cap: usize, out_len: *mut u32) -> i32;
    pub fn bb_https_get(url: *const u8, url_len: usize, dst: *mut u8, cap: usize, out_len: *mut u32) -> i32;
    pub fn win_local_stamp(dst: *mut u8, cap: usize, out_len: *mut u32) -> i32;
}

pub fn read_utf8_buf<F: FnOnce(*mut u8, usize, *mut u32) -> i32>(cap: usize, f: F) -> Option<String> {
    let mut buf = vec![0u8; cap];
    let mut out_len: u32 = 0;
    let rc = f(buf.as_mut_ptr(), buf.len(), &mut out_len);
    if rc != 0 || (out_len as usize) > buf.len() {
        return None;
    }
    buf.truncate(out_len as usize);
    String::from_utf8(buf).ok()
}
