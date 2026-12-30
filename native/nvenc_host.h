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

/* Encodes one D3D11 texture (BGRA if use_bgra!=0, else NV12).
 * Output pointer stays valid until the next nvenc_encode() or nvenc_destroy() call. */
int nvenc_encode(NvencSession *s, void *d3d11_tex, int64_t pts_100ns, int force_idr,
                 const uint8_t **out_data, uint32_t *out_len, int64_t *out_pts, int *out_is_idr);

/* Copies Annex-B SPS+PPS sequence header into buf. */
int nvenc_get_seq_header(NvencSession *s, uint8_t *buf, uint32_t cap, uint32_t *out_len);

void nvenc_destroy(NvencSession *s);

#ifdef __cplusplus
}
#endif

#endif /* BLIPPY_NVENC_HOST_H */
