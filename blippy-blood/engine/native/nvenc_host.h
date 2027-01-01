#ifndef BLIPPY_NVENC_HOST_H
#define BLIPPY_NVENC_HOST_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NvencSession NvencSession;

/* Returns 0 on success, non-zero NVENCSTATUS or negative error code on failure. */
int nvenc_create(void *d3d11_device, uint32_t width, uint32_t height, uint32_t fps,
                 uint32_t bitrate_bps, int use_bgra, NvencSession **out);

/* Same as nvenc_create, selecting HEVC/H.265 when codec_hevc != 0 (else H.264). */
int nvenc_create_ex(void *d3d11_device, uint32_t width, uint32_t height, uint32_t fps,
                    uint32_t bitrate_bps, int use_bgra, int codec_hevc, NvencSession **out);

/* Callback receiving an encoded Annex-B packet valid only for the duration of the call. */
typedef void (*nvenc_packet_cb)(const uint8_t *data, uint32_t len, int64_t pts_100ns, int is_idr, void *user);

/* Encodes one D3D11 texture (BGRA if use_bgra!=0, else NV12) and delivers the locked bitstream directly to cb without copying. */
int nvenc_encode_cb(NvencSession *s, void *d3d11_tex, int64_t pts_100ns, int force_idr,
                    nvenc_packet_cb cb, void *user);

/* Copies Annex-B SPS+PPS sequence header into buf. */
int nvenc_get_seq_header(NvencSession *s, uint8_t *buf, uint32_t cap, uint32_t *out_len);

/* Returns the driver's last error string for session, or "" if unavailable. */
const char *nvenc_last_error(void *session);

void nvenc_destroy(NvencSession *s);

#ifdef __cplusplus
}
#endif

#endif /* BLIPPY_NVENC_HOST_H */
