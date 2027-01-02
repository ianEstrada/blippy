#ifndef BLIPPY_PLATFORM_API_H
#define BLIPPY_PLATFORM_API_H

/*
 * Shared C11 platform contract for Blippy native backends.
 *
 * Implemented on Windows by native/win_*.c + native/nvenc_host.c.
 * Implemented on Linux by native/linux_*.c.
 *
 * Symbol names and parameter ABIs match the `extern service` declarations in:
 *   - engine/main.blood
 *   - engine/settings_bridge.blood
 *   - engine/editor_bridge.blood
 *
 * Blood lowers `[u8]` / `mut [u8]` slice parameters to `(ptr, size_t len)` pairs.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#define BLIPPY_PATH_SEP '\\'
#define BLIPPY_PATH_SEP_STR "\\"
#else
#define BLIPPY_PATH_SEP '/'
#define BLIPPY_PATH_SEP_STR "/"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * System, tray, IPC, hotkeys, and lifecycle (win_tray.c / linux_sys.c)
 * ========================================================================= */
int32_t win_init_tray(int32_t show_icon);
uint64_t win_fg_epoch(void);
int32_t win_should_quit(void);
int32_t win_take_save_request(void);
int32_t win_take_toggle_request(void);
int32_t win_take_mic_toggle_request(void);
int32_t win_take_reload_request(void);
int32_t win_rebind_hotkey_id(int32_t idx, uint32_t mods, uint32_t vk);
int32_t win_take_ui_request(void);
int32_t win_spawn_self(int32_t mode);
int32_t win_hotkey_ok(void);
void win_set_tray_lang(int32_t lang_id);
void win_set_tray_status(int32_t state);
void win_set_tray_info(int32_t enabled, int32_t mic_enabled, uint32_t secs,
                       const uint8_t *hk_utf8, size_t hk_len,
                       const uint8_t *game_utf8, size_t game_len);
void win_tray_balloon(const uint8_t *title_utf8, size_t title_len,
                      const uint8_t *text_utf8, size_t text_len, int32_t warn);
void win_open_folder_utf8(const uint8_t *path_utf8, size_t path_len);
void win_wait_events(uint32_t timeout_ms);
void win_trim_working_set(void);
void win_set_process_bg_eco(void);
void win_set_process_normal(void);
int32_t win_set_current_thread_bg_eco(void);
int32_t win_query_foreground(int64_t *wx, int64_t *wy, int64_t *ww, int64_t *wh,
                             int64_t *mx, int64_t *my, int64_t *mw, int64_t *mh,
                             uint8_t *name_buf, size_t name_cap, uint32_t *out_len);
uint32_t win_foreground_pid(void);
int32_t win_pid_is_alive(uint32_t pid);
void win_shutdown_tray(void);

int32_t win_rec_parent_init(void);
int32_t win_rec_spawn(void);
int32_t win_rec_is_alive(void);
void win_rec_signal_save(void);
void win_rec_signal_stop(void);
int32_t win_rec_wait_exit(uint32_t timeout_ms);
void win_rec_parent_shutdown(void);
int32_t win_rec_child_init(void);
int32_t win_rec_child_poll(uint32_t *out_flags);
void win_rec_child_sleep_ms(uint32_t ms);
void win_rec_child_close(void);

int64_t win_now_100ns(void);
void win_sleep_100ns(int64_t hns);
void win_time_shutdown(void);
int64_t win_abs_to_session_100ns(uint64_t abs_hns);
void win_play_saved_sound(void);

/* =========================================================================
 * Display capture (win_dxgi.c / linux_capture.c)
 * ========================================================================= */
void win_dxgi_set_target_short(uint32_t target_short);
int32_t win_dxgi_open(uint32_t *out_w, uint32_t *out_h, int32_t *out_is_nvidia);
int32_t win_dxgi_poll_ex(uint32_t timeout_ms);
int32_t win_dxgi_take_dirty(void);
int64_t win_dxgi_last_present_100ns(void);
uint64_t win_dxgi_device_ptr(void);
uint64_t win_dxgi_tex_ptr(void);
void win_dxgi_trim(void);
void win_dxgi_close(void);

/* =========================================================================
 * Audio capture (win_wasapi.c / linux_audio.c)
 * ========================================================================= */
void win_wasapi_set_audio_opts(int32_t enable_game, uint32_t game_vol,
                               int32_t enable_desk, uint32_t desk_vol,
                               uint32_t mic_vol);
void win_wasapi_set_game_pid(uint32_t pid);
void win_wasapi_set_mic_device(const uint8_t *id_utf8, size_t id_len);
int32_t win_wasapi_start(int32_t enable_mic);
void win_wasapi_stop(void);
uint32_t win_wasapi_drain_bytes_at(uint8_t *dst_bytes, size_t dst_cap,
                                   size_t dst_off_bytes, uint32_t max_frames,
                                   int32_t *out_all_zero);
int32_t win_wasapi_last_qpc_pending(int32_t ch, int64_t *out_qpc_hns,
                                    int32_t *out_dist_frames);

/* =========================================================================
 * Video/Audio encode and bitstream I/O (win_mf.c, win_io.c, nvenc_host.c / linux_encode.c)
 * ========================================================================= */
int32_t win_nvenc_encode_into(void *session, uint64_t d3d11_tex, int64_t pts_100ns,
                              int32_t force_idr, uint8_t *dst, size_t dst_cap,
                              uint32_t *out_len, int64_t *out_pts, int32_t *out_is_idr);
int32_t win_nvenc_take_overflow(uint8_t *dst, size_t dst_cap, uint32_t expected_len);
int32_t win_copy_from_ptr(uint64_t src_ptr, uint8_t *dst, size_t dst_cap, uint32_t len);
int32_t win_read_file_utf8(const uint8_t *path_utf8, size_t path_len,
                           uint8_t *dst, size_t dst_cap, uint32_t *out_len);
int32_t win_local_stamp(uint8_t *dst, size_t dst_cap, uint32_t *out_len);
int32_t win_read_seq_header(uint64_t nvenc_session, uint8_t *dst, size_t dst_cap, uint32_t *out_len);

int32_t win_extract_sps_pps(const uint8_t *annexb, size_t len,
                            uint8_t *sps_out, size_t sps_cap, uint32_t *sps_len,
                            uint8_t *pps_out, size_t pps_cap, uint32_t *pps_len);
int32_t win_extract_vps_sps_pps(const uint8_t *annexb, size_t len,
                                uint8_t *vps_out, size_t vps_cap, uint32_t *vps_len,
                                uint8_t *sps_out, size_t sps_cap, uint32_t *sps_len,
                                uint8_t *pps_out, size_t pps_cap, uint32_t *pps_len);
int32_t win_file_open_tmp(const uint8_t *path_utf8, size_t path_len, uint64_t *out_handle);
int32_t win_file_write(uint64_t handle, const uint8_t *data, size_t data_len);
int32_t win_file_write_annexb_avcc(uint64_t handle, const uint8_t *data, size_t data_cap,
                                   uint64_t offset, uint64_t pkt_len);
int32_t win_file_commit(uint64_t handle);
void win_file_abort(uint64_t handle);

int32_t win_mf_video_open(uint64_t d3d11_dev_ptr, uint32_t width, uint32_t height,
                          uint32_t fps, uint32_t bitrate_bps, int32_t codec_hevc,
                          uint64_t *out_handle, int32_t *out_is_hw);
int32_t win_mf_is_hevc(uint64_t handle);
int32_t win_mf_h264_encode(uint64_t handle, uint64_t d3d11_nv12_tex_ptr, int64_t pts_100ns,
                           int32_t force_idr, uint64_t *out_data, uint32_t *out_len,
                           int64_t *out_pts, int32_t *out_is_idr);
int32_t win_mf_h264_read_seq_header(uint64_t handle, uint8_t *dst, size_t dst_cap, uint32_t *out_len);
void win_mf_h264_close(uint64_t handle);

int32_t win_mf_aac_open(uint32_t sample_rate, uint32_t channels, uint32_t bitrate_bps,
                        uint64_t *out_handle);
int32_t win_mf_aac_push_bytes(uint64_t handle, const uint8_t *pcm_bytes, size_t pcm_len,
                              int64_t pts_100ns);
int32_t win_mf_aac_finish(uint64_t handle);
uint64_t win_mf_aac_data_len(uint64_t handle);
uint64_t win_mf_aac_count(uint64_t handle);
int32_t win_mf_aac_copy_data(uint64_t handle, uint8_t *dst, size_t dst_cap);
int32_t win_mf_aac_copy_meta(uint64_t handle, uint64_t *dst_offsets, size_t off_cap,
                             uint64_t *dst_lengths, size_t len_cap);
void win_mf_aac_close(uint64_t handle);

/* NVENC direct entry points (declared in nvenc_host.h; re-declared here if standalone) */
#ifndef BLIPPY_NVENC_HOST_H
typedef struct NvencSession NvencSession;
int nvenc_create_ex(void *d3d11_device, uint32_t width, uint32_t height, uint32_t fps,
                    uint32_t bitrate_bps, int use_bgra, int codec_hevc, NvencSession **out);
void nvenc_destroy(NvencSession *s);
#endif

/* =========================================================================
 * UI bridge & settings helpers (win_ui_bridge.c / linux_ui.c)
 * ========================================================================= */
int32_t bb_user_lang_id(void);
void bb_ui_prepare_env(void);
int32_t bb_app_dir(uint8_t *dst, size_t dst_cap, uint32_t *out_len);
int32_t bb_default_videos_dir(uint8_t *dst, size_t dst_cap, uint32_t *out_len);
int32_t bb_save_config_async(const uint8_t *path, size_t path_len,
                             const uint8_t *data, size_t data_len);
uint32_t bb_display_refresh_hz(void);
uint64_t bb_mono_now_ms(void);
int32_t bb_autostart_enabled(void);
int32_t bb_autostart_set(int32_t on);
int32_t bb_vk_name(uint32_t vk, uint8_t *dst, size_t dst_cap, uint32_t *out_len);
int32_t bb_tray_running(void);
int32_t bb_post_tray(uint32_t msg, uint64_t wparam);
int32_t bb_spawn_mode(int32_t mode, const uint8_t *arg, size_t arg_len);
int32_t bb_pick_folder(uint8_t *dst, size_t dst_cap, uint32_t *out_len);
int32_t bb_list_mics_json(uint8_t *dst, size_t dst_cap, uint32_t *out_len);
uint64_t bb_total_ram_bytes(void);
int32_t bb_clips_stats(const uint8_t *dir_utf8, size_t dir_len,
                       uint32_t *out_count, int64_t *out_last_unix);
int64_t bb_unix_now_sec(void);
void bb_hotkey_capture_arm(void);
int32_t bb_hotkey_capture_poll(uint32_t *out_vk, uint32_t *out_mods);
int32_t bb_https_get(const uint8_t *url, size_t url_len,
                     uint8_t *dst, size_t dst_cap, uint32_t *out_len);
int32_t bb_find_latest_tag(const uint8_t *json, size_t json_len,
                           uint8_t *out_tag, size_t tag_cap, uint32_t *out_len);
int32_t bb_apply_update(const uint8_t *target_utf8, size_t target_len);
int32_t bb_acquire_settings_mutex(void);
void bb_release_settings_mutex(void);
int32_t bb_win_set_frameless(uint64_t hwnd);
void bb_win_start_drag(uint64_t hwnd);
void bb_win_minimize(uint64_t hwnd);
void bb_win_toggle_maximize(uint64_t hwnd);
void bb_win_close(uint64_t hwnd);
void bb_win_set_fullscreen(uint64_t hwnd, int32_t on);
int32_t bb_win_is_fullscreen(uint64_t hwnd);
int32_t bb_ensure_font_path(uint8_t *dst, size_t dst_cap, uint32_t *out_len);
int32_t bb_win_client_size(uint64_t hwnd, float *out_w, float *out_h);
void bb_cursor_client_pt(uint64_t hwnd, float *out_x, float *out_y);
void bb_ed_set_wheel_zone(float tl_top_y, int32_t enabled);
int32_t bb_ed_poll_wheel(float *out_dy, float *out_dx, int32_t *out_ctrl,
                         int32_t *out_shift, float *out_x, float *out_y);
int32_t bb_ed_poll_ctrl_zoom(void);
int32_t bb_file_exists_utf8(const uint8_t *path, size_t path_len);
int32_t bb_read_file_utf8(const uint8_t *path, size_t path_len,
                          uint8_t *dst, size_t dst_cap, uint32_t *out_len);
int32_t bb_write_file_atomic(const uint8_t *path, size_t path_len,
                             const uint8_t *data, size_t data_len);
uint32_t bb_key_mods(void);

/* =========================================================================
 * Editor media & GPU preview (win_editor_mf.c, win_editor_gpu.c / linux_ui.c)
 * ========================================================================= */
int32_t bb_ed_probe(const uint8_t *path_utf8, size_t path_len,
                    uint64_t *out_dur_ms, uint32_t *out_w, uint32_t *out_h,
                    uint32_t *out_fps, uint32_t *out_hevc);
void bb_ed_req_preview(uint32_t slot, const uint8_t *path_utf8, size_t path_len,
                       uint64_t time_ms, uint32_t force_seek, uint32_t max_w,
                       uint32_t turns, uint32_t flip_x,
                       uint32_t cx_m, uint32_t cy_m, uint32_t cw_m, uint32_t ch_m);
void bb_ed_req_thumb(uint32_t slot, const uint8_t *path_utf8, size_t path_len,
                     uint64_t time_ms, uint32_t tw, uint32_t th);
void bb_ed_req_waveform(const uint8_t *path_utf8, size_t path_len, uint32_t buckets);
void bb_ed_req_probe(int32_t slot_idx, const uint8_t *path_utf8, size_t path_len);
void bb_ed_clear_queues(void);
int32_t bb_ed_poll_ready(uint64_t host, uint32_t *out_prev_w, uint32_t *out_prev_h,
                         uint8_t *out_wf_peaks, size_t wf_cap, uint32_t *out_wf_len,
                         uint32_t *out_thumbs_uploaded);
int32_t bb_ed_poll_probe(int32_t *out_slot_idx, uint64_t *out_dur_ms,
                         uint32_t *out_w, uint32_t *out_h, uint32_t *out_fps,
                         uint32_t *out_hevc);
void bb_ed_preview_close(void);
int32_t bb_ed_waveform(const uint8_t *path_utf8, size_t path_len,
                       uint8_t *out_peaks, size_t peaks_cap, uint32_t *out_filled);
int32_t bb_ed_list_clips_ex(const uint8_t *dir_utf8, size_t dir_len,
                            uint8_t *dst, size_t dst_cap, uint32_t *out_len);
int32_t bb_ed_create_folder(const uint8_t *parent_utf8, size_t parent_len,
                            const uint8_t *name_utf8, size_t name_len);
int32_t bb_ed_trash_file(const uint8_t *path_utf8, size_t path_len);
int32_t bb_ed_timestamp(uint8_t *dst, size_t dst_cap, uint32_t *out_len);
int32_t bb_ed_pick_folder_at(const uint8_t *initial_utf8, size_t init_len,
                             uint8_t *dst, size_t dst_cap, uint32_t *out_len);
int32_t bb_pick_mp4_open(uint8_t *dst, size_t dst_cap, uint32_t *out_len);
int32_t bb_pick_audio_open(uint8_t *dst, size_t dst_cap, uint32_t *out_len);
void bb_ed_export_set_extra_audio(const uint8_t *spec_utf8, size_t spec_len);
int32_t bb_ed_export_start(const uint8_t *src_utf8, size_t src_len,
                           const uint8_t *dst_utf8, size_t dst_len,
                           uint64_t in_ms, uint64_t out_ms,
                           uint32_t codec_hevc, uint32_t out_w, uint32_t out_h,
                           uint32_t out_fps, uint32_t bitrate_mbps,
                           uint32_t vol_pct, uint32_t muted);
int32_t bb_ed_export_multi_start(const uint8_t *spec_utf8, size_t spec_len,
                                 const uint8_t *dst_utf8, size_t dst_len,
                                 uint32_t codec_hevc, uint32_t out_w, uint32_t out_h,
                                 uint32_t out_fps, uint32_t bitrate_mbps);
int32_t bb_ed_export_poll(uint32_t *out_pct, int32_t *out_rc);
void bb_ed_export_cancel(void);

int32_t bb_ed_gpu_init(uint64_t host, int32_t x, int32_t y, int32_t w, int32_t h);
void bb_ed_gpu_set_rect(uint64_t host, int32_t x, int32_t y, int32_t w, int32_t h,
                        int32_t visible);
void bb_ed_gpu_set_timeline(const uint8_t *spec_utf8, size_t spec_len,
                            int32_t track_audio_muted);
void bb_ed_gpu_set_extra_audio(const uint8_t *spec_utf8, size_t spec_len);
void bb_ed_gpu_set_playing(int32_t playing);
void bb_ed_gpu_seek_ms(uint64_t pos_ms);
int32_t bb_ed_gpu_get_state(uint64_t *out_pos_ms, int32_t *out_playing,
                            uint32_t *out_fps_x10, uint32_t *out_dropped);
int32_t bb_ed_gpu_first_presented(void);
void bb_ed_gpu_close(void);

#ifdef __cplusplus
}
#endif

#endif /* BLIPPY_PLATFORM_API_H */
