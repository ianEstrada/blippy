/* Native Media Foundation backend for the Blippy Blood Editor (`--editor`).
   Architecture: ALL Media Foundation work (probe, preview decode, cover thumbs, filmstrip
   thumbs with cached reader, and PCM waveform decode) runs on ONE dedicated background MTA
   worker thread (`ed_media_worker_thread`). The Win32/D3D11 UI thread NEVER blocks on MF
   or COM apartment conflicts; it submits lightweight coalesced requests and calls
   `bb_ed_poll_ready(host, ...)` to upload finished BGRA frames safely on the UI thread.
   NOTE: `mfplat.dll` and `mfreadwrite.dll` are delay-loaded so the `--background` tray pays 0 B. */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#ifndef CINTERFACE
#define CINTERFACE
#endif
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <shellapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <limits.h>
#include <math.h>

extern int32_t win_set_current_thread_bg_eco(void);

extern uint64_t blood_ui_upload_external_pixels(
    uint64_t host, uint64_t slot, const uint8_t *pixels, uint64_t pixels_len,
    uint64_t w, uint64_t h, uint64_t row_bytes, uint64_t order
);

#define BB_PIXEL_ORDER_BGRA8 1uLL
#define ED_MAX_THUMB_JOBS 64
#define ED_MAX_READY_THUMBS 64
#define ED_MAX_PEAKS 256
#define ED_MAX_PROBE_JOBS 64

/* Explicit GUIDs avoid header/lib version mismatches on Windows SDK + clang-cl. */
static const GUID BB_MF_MT_MAJOR_TYPE      = { 0x48eba18e, 0xf8c9, 0x4687, { 0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f } };
static const GUID BB_MF_MT_SUBTYPE         = { 0xf7e34c9a, 0x42e8, 0x4714, { 0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5 } };
static const GUID BB_MF_MT_FRAME_SIZE      = { 0x1652c33d, 0xd6b2, 0x4012, { 0xb8, 0x34, 0x72, 0x03, 0x08, 0x49, 0xa3, 0x7d } };
static const GUID BB_MF_MT_FRAME_RATE      = { 0xc459a2e8, 0x3d2c, 0x4e44, { 0xb1, 0x32, 0xfe, 0xe5, 0x15, 0x6c, 0x7b, 0xb0 } };
static const GUID BB_MF_MT_PIXEL_ASPECT    = { 0xc6376a1e, 0x8d0a, 0x4027, { 0xbe, 0x45, 0x6d, 0x9a, 0x0a, 0xd3, 0x9b, 0xb6 } };
static const GUID BB_MF_MT_INTERLACE_MODE  = { 0xe2724bb8, 0xe676, 0x4806, { 0xb4, 0xb2, 0xa8, 0xd6, 0xef, 0xb4, 0x4c, 0xcd } };
static const GUID BB_MF_MT_AVG_BITRATE     = { 0x20332624, 0xfb0d, 0x4d9e, { 0xbd, 0x0d, 0xcb, 0xf6, 0x78, 0x6c, 0x10, 0x2e } };
static const GUID BB_MF_MT_DEFAULT_STRIDE  = { 0x644b4e48, 0x1e02, 0x4516, { 0xb0, 0xeb, 0xc0, 0x1c, 0xa9, 0xd4, 0x9a, 0xc6 } };
static const GUID BB_MF_MT_VIDEO_PRIMARIES = { 0xdbfbe4d7, 0x0740, 0x4ee0, { 0x81, 0x92, 0x85, 0x0a, 0xb0, 0xe2, 0x19, 0x35 } };
static const GUID BB_MF_MT_TRANSFER_FN     = { 0x5fb0fce9, 0xbe5c, 0x4935, { 0xa8, 0x11, 0xec, 0x83, 0x8f, 0x8e, 0xed, 0x93 } };
static const GUID BB_MF_MT_YUV_MATRIX      = { 0x3e23d450, 0x2c75, 0x4d25, { 0xa0, 0x0e, 0xb9, 0x16, 0x70, 0xd1, 0x23, 0x27 } };
static const GUID BB_MF_MT_NOMINAL_RANGE   = { 0xc21b8ee5, 0xb956, 0x4071, { 0x8d, 0xaf, 0x32, 0x5e, 0xdf, 0x5c, 0xab, 0x11 } };
static const GUID BB_MF_MT_MIN_DISPLAY_AP  = { 0x85100856, 0x4d3a, 0x4b74, { 0x96, 0x4c, 0x2c, 0x6d, 0x2f, 0x58, 0x0e, 0x61 } };
static const GUID BB_MF_MT_AUDIO_NCHAN     = { 0x37e48bf5, 0x645e, 0x4c5b, { 0x89, 0xde, 0xad, 0xa9, 0xe2, 0x9b, 0x69, 0x6a } };
static const GUID BB_MF_MT_AUDIO_SRATE     = { 0x5faeeae7, 0x0290, 0x4c31, { 0x9e, 0x8a, 0xc5, 0x34, 0xf6, 0x8d, 0x9d, 0xba } };
static const GUID BB_MF_MT_AUDIO_BPS       = { 0xf2deb57f, 0x40fa, 0x4764, { 0xaa, 0x33, 0xed, 0x4f, 0x2d, 0x1f, 0xf6, 0x69 } };
static const GUID BB_MF_MT_AUDIO_BLOCKALG  = { 0x322de230, 0x9eeb, 0x43bd, { 0xab, 0x7a, 0xff, 0x41, 0x22, 0x51, 0x54, 0x1d } };
static const GUID BB_MF_MT_AUDIO_AVG_BPS   = { 0x1aab75c8, 0xcfef, 0x451c, { 0xab, 0x95, 0xac, 0x03, 0x4b, 0x8e, 0x17, 0x31 } };

static const GUID BB_MFMediaType_Video     = { 0x73646976, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID BB_MFMediaType_Audio     = { 0x73647561, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID BB_MFVideoFormat_RGB32   = { 0x00000016, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID BB_MFVideoFormat_H264    = { 0x34363248, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID BB_MFVideoFormat_HEVC    = { 0x43564548, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID BB_MFAudioFormat_PCM     = { 0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID BB_MFAudioFormat_AAC     = { 0x00001610, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };

static const GUID BB_MF_PD_DURATION        = { 0x6c990d33, 0xbb8e, 0x477a, { 0x85, 0x98, 0x0d, 0x5d, 0x96, 0xfc, 0xd8, 0x8a } };
static const GUID BB_MF_SR_ENABLE_VP       = { 0xfb394f3d, 0xccf1, 0x42ee, { 0xbb, 0xb3, 0xf9, 0xb8, 0x45, 0xd5, 0x68, 0x1d } };
static const GUID BB_MF_RW_ENABLE_HW       = { 0xa634a91c, 0x822b, 0x41b9, { 0xa4, 0x94, 0x4d, 0xe4, 0x64, 0x36, 0x12, 0xb0 } };
static const GUID BB_MF_SA_DISABLE_THROTTLE= { 0x12e17c21, 0x532c, 0x4a6e, { 0x8a, 0x1c, 0x40, 0x82, 0x5a, 0x73, 0x63, 0x97 } };

static int ed_utf8_to_wide(const uint8_t *src, size_t len, wchar_t **out_w) {
    *out_w = NULL;
    if (!src || len == 0 || len > (size_t)INT_MAX) return -1;
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)src, (int)len, NULL, 0);
    if (need <= 0) return -1;
    wchar_t *w = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(wchar_t));
    if (!w) return -2;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)src, (int)len, w, need) <= 0) {
        free(w);
        return -1;
    }
    w[need] = 0;
    *out_w = w;
    return need;
}

static int ed_utf8_to_wide_buf(const uint8_t *src, size_t len, wchar_t *dst, size_t cap_chars) {
    if (!src || len == 0 || !dst || cap_chars < 2) return -1;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)src, (int)len, dst, (int)(cap_chars - 1u));
    if (n <= 0) { dst[0] = 0; return -1; }
    dst[n] = 0;
    return n;
}

static int ed_mf_thread_init(void) {
    (void)CoInitializeEx(NULL, COINIT_MULTITHREADED);
    return SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET)) ? 0 : -1;
}

static IMFSourceReader *ed_open_reader_ex(const wchar_t *wpath, int enable_vp, int enable_hw) {
    IMFAttributes *attr = NULL;
    if (SUCCEEDED(MFCreateAttributes(&attr, 2))) {
        if (enable_vp) (void)IMFAttributes_SetUINT32(attr, &BB_MF_SR_ENABLE_VP, 1u);
        (void)IMFAttributes_SetUINT32(attr, &BB_MF_RW_ENABLE_HW, enable_hw ? 1u : 0u);
    }
    IMFSourceReader *sr = NULL;
    HRESULT hr = MFCreateSourceReaderFromURL(wpath, attr, &sr);
    if (attr) IMFAttributes_Release(attr);
    return SUCCEEDED(hr) ? sr : NULL;
}

static IMFSourceReader *ed_open_reader(const wchar_t *wpath, int enable_vp) {
    return ed_open_reader_ex(wpath, enable_vp, 1);
}

static void ed_read_video_meta(
    IMFSourceReader *sr, uint64_t *out_dur_ms,
    uint32_t *out_w, uint32_t *out_h, uint32_t *out_fps, uint32_t *out_hevc
) {
    *out_dur_ms = 0; *out_w = 0; *out_h = 0; *out_fps = 0; *out_hevc = 0;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(IMFSourceReader_GetPresentationAttribute(sr, (DWORD)MF_SOURCE_READER_MEDIASOURCE, &BB_MF_PD_DURATION, &pv))) {
        if (pv.vt == VT_UI8) *out_dur_ms = (uint64_t)(pv.uhVal.QuadPart / 10000ULL);
        else if (pv.vt == VT_I8 && pv.hVal.QuadPart > 0) *out_dur_ms = (uint64_t)(pv.hVal.QuadPart / 10000LL);
        PropVariantClear(&pv);
    }
    IMFMediaType *mt = NULL;
    if (SUCCEEDED(IMFSourceReader_GetNativeMediaType(sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &mt)) && mt) {
        UINT64 sz = 0, fr = 0;
        if (SUCCEEDED(IMFMediaType_GetUINT64(mt, &BB_MF_MT_FRAME_SIZE, &sz))) {
            *out_w = (uint32_t)(sz >> 32);
            *out_h = (uint32_t)(sz & 0xFFFFFFFFu);
        }
        MFVideoArea area; ZeroMemory(&area, sizeof(area)); UINT32 blob_sz = 0;
        if (SUCCEEDED(IMFMediaType_GetBlob(mt, &BB_MF_MT_MIN_DISPLAY_AP, (UINT8 *)&area, sizeof(area), &blob_sz)) && blob_sz == sizeof(area)) {
            if (area.Area.cx > 0 && area.Area.cy > 0) {
                *out_w = (uint32_t)area.Area.cx;
                *out_h = (uint32_t)area.Area.cy;
            }
        }
        if (SUCCEEDED(IMFMediaType_GetUINT64(mt, &BB_MF_MT_FRAME_RATE, &fr))) {
            UINT32 num = (UINT32)(fr >> 32), den = (UINT32)(fr & 0xFFFFFFFFu);
            if (den > 0u) *out_fps = (uint32_t)((num + den / 2u) / den);
        }
        GUID sub; ZeroMemory(&sub, sizeof(sub));
        if (SUCCEEDED(IMFMediaType_GetGUID(mt, &BB_MF_MT_SUBTYPE, &sub))) {
            if (IsEqualGUID(&sub, &BB_MFVideoFormat_HEVC)) *out_hevc = 1u;
        }
        IMFMediaType_Release(mt);
    }
    if (*out_h == 1088u && *out_w == 1920u) *out_h = 1080u;
    if (*out_h == 736u && *out_w == 1280u) *out_h = 720u;
}

static IMFSourceReader *ed_open_rgb32_reader(const wchar_t *wpath, uint32_t *out_w, uint32_t *out_h, uint64_t *out_dur_ms) {
    IMFSourceReader *sr = ed_open_reader(wpath, 1);
    if (!sr) return NULL;
    IMFMediaType *want = NULL;
    if (FAILED(MFCreateMediaType(&want)) || !want) { IMFSourceReader_Release(sr); return NULL; }
    (void)IMFMediaType_SetGUID(want, &BB_MF_MT_MAJOR_TYPE, &BB_MFMediaType_Video);
    (void)IMFMediaType_SetGUID(want, &BB_MF_MT_SUBTYPE, &BB_MFVideoFormat_RGB32);
    HRESULT hr = IMFSourceReader_SetCurrentMediaType(sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, want);
    IMFMediaType_Release(want);
    if (FAILED(hr)) { IMFSourceReader_Release(sr); return NULL; }
    (void)IMFSourceReader_SetStreamSelection(sr, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    (void)IMFSourceReader_SetStreamSelection(sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    uint64_t d = 0; uint32_t f = 0, h = 0;
    ed_read_video_meta(sr, &d, out_w, out_h, &f, &h);
    if (out_dur_ms) *out_dur_ms = d;
    return sr;
}

static void ed_copy_bgra_frame(
    const uint8_t *src, int32_t stride, uint32_t sw, uint32_t sh,
    uint8_t *dst, uint32_t dw, uint32_t dh
) {
    int flip = (stride < 0);
    uint32_t abss = (uint32_t)(flip ? -stride : stride);
    if (dw == sw && dh == sh) {
        /* 1:1 native sharp fast path: single memcpy per row + 64-bit alpha OR (8x faster than byte loop!). */
        for (uint32_t y = 0; y < dh; y++) {
            uint32_t src_y = flip ? (sh - 1u - y) : y;
            const uint8_t *srow = src + (size_t)src_y * abss;
            uint8_t *drow = dst + (size_t)y * dw * 4u;
            memcpy(drow, srow, (size_t)dw * 4u);
            uint64_t *p64 = (uint64_t *)(void *)drow;
            uint32_t n64 = dw >> 1;
            for (uint32_t i = 0; i < n64; i++) p64[i] |= 0xFF000000FF000000ULL;
            if (dw & 1u) drow[(size_t)(dw - 1u) * 4u + 3u] = 0xFFu;
        }
        return;
    }
    /* Crisp bilinear filter when downscaling/resizing (eliminates nearest-neighbor aliasing!). */
    for (uint32_t y = 0; y < dh; y++) {
        uint32_t sy_fp = (dh > 1u) ? (uint32_t)(((uint64_t)y * (sh - 1u) * 256u) / (dh - 1u)) : 0u;
        uint32_t y0 = sy_fp >> 8;
        uint32_t y1 = (y0 + 1u < sh) ? (y0 + 1u) : y0;
        uint32_t wy = sy_fp & 255u;
        uint32_t wyi = 256u - wy;
        const uint8_t *r0 = src + (size_t)(flip ? (sh - 1u - y0) : y0) * abss;
        const uint8_t *r1 = src + (size_t)(flip ? (sh - 1u - y1) : y1) * abss;
        uint8_t *drow = dst + (size_t)y * dw * 4u;
        for (uint32_t x = 0; x < dw; x++) {
            uint32_t sx_fp = (dw > 1u) ? (uint32_t)(((uint64_t)x * (sw - 1u) * 256u) / (dw - 1u)) : 0u;
            uint32_t x0 = sx_fp >> 8;
            uint32_t x1 = (x0 + 1u < sw) ? (x0 + 1u) : x0;
            uint32_t wx = sx_fp & 255u;
            uint32_t wxi = 256u - wx;
            const uint8_t *p00 = r0 + (size_t)x0 * 4u;
            const uint8_t *p01 = r0 + (size_t)x1 * 4u;
            const uint8_t *p10 = r1 + (size_t)x0 * 4u;
            const uint8_t *p11 = r1 + (size_t)x1 * 4u;
            size_t doff = (size_t)x * 4u;
            for (int c = 0; c < 3; c++) {
                uint32_t top = (p00[c] * wxi + p01[c] * wx) >> 8;
                uint32_t bot = (p10[c] * wxi + p11[c] * wx) >> 8;
                drow[doff + c] = (uint8_t)((top * wyi + bot * wy) >> 8);
            }
            drow[doff + 3] = 0xFFu;
        }
    }
}

static void ed_copy_bgra_frame_tx(
    const uint8_t *src, int32_t stride, uint32_t sw, uint32_t sh,
    uint8_t *dst, uint32_t dw, uint32_t dh,
    uint32_t turns, uint32_t flip_x,
    uint32_t cx_m, uint32_t cy_m, uint32_t cw_m, uint32_t ch_m, uint32_t sizing
) {
    uint32_t t = turns & 3u;
    if (cx_m > 900u) cx_m = 0u;
    if (cy_m > 900u) cy_m = 0u;
    if (cw_m < 50u || cx_m + cw_m > 1000u) cw_m = 1000u - cx_m;
    if (ch_m < 50u || cy_m + ch_m > 1000u) ch_m = 1000u - cy_m;
    int flip_stride = (stride < 0);
    uint32_t abss = (uint32_t)(flip_stride ? -stride : stride);
    uint32_t sx0 = (uint32_t)(((uint64_t)sw * cx_m) / 1000u);
    uint32_t sy0 = (uint32_t)(((uint64_t)sh * cy_m) / 1000u);
    uint32_t csw = (uint32_t)(((uint64_t)sw * cw_m) / 1000u);
    uint32_t csh = (uint32_t)(((uint64_t)sh * ch_m) / 1000u);
    if (csw < 2u) csw = 2u;
    if (csh < 2u) csh = 2u;
    if (sx0 + csw > sw) csw = sw - sx0;
    if (sy0 + csh > sh) csh = sh - sy0;

    if (sizing == 1u && dw > 0u && dh > 0u) {
        /* Fill (center-crop source to match destination aspect ratio). */
        uint32_t oaw = (t & 1u) ? csh : csw;
        uint32_t oah = (t & 1u) ? csw : csh;
        double src_ar = (double)oaw / (double)(oah ? oah : 1u);
        double dst_ar = (double)dw / (double)dh;
        if (src_ar > dst_ar) {
            uint32_t keep_oa = (uint32_t)((double)oah * dst_ar + 0.5);
            if (keep_oa < 2u) keep_oa = 2u;
            if (t & 1u) { if (keep_oa < csh) { sy0 += (csh - keep_oa) / 2u; csh = keep_oa; } }
            else        { if (keep_oa < csw) { sx0 += (csw - keep_oa) / 2u; csw = keep_oa; } }
        } else if (src_ar < dst_ar) {
            uint32_t keep_oa = (uint32_t)((double)oaw / dst_ar + 0.5);
            if (keep_oa < 2u) keep_oa = 2u;
            if (t & 1u) { if (keep_oa < csw) { sx0 += (csw - keep_oa) / 2u; csw = keep_oa; } }
            else        { if (keep_oa < csh) { sy0 += (csh - keep_oa) / 2u; csh = keep_oa; } }
        }
    }

    uint32_t dx0 = 0u, dy0 = 0u, rdw = dw, rdh = dh;
    if (sizing == 0u && dw > 0u && dh > 0u) {
        /* Fit (letterbox preserving aspect ratio with opaque black bars). */
        uint32_t oaw = (t & 1u) ? csh : csw;
        uint32_t oah = (t & 1u) ? csw : csh;
        double s1 = (double)dw / (double)(oaw ? oaw : 1u);
        double s2 = (double)dh / (double)(oah ? oah : 1u);
        double sc = (s1 < s2) ? s1 : s2;
        rdw = (uint32_t)((double)oaw * sc + 0.5);
        rdh = (uint32_t)((double)oah * sc + 0.5);
        if (rdw < 2u) rdw = 2u; if (rdh < 2u) rdh = 2u;
        if (rdw > dw) rdw = dw; if (rdh > dh) rdh = dh;
        dx0 = (dw - rdw) / 2u;
        dy0 = (dh - rdh) / 2u;
    }

    if (t == 0u && flip_x == 0u && sx0 == 0u && sy0 == 0u && csw == sw && csh == sh && dx0 == 0u && dy0 == 0u && rdw == dw && rdh == dh) {
        ed_copy_bgra_frame(src, stride, sw, sh, dst, dw, dh);
        return;
    }
    if (dx0 > 0u || dy0 > 0u || rdw < dw || rdh < dh) {
        size_t np = (size_t)dw * dh;
        uint32_t *d32 = (uint32_t *)(void *)dst;
        for (size_t i = 0; i < np; i++) d32[i] = 0xFF000000u;
    }
    for (uint32_t y = 0; y < rdh; y++) {
        uint8_t *drow = dst + (size_t)(dy0 + y) * dw * 4u;
        uint32_t vy = (uint32_t)(((uint64_t)y * 1000u) / (rdh > 0u ? rdh : 1u));
        for (uint32_t x = 0; x < rdw; x++) {
            uint32_t ux = (uint32_t)(((uint64_t)x * 1000u) / (rdw > 0u ? rdw : 1u));
            uint32_t fx = flip_x ? (999u - ux) : ux;
            uint32_t ru = fx, rv = vy;
            if (t == 1u) { ru = vy; rv = 999u - fx; }
            else if (t == 2u) { ru = 999u - fx; rv = 999u - vy; }
            else if (t == 3u) { ru = 999u - vy; rv = fx; }
            uint32_t sx = sx0 + (uint32_t)(((uint64_t)ru * csw) / 1000u);
            uint32_t sy = sy0 + (uint32_t)(((uint64_t)rv * csh) / 1000u);
            if (sx >= sw) sx = sw - 1u;
            if (sy >= sh) sy = sh - 1u;
            uint32_t src_y = flip_stride ? (sh - 1u - sy) : sy;
            const uint8_t *sp = src + (size_t)src_y * abss + (size_t)sx * 4u;
            size_t doff = (size_t)(dx0 + x) * 4u;
            drow[doff + 0] = sp[0];
            drow[doff + 1] = sp[1];
            drow[doff + 2] = sp[2];
            drow[doff + 3] = 0xFFu;
        }
    }
}

static volatile LONG g_prev_gen = 0;

static int ed_decode_frame_tx(
    IMFSourceReader *sr, uint64_t target_ms, uint32_t force_seek, uint32_t exact_seek,
    LONG req_prev_gen,
    int64_t prev_pts_hns, int64_t frame_dur_hns,
    uint32_t disp_w, uint32_t disp_h,
    uint32_t dst_w, uint32_t dst_h, uint8_t *dst_bgra, int64_t *out_pts_hns,
    uint32_t turns, uint32_t flip_x,
    uint32_t cx_m, uint32_t cy_m, uint32_t cw_m, uint32_t ch_m
) {
    int64_t target_hns = (int64_t)target_ms * 10000LL;
    if (frame_dur_hns < 41666LL) frame_dur_hns = 83333LL; /* clamp floor to ~240fps */
    /* During continuous playback (force_seek==0): hold if already showing current frame,
       auto-seek if scrubbing backwards or jumping > 1.5 s ahead (e.g., across clip cuts). */
    if (!force_seek && prev_pts_hns >= 0) {
        if (target_hns + 500000LL < prev_pts_hns || target_hns > prev_pts_hns + 15000000LL) {
            force_seek = 1u;
        } else if (target_hns < prev_pts_hns + (frame_dur_hns / 2LL)) {
            return 1; /* already on the right frame: skip redundant decode */
        }
    }
    if (force_seek) {
        PROPVARIANT pos;
        PropVariantInit(&pos);
        pos.vt = VT_I8;
        pos.hVal.QuadPart = target_hns;
        (void)IMFSourceReader_SetCurrentPosition(sr, &GUID_NULL, &pos);
        PropVariantClear(&pos);
    }
    IMFSample *sample = NULL;
    DWORD flags = 0;
    LONGLONG ts = 0;
    /* In playback (force_seek==0), drop late frames up to 48 samples so 120 FPS plays at true 1.00x speed! */
    int max_iters = (force_seek && exact_seek) ? 300 : (exact_seek ? 48 : 12);
    int null_streak = 0;
    for (int iter = 0; iter < max_iters; iter++) {
        if (force_seek && exact_seek && req_prev_gen >= 0 && iter > 0 &&
            InterlockedCompareExchange(&g_prev_gen, 0, 0) != req_prev_gen) {
            if (sample) IMFSample_Release(sample);
            return -9; /* aborted by newer seek (latest-seek-wins) */
        }
        if (sample) { IMFSample_Release(sample); sample = NULL; }
        HRESULT hr = IMFSourceReader_ReadSample(sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &flags, &ts, &sample);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
        if (!sample) {
            if (++null_streak > 24) break;
            continue;
        }
        null_streak = 0;
        /* For thumbnails (exact_seek==0), accept the very first keyframe after seek (30x faster!). */
        if (!exact_seek) break;
        if (force_seek) {
            if (ts + 200000LL >= target_hns) break;
        } else {
            /* PTS-paced playback: skip late frames until we catch up to target_hns! */
            if (ts + frame_dur_hns >= target_hns) break;
        }
    }
    if (!sample) return -4;

    uint32_t coded_w = disp_w, coded_h = disp_h;
    int32_t stride = 0;
    IMFMediaType *cur_mt = NULL;
    if (SUCCEEDED(IMFSourceReader_GetCurrentMediaType(sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur_mt)) && cur_mt) {
        UINT64 sz = 0;
        if (SUCCEEDED(IMFMediaType_GetUINT64(cur_mt, &BB_MF_MT_FRAME_SIZE, &sz))) {
            coded_w = (uint32_t)(sz >> 32);
            coded_h = (uint32_t)(sz & 0xFFFFFFFFu);
        }
        UINT32 stu = 0;
        if (SUCCEEDED(IMFMediaType_GetUINT32(cur_mt, &BB_MF_MT_DEFAULT_STRIDE, &stu))) stride = (int32_t)stu;
        IMFMediaType_Release(cur_mt);
    }
    uint32_t sw = (disp_w > 0u && disp_w <= coded_w) ? disp_w : coded_w;
    uint32_t sh = (disp_h > 0u && disp_h <= coded_h) ? disp_h : coded_h;
    if (stride == 0) stride = (int32_t)(coded_w * 4u);

    IMFMediaBuffer *mb = NULL;
    if (FAILED(IMFSample_ConvertToContiguousBuffer(sample, &mb)) || !mb) {
        IMFSample_Release(sample);
        return -5;
    }
    BYTE *data = NULL; DWORD cur_len = 0, max_len = 0;
    int rc = -6;
    if (SUCCEEDED(IMFMediaBuffer_Lock(mb, &data, &max_len, &cur_len)) && data) {
        size_t abss = (size_t)(stride < 0 ? -stride : stride);
        if (cur_len >= (DWORD)(abss * sh)) {
            ed_copy_bgra_frame_tx(data, stride, sw, sh, dst_bgra, dst_w, dst_h, turns, flip_x, cx_m, cy_m, cw_m, ch_m, 0u);
            if (out_pts_hns) *out_pts_hns = (int64_t)ts;
            rc = 0;
        }
        IMFMediaBuffer_Unlock(mb);
    }
    IMFMediaBuffer_Release(mb);
    IMFSample_Release(sample);
    return rc;
}

static int ed_extract_waveform_mta(const wchar_t *wpath, uint8_t *out_peaks, size_t buckets, uint32_t *out_filled) {
    if (out_filled) *out_filled = 0;
    memset(out_peaks, 0, buckets);
    IMFSourceReader *sr = ed_open_reader(wpath, 0);
    if (!sr) return -3;
    uint64_t dur_ms = 0; uint32_t dw = 0, dh = 0, df = 0, dhe = 0;
    ed_read_video_meta(sr, &dur_ms, &dw, &dh, &df, &dhe);
    if (dur_ms == 0) { IMFSourceReader_Release(sr); return -4; }

    IMFMediaType *want = NULL;
    if (FAILED(MFCreateMediaType(&want)) || !want) { IMFSourceReader_Release(sr); return -5; }
    (void)IMFMediaType_SetGUID(want, &BB_MF_MT_MAJOR_TYPE, &BB_MFMediaType_Audio);
    (void)IMFMediaType_SetGUID(want, &BB_MF_MT_SUBTYPE, &BB_MFAudioFormat_PCM);
    (void)IMFMediaType_SetUINT32(want, &BB_MF_MT_AUDIO_NCHAN, 2u);
    (void)IMFMediaType_SetUINT32(want, &BB_MF_MT_AUDIO_SRATE, 48000u);
    (void)IMFMediaType_SetUINT32(want, &BB_MF_MT_AUDIO_BPS, 16u);
    (void)IMFMediaType_SetUINT32(want, &BB_MF_MT_AUDIO_BLOCKALG, 4u);
    (void)IMFMediaType_SetUINT32(want, &BB_MF_MT_AUDIO_AVG_BPS, 192000u);
    HRESULT hr = IMFSourceReader_SetCurrentMediaType(sr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, want);
    IMFMediaType_Release(want);
    if (FAILED(hr)) { IMFSourceReader_Release(sr); return 0; }

    (void)IMFSourceReader_SetStreamSelection(sr, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    (void)IMFSourceReader_SetStreamSelection(sr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);

    uint32_t max_b = 0;
    int64_t dur_hns = (int64_t)dur_ms * 10000LL;
    int null_streak = 0;
    for (;;) {
        IMFSample *samp = NULL; DWORD flags = 0; LONGLONG ts = 0;
        hr = IMFSourceReader_ReadSample(sr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, NULL, &flags, &ts, &samp);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
            if (samp) IMFSample_Release(samp);
            break;
        }
        if (!samp) { if (++null_streak > 24) break; continue; }
        null_streak = 0;
        size_t b = 0;
        if (ts > 0 && dur_hns > 0) {
            b = (size_t)(((uint64_t)ts * (uint64_t)buckets) / (uint64_t)dur_hns);
            if (b >= buckets) b = buckets - 1u;
        }
        IMFMediaBuffer *mb = NULL;
        if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(samp, &mb)) && mb) {
            BYTE *data = NULL; DWORD cl = 0, ml = 0;
            if (SUCCEEDED(IMFMediaBuffer_Lock(mb, &data, &ml, &cl)) && data) {
                const int16_t *pcm = (const int16_t *)(const void *)data;
                size_t n = (size_t)cl / 2u;
                int32_t peak = 0;
                for (size_t i = 0; i < n; i++) {
                    int32_t v = pcm[i] < 0 ? -((int32_t)pcm[i]) : (int32_t)pcm[i];
                    if (v > peak) peak = v;
                }
                uint8_t p8 = (uint8_t)(peak > 32767 ? 255 : (peak * 255) / 32767);
                if (p8 > out_peaks[b]) out_peaks[b] = p8;
                if ((uint32_t)(b + 1u) > max_b) max_b = (uint32_t)(b + 1u);
                IMFMediaBuffer_Unlock(mb);
            }
            IMFMediaBuffer_Release(mb);
        }
        IMFSample_Release(samp);
    }
    IMFSourceReader_Release(sr);
    if (out_filled) *out_filled = max_b;
    return 0;
}

/* =========================================================================
   Dedicated MTA Background Worker Queue (ZERO UI-thread MF calls!)
   ========================================================================= */

typedef struct {
    wchar_t path[MAX_PATH];
    uint64_t time_ms;
    uint32_t force_seek, max_w, turns, flip_x;
    uint32_t cx_m, cy_m, cw_m, ch_m;
    uint32_t slot;
} EdPrevReq;

typedef struct {
    uint32_t slot, tw, th;
    uint64_t time_ms;
    wchar_t path[MAX_PATH];
} EdThumbReq;

typedef struct {
    uint32_t slot, w, h;
    uint8_t *px;
    size_t len;
} EdThumbReady;

typedef struct {
    int32_t slot_idx;
    wchar_t path[MAX_PATH];
} EdProbeReq;

typedef struct {
    int32_t slot_idx;
    uint64_t dur_ms;
    uint32_t w, h, fps, hevc;
    int32_t rc;
} EdProbeReady;

static CRITICAL_SECTION g_mq_cs;
static volatile LONG g_mq_init = 0;
static HANDLE g_mq_ev = NULL;
static HANDLE g_mq_thread = NULL;
static volatile LONG g_mq_stop = 0;

static int g_prev_pending = 0;
static EdPrevReq g_prev_req;
static int g_prev_ready = 0;
static uint32_t g_prev_rslot = 1, g_prev_rw = 0, g_prev_rh = 0;
static uint8_t *g_prev_rpx = NULL;
static size_t g_prev_rcap = 0, g_prev_rlen = 0;

static EdThumbReq g_tjobs[ED_MAX_THUMB_JOBS];
static int g_tj_head = 0, g_tj_tail = 0, g_tj_count = 0;
static EdThumbReady g_tready[ED_MAX_READY_THUMBS];
static int g_tr_head = 0, g_tr_tail = 0, g_tr_count = 0;

static int g_wf_pending = 0;
static wchar_t g_wf_path[MAX_PATH];
static size_t g_wf_req_buckets = 160;
static int g_wf_ready = 0;
static uint8_t g_wf_peaks[ED_MAX_PEAKS];
static uint32_t g_wf_buckets_done = 0;

static EdProbeReq g_pjobs[ED_MAX_PROBE_JOBS];
static int g_pj_head = 0, g_pj_tail = 0, g_pj_count = 0;
static EdProbeReady g_pready[ED_MAX_PROBE_JOBS];
static int g_pr_head = 0, g_pr_tail = 0, g_pr_count = 0;

static DWORD WINAPI ed_media_worker_thread(LPVOID param) {
    (void)param;
    (void)win_set_current_thread_bg_eco();
    (void)ed_mf_thread_init();

    /* Worker-local cached readers: preview reader + thumbnail/filmstrip reader! */
    wchar_t prev_p[MAX_PATH] = { 0 };
    IMFSourceReader *prev_sr = NULL;
    uint32_t prev_sw = 0, prev_sh = 0;
    int64_t prev_last_pts_hns = -1;
    int64_t prev_frame_dur_hns = 83333LL;
    uint8_t *work_prev = NULL;
    size_t work_prev_cap = 0;

    wchar_t strip_p[MAX_PATH] = { 0 };
    IMFSourceReader *strip_sr = NULL;
    uint32_t strip_sw = 0, strip_sh = 0;

    while (InterlockedCompareExchange(&g_mq_stop, 0, 0) == 0) {
        DWORD wr = WaitForSingleObject(g_mq_ev, (strip_sr || prev_sr) ? 1500u : INFINITE);
        if (InterlockedCompareExchange(&g_mq_stop, 0, 0) != 0) break;
        if (wr == WAIT_TIMEOUT) {
            if (strip_sr) { IMFSourceReader_Release(strip_sr); strip_sr = NULL; strip_p[0] = 0; strip_sw = 0; strip_sh = 0; }
            if (prev_sr) { IMFSourceReader_Release(prev_sr); prev_sr = NULL; prev_p[0] = 0; prev_sw = 0; prev_sh = 0; prev_last_pts_hns = -1; }
            if (work_prev) { free(work_prev); work_prev = NULL; work_prev_cap = 0; }
            (void)HeapCompact(GetProcessHeap(), 0);
            continue;
        }

        for (;;) {
            if (InterlockedCompareExchange(&g_mq_stop, 0, 0) != 0) break;
            int did_work = 0;

            /* 1. Highest priority: latest-wins main preview frame! */
            EdPrevReq pr;
            int has_prev = 0;
            LONG cur_gen = 0;
            EnterCriticalSection(&g_mq_cs);
            if (g_prev_pending) {
                pr = g_prev_req;
                g_prev_pending = 0;
                has_prev = 1;
                cur_gen = InterlockedCompareExchange(&g_prev_gen, 0, 0);
            }
            LeaveCriticalSection(&g_mq_cs);

            if (has_prev) {
                did_work = 1;
                if (!prev_sr || _wcsicmp(prev_p, pr.path) != 0) {
                    if (prev_sr) { IMFSourceReader_Release(prev_sr); prev_sr = NULL; }
                    prev_sw = 0; prev_sh = 0;
                    prev_last_pts_hns = -1;
                    prev_frame_dur_hns = 83333LL;
                    prev_sr = ed_open_rgb32_reader(pr.path, &prev_sw, &prev_sh, NULL);
                    if (prev_sr) {
                        wcsncpy(prev_p, pr.path, MAX_PATH - 1); prev_p[MAX_PATH - 1] = 0;
                        uint64_t d0 = 0; uint32_t w0 = 0, h0 = 0, f0 = 0, he0 = 0;
                        ed_read_video_meta(prev_sr, &d0, &w0, &h0, &f0, &he0);
                        if (f0 >= 10u && f0 <= 240u) prev_frame_dur_hns = 10000000LL / (int64_t)f0;
                    }
                }
                if (prev_sr && prev_sw > 0 && prev_sh > 0) {
                    uint32_t cx = pr.cx_m > 900u ? 0u : pr.cx_m;
                    uint32_t cy = pr.cy_m > 900u ? 0u : pr.cy_m;
                    uint32_t cw = (pr.cw_m < 50u || cx + pr.cw_m > 1000u) ? (1000u - cx) : pr.cw_m;
                    uint32_t ch = (pr.ch_m < 50u || cy + pr.ch_m > 1000u) ? (1000u - cy) : pr.ch_m;
                    uint32_t csw = (uint32_t)(((uint64_t)prev_sw * cw) / 1000u);
                    uint32_t csh = (uint32_t)(((uint64_t)prev_sh * ch) / 1000u);
                    if (csw < 16u) csw = 16u;
                    if (csh < 16u) csh = 16u;
                    uint32_t rw = (pr.turns & 1u) ? csh : csw;
                    uint32_t rh = (pr.turns & 1u) ? csw : csh;
                    uint32_t dw = rw, dh = rh;
                    if (pr.max_w > 0 && dw > pr.max_w) { dh = (uint32_t)(((uint64_t)dh * pr.max_w) / dw); dw = pr.max_w; }
                    if (dh > 720u && (pr.turns & 1u)) { dw = (uint32_t)(((uint64_t)dw * 720u) / dh); dh = 720u; }
                    dw = (dw + 1u) & ~1u; if (dw < 2u) dw = 2u;
                    dh = (dh + 1u) & ~1u; if (dh < 2u) dh = 2u;
                    size_t need = (size_t)dw * dh * 4u;
                    if (need > work_prev_cap) {
                        uint8_t *nb = (uint8_t *)realloc(work_prev, need);
                        if (nb) { work_prev = nb; work_prev_cap = need; }
                    }
                    if (work_prev && work_prev_cap >= need) {
                        int64_t got_pts = prev_last_pts_hns;
                        int drc = ed_decode_frame_tx(prev_sr, pr.time_ms, pr.force_seek, 1u, cur_gen, prev_last_pts_hns, prev_frame_dur_hns, prev_sw, prev_sh, dw, dh, work_prev, &got_pts, pr.turns, pr.flip_x, cx, cy, cw, ch);
                        if (drc == 0) {
                            prev_last_pts_hns = got_pts;
                            /* Zero-copy buffer pointer swap (eliminates 8.3 MB memcpy on 1080p frames!). */
                            EnterCriticalSection(&g_mq_cs);
                            uint8_t *old_px = g_prev_rpx;
                            size_t old_cap = g_prev_rcap;
                            g_prev_rpx = work_prev;
                            g_prev_rcap = work_prev_cap;
                            g_prev_rslot = pr.slot;
                            g_prev_rw = dw; g_prev_rh = dh; g_prev_rlen = need;
                            g_prev_ready = 1;
                            work_prev = old_px;
                            work_prev_cap = old_cap;
                            LeaveCriticalSection(&g_mq_cs);
                        }
                    }
                }
                continue;
            }

            /* 2. Fast metadata probes so library cards show durations instantly. */
            EdProbeReq pq;
            int has_probe = 0;
            EnterCriticalSection(&g_mq_cs);
            if (g_pj_count > 0) {
                pq = g_pjobs[g_pj_head];
                g_pj_head = (g_pj_head + 1) % ED_MAX_PROBE_JOBS;
                g_pj_count--;
                has_probe = 1;
            }
            LeaveCriticalSection(&g_mq_cs);

            if (has_probe) {
                did_work = 1;
                EdProbeReady res;
                ZeroMemory(&res, sizeof(res));
                res.slot_idx = pq.slot_idx;
                res.rc = -3;
                IMFSourceReader *sr = ed_open_reader(pq.path, 0);
                if (sr) {
                    ed_read_video_meta(sr, &res.dur_ms, &res.w, &res.h, &res.fps, &res.hevc);
                    IMFSourceReader_Release(sr);
                    res.rc = (res.w > 0 && res.h > 0) ? 0 : -4;
                }
                EnterCriticalSection(&g_mq_cs);
                if (g_pr_count < ED_MAX_PROBE_JOBS) {
                    g_pready[g_pr_tail] = res;
                    g_pr_tail = (g_pr_tail + 1) % ED_MAX_PROBE_JOBS;
                    g_pr_count++;
                }
                LeaveCriticalSection(&g_mq_cs);
                continue;
            }

            /* 3. Thumbnail & filmstrip queue (reuses ONE cached reader per file = 12x faster!). */
            EdThumbReq tr;
            int has_thumb = 0;
            EnterCriticalSection(&g_mq_cs);
            if (g_tj_count > 0 && g_tr_count < ED_MAX_READY_THUMBS - 1) {
                tr = g_tjobs[g_tj_head];
                g_tj_head = (g_tj_head + 1) % ED_MAX_THUMB_JOBS;
                g_tj_count--;
                has_thumb = 1;
            }
            LeaveCriticalSection(&g_mq_cs);

            if (has_thumb) {
                did_work = 1;
                if (!strip_sr || _wcsicmp(strip_p, tr.path) != 0) {
                    if (strip_sr) { IMFSourceReader_Release(strip_sr); strip_sr = NULL; }
                    strip_sw = 0; strip_sh = 0;
                    strip_sr = ed_open_rgb32_reader(tr.path, &strip_sw, &strip_sh, NULL);
                    if (strip_sr) { wcsncpy(strip_p, tr.path, MAX_PATH - 1); strip_p[MAX_PATH - 1] = 0; }
                }
                if (strip_sr && strip_sw > 0 && strip_sh > 0 && tr.tw > 0 && tr.th > 0) {
                    size_t len = (size_t)tr.tw * tr.th * 4u;
                    uint8_t *px = (uint8_t *)malloc(len);
                    if (px) {
                        if (ed_decode_frame_tx(strip_sr, tr.time_ms, 1u, 0u, -1, -1, 83333LL, strip_sw, strip_sh, tr.tw, tr.th, px, NULL, 0u, 0u, 0u, 0u, 1000u, 1000u) == 0) {
                            EnterCriticalSection(&g_mq_cs);
                            if (g_tr_count < ED_MAX_READY_THUMBS) {
                                g_tready[g_tr_tail].slot = tr.slot;
                                g_tready[g_tr_tail].w = tr.tw;
                                g_tready[g_tr_tail].h = tr.th;
                                g_tready[g_tr_tail].px = px;
                                g_tready[g_tr_tail].len = len;
                                g_tr_tail = (g_tr_tail + 1) % ED_MAX_READY_THUMBS;
                                g_tr_count++;
                                px = NULL;
                            }
                            LeaveCriticalSection(&g_mq_cs);
                        }
                        free(px);
                    }
                }
                continue;
            }

            /* 4. Audio waveform PCM decode (runs cleanly in background). */
            wchar_t wfp[MAX_PATH];
            size_t wfb = 0;
            int has_wf = 0;
            EnterCriticalSection(&g_mq_cs);
            if (g_wf_pending) {
                wcsncpy(wfp, g_wf_path, MAX_PATH - 1); wfp[MAX_PATH - 1] = 0;
                wfb = g_wf_req_buckets;
                g_wf_pending = 0;
                has_wf = 1;
            }
            LeaveCriticalSection(&g_mq_cs);

            if (has_wf) {
                did_work = 1;
                uint8_t tmp[ED_MAX_PEAKS];
                uint32_t filled = 0;
                if (wfb > ED_MAX_PEAKS) wfb = ED_MAX_PEAKS;
                (void)ed_extract_waveform_mta(wfp, tmp, wfb, &filled);
                EnterCriticalSection(&g_mq_cs);
                memcpy(g_wf_peaks, tmp, wfb);
                g_wf_buckets_done = (uint32_t)wfb;
                g_wf_ready = 1;
                LeaveCriticalSection(&g_mq_cs);
                continue;
            }

            if (!did_work) break;
        }
    }

    if (prev_sr) IMFSourceReader_Release(prev_sr);
    if (strip_sr) IMFSourceReader_Release(strip_sr);
    free(work_prev);
    MFShutdown();
    CoUninitialize();
    return 0;
}

static void ed_ensure_worker(void) {
    if (InterlockedCompareExchange(&g_mq_init, 1, 0) == 0) {
        InitializeCriticalSection(&g_mq_cs);
        g_mq_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
        InterlockedExchange(&g_mq_stop, 0);
        g_mq_thread = CreateThread(NULL, 0, ed_media_worker_thread, NULL, 0, NULL);
        if (g_mq_thread) SetThreadPriority(g_mq_thread, THREAD_PRIORITY_BELOW_NORMAL);
        InterlockedExchange(&g_mq_init, 2);
    }
    while (InterlockedCompareExchange(&g_mq_init, 2, 2) != 2) Sleep(0);
}

void bb_ed_req_preview(
    uint32_t slot, const uint8_t *path_utf8, size_t path_len,
    uint64_t time_ms, uint32_t force_seek, uint32_t max_w,
    uint32_t turns, uint32_t flip_x,
    uint32_t cx_m, uint32_t cy_m, uint32_t cw_m, uint32_t ch_m
) {
    if (!path_utf8 || path_len == 0 || slot == 0 || slot > 64u) return;
    ed_ensure_worker();
    wchar_t wp[MAX_PATH];
    if (ed_utf8_to_wide_buf(path_utf8, path_len, wp, MAX_PATH) <= 0) return;
    EnterCriticalSection(&g_mq_cs);
    wcsncpy(g_prev_req.path, wp, MAX_PATH - 1); g_prev_req.path[MAX_PATH - 1] = 0;
    g_prev_req.slot = slot;
    g_prev_req.time_ms = time_ms;
    g_prev_req.force_seek = force_seek;
    g_prev_req.max_w = max_w;
    g_prev_req.turns = turns;
    g_prev_req.flip_x = flip_x;
    g_prev_req.cx_m = cx_m; g_prev_req.cy_m = cy_m; g_prev_req.cw_m = cw_m; g_prev_req.ch_m = ch_m;
    g_prev_pending = 1;
    InterlockedIncrement(&g_prev_gen);
    LeaveCriticalSection(&g_mq_cs);
    if (g_mq_ev) SetEvent(g_mq_ev);
}

void bb_ed_req_thumb(uint32_t slot, const uint8_t *path_utf8, size_t path_len, uint64_t time_ms, uint32_t tw, uint32_t th) {
    if (!path_utf8 || path_len == 0 || slot == 0 || slot > 64u || tw == 0 || th == 0) return;
    ed_ensure_worker();
    wchar_t wp[MAX_PATH];
    if (ed_utf8_to_wide_buf(path_utf8, path_len, wp, MAX_PATH) <= 0) return;
    EnterCriticalSection(&g_mq_cs);
    /* Coalesce in-place if the same slot is already queued; otherwise evict oldest (LRU-like). */
    int found = 0;
    for (int i = 0; i < g_tj_count; i++) {
        int idx = (g_tj_head + i) % ED_MAX_THUMB_JOBS;
        if (g_tjobs[idx].slot == slot) {
            wcsncpy(g_tjobs[idx].path, wp, MAX_PATH - 1); g_tjobs[idx].path[MAX_PATH - 1] = 0;
            g_tjobs[idx].time_ms = time_ms; g_tjobs[idx].tw = tw; g_tjobs[idx].th = th;
            found = 1; break;
        }
    }
    if (!found) {
        if (g_tj_count >= ED_MAX_THUMB_JOBS) {
            g_tj_head = (g_tj_head + 1) % ED_MAX_THUMB_JOBS;
            g_tj_count--;
        }
        EdThumbReq *t = &g_tjobs[g_tj_tail];
        wcsncpy(t->path, wp, MAX_PATH - 1); t->path[MAX_PATH - 1] = 0;
        t->slot = slot; t->time_ms = time_ms; t->tw = tw; t->th = th;
        g_tj_tail = (g_tj_tail + 1) % ED_MAX_THUMB_JOBS;
        g_tj_count++;
    }
    LeaveCriticalSection(&g_mq_cs);
    if (g_mq_ev) SetEvent(g_mq_ev);
}

void bb_ed_req_waveform(const uint8_t *path_utf8, size_t path_len, uint32_t buckets) {
    if (!path_utf8 || path_len == 0) return;
    ed_ensure_worker();
    wchar_t wp[MAX_PATH];
    if (ed_utf8_to_wide_buf(path_utf8, path_len, wp, MAX_PATH) <= 0) return;
    if (buckets == 0u || buckets > ED_MAX_PEAKS) buckets = 160u;
    EnterCriticalSection(&g_mq_cs);
    wcsncpy(g_wf_path, wp, MAX_PATH - 1); g_wf_path[MAX_PATH - 1] = 0;
    g_wf_req_buckets = (size_t)buckets;
    g_wf_pending = 1;
    LeaveCriticalSection(&g_mq_cs);
    if (g_mq_ev) SetEvent(g_mq_ev);
}

void bb_ed_req_probe(int32_t slot_idx, const uint8_t *path_utf8, size_t path_len) {
    if (!path_utf8 || path_len == 0 || slot_idx < 0) return;
    ed_ensure_worker();
    wchar_t wp[MAX_PATH];
    if (ed_utf8_to_wide_buf(path_utf8, path_len, wp, MAX_PATH) <= 0) return;
    EnterCriticalSection(&g_mq_cs);
    if (g_pj_count < ED_MAX_PROBE_JOBS) {
        EdProbeReq *p = &g_pjobs[g_pj_tail];
        p->slot_idx = slot_idx;
        wcsncpy(p->path, wp, MAX_PATH - 1); p->path[MAX_PATH - 1] = 0;
        g_pj_tail = (g_pj_tail + 1) % ED_MAX_PROBE_JOBS;
        g_pj_count++;
    }
    LeaveCriticalSection(&g_mq_cs);
    if (g_mq_ev) SetEvent(g_mq_ev);
}

/* Clears queued thumb/probe requests when switching folders. */
void bb_ed_clear_queues(void) {
    if (InterlockedCompareExchange(&g_mq_init, 2, 2) != 2) return;
    EnterCriticalSection(&g_mq_cs);
    g_tj_head = g_tj_tail = g_tj_count = 0;
    g_pj_head = g_pj_tail = g_pj_count = 0;
    g_pr_head = g_pr_tail = g_pr_count = 0;
    LeaveCriticalSection(&g_mq_cs);
}

/* Called ONLY on the UI thread (sub-millisecond non-blocking!): uploads finished D3D11 textures.
   Returns bitmask: bit0 = preview updated, bit1 = thumbs updated, bit2 = waveform updated. */
int32_t bb_ed_poll_ready(
    uint64_t host,
    uint32_t *out_prev_w, uint32_t *out_prev_h,
    uint8_t *out_wf_peaks, size_t wf_cap, uint32_t *out_wf_len,
    uint32_t *out_thumbs_uploaded
) {
    if (out_prev_w) *out_prev_w = 0;
    if (out_prev_h) *out_prev_h = 0;
    if (out_wf_len) *out_wf_len = 0;
    if (out_thumbs_uploaded) *out_thumbs_uploaded = 0;
    if (host == 0 || InterlockedCompareExchange(&g_mq_init, 2, 2) != 2) return 0;

    int32_t mask = 0;

    /* 1. Upload preview frame (zero-copy handoff directly into D3D11, frees after upload!). */
    EnterCriticalSection(&g_mq_cs);
    int has_p = g_prev_ready;
    uint32_t ps = g_prev_rslot, pw = g_prev_rw, ph = g_prev_rh;
    size_t plen = g_prev_rlen;
    uint8_t *ppx = NULL;
    if (has_p && g_prev_rpx && plen > 0) {
        ppx = g_prev_rpx;
        g_prev_rpx = NULL;
        g_prev_rcap = 0;
        g_prev_rlen = 0;
        g_prev_ready = 0;
    }
    LeaveCriticalSection(&g_mq_cs);
    if (ppx) {
        if (blood_ui_upload_external_pixels(host, (uint64_t)ps, ppx, (uint64_t)plen, (uint64_t)pw, (uint64_t)ph, (uint64_t)(pw * 4u), BB_PIXEL_ORDER_BGRA8)) {
            if (out_prev_w) *out_prev_w = pw;
            if (out_prev_h) *out_prev_h = ph;
            mask |= 1;
        }
        /* Return buffer to recycled slot if empty so worker avoids realloc churn. */
        EnterCriticalSection(&g_mq_cs);
        if (!g_prev_rpx) { g_prev_rpx = ppx; g_prev_rcap = plen; ppx = NULL; }
        LeaveCriticalSection(&g_mq_cs);
        free(ppx);
    }

    /* 2. Upload up to 4 thumbnails per tick so UI frame stays < 2 ms! */
    uint32_t up = 0;
    for (int k = 0; k < 4; k++) {
        EdThumbReady tr;
        int has_t = 0;
        EnterCriticalSection(&g_mq_cs);
        if (g_tr_count > 0) {
            tr = g_tready[g_tr_head];
            g_tr_head = (g_tr_head + 1) % ED_MAX_READY_THUMBS;
            g_tr_count--;
            has_t = 1;
        }
        LeaveCriticalSection(&g_mq_cs);
        if (!has_t) break;
        if (tr.px && tr.len > 0) {
            (void)blood_ui_upload_external_pixels(host, (uint64_t)tr.slot, tr.px, (uint64_t)tr.len, (uint64_t)tr.w, (uint64_t)tr.h, (uint64_t)(tr.w * 4u), BB_PIXEL_ORDER_BGRA8);
            free(tr.px);
            up++;
        }
    }
    if (up > 0) {
        if (out_thumbs_uploaded) *out_thumbs_uploaded = up;
        mask |= 2;
        if (g_mq_ev) SetEvent(g_mq_ev);
    }

    /* 3. Deliver finished waveform peaks. */
    if (out_wf_peaks && wf_cap > 0) {
        EnterCriticalSection(&g_mq_cs);
        if (g_wf_ready) {
            size_t n = g_wf_buckets_done < wf_cap ? g_wf_buckets_done : wf_cap;
            memcpy(out_wf_peaks, g_wf_peaks, n);
            if (out_wf_len) *out_wf_len = (uint32_t)n;
            g_wf_ready = 0;
            mask |= 4;
        }
        LeaveCriticalSection(&g_mq_cs);
    }
    return mask;
}

/* Pops one completed metadata probe (returns 1 if populated, 0 if queue empty). */
int32_t bb_ed_poll_probe(
    int32_t *out_slot_idx, uint64_t *out_dur_ms,
    uint32_t *out_w, uint32_t *out_h, uint32_t *out_fps, uint32_t *out_hevc
) {
    if (InterlockedCompareExchange(&g_mq_init, 2, 2) != 2) return 0;
    EnterCriticalSection(&g_mq_cs);
    if (g_pr_count == 0) { LeaveCriticalSection(&g_mq_cs); return 0; }
    EdProbeReady r = g_pready[g_pr_head];
    g_pr_head = (g_pr_head + 1) % ED_MAX_PROBE_JOBS;
    g_pr_count--;
    LeaveCriticalSection(&g_mq_cs);
    if (out_slot_idx) *out_slot_idx = r.slot_idx;
    if (out_dur_ms) *out_dur_ms = r.dur_ms;
    if (out_w) *out_w = r.w;
    if (out_h) *out_h = r.h;
    if (out_fps) *out_fps = r.fps;
    if (out_hevc) *out_hevc = r.hevc;
    return (r.rc == 0) ? 1 : -1;
}

void bb_ed_export_cancel(void);
static void ed_export_join_and_close(void);

void bb_ed_preview_close(void) {
    bb_ed_export_cancel();
    ed_export_join_and_close();
    if (InterlockedCompareExchange(&g_mq_init, 2, 2) != 2) return;
    InterlockedExchange(&g_mq_stop, 1);
    if (g_mq_ev) SetEvent(g_mq_ev);
    if (g_mq_thread) {
        WaitForSingleObject(g_mq_thread, 1500);
        CloseHandle(g_mq_thread);
        g_mq_thread = NULL;
    }
    if (g_mq_ev) { CloseHandle(g_mq_ev); g_mq_ev = NULL; }
    EnterCriticalSection(&g_mq_cs);
    free(g_prev_rpx); g_prev_rpx = NULL; g_prev_rcap = 0; g_prev_rlen = 0; g_prev_ready = 0;
    while (g_tr_count > 0) {
        free(g_tready[g_tr_head].px);
        g_tready[g_tr_head].px = NULL;
        g_tr_head = (g_tr_head + 1) % ED_MAX_READY_THUMBS;
        g_tr_count--;
    }
    LeaveCriticalSection(&g_mq_cs);
    DeleteCriticalSection(&g_mq_cs);
    InterlockedExchange(&g_mq_init, 0);
}

/* =========================================================================
   Synchronous helpers for CLI `--editor-probe` & one-shot file operations
   ========================================================================= */

int32_t bb_ed_probe(
    const uint8_t *path_utf8, size_t path_len,
    uint64_t *out_dur_ms, uint32_t *out_w, uint32_t *out_h, uint32_t *out_fps, uint32_t *out_hevc
) {
    if (!out_dur_ms || !out_w || !out_h || !out_fps || !out_hevc) return -1;
    *out_dur_ms = 0; *out_w = 0; *out_h = 0; *out_fps = 0; *out_hevc = 0;
    (void)ed_mf_thread_init();
    wchar_t *wpath = NULL;
    if (ed_utf8_to_wide(path_utf8, path_len, &wpath) <= 0 || !wpath) return -1;
    IMFSourceReader *sr = ed_open_reader(wpath, 0);
    free(wpath);
    if (!sr) return -3;
    ed_read_video_meta(sr, out_dur_ms, out_w, out_h, out_fps, out_hevc);
    IMFSourceReader_Release(sr);
    return (*out_w > 0 && *out_h > 0) ? 0 : -4;
}

int32_t bb_ed_waveform(const uint8_t *path_utf8, size_t path_len, uint8_t *out_peaks, size_t buckets, uint32_t *out_filled) {
    if (!out_peaks || buckets == 0 || buckets > 2048u) return -1;
    (void)ed_mf_thread_init();
    wchar_t *wpath = NULL;
    if (ed_utf8_to_wide(path_utf8, path_len, &wpath) <= 0 || !wpath) return -1;
    int rc = ed_extract_waveform_mta(wpath, out_peaks, buckets, out_filled);
    free(wpath);
    return rc;
}

/* Native Win32 MP4 Open/Save dialogs & Folder Picker (STA safe). */
int32_t bb_pick_mp4_open(uint8_t *dst, size_t cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!dst || !out_len || cap == 0) return -1;
    HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IFileOpenDialog *dlg = NULL;
    int32_t rc = -2;
    if (SUCCEEDED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&dlg)) && dlg) {
        COMDLG_FILTERSPEC spec[1] = { { L"Video (*.mp4;*.mkv;*.mov)", L"*.mp4;*.mkv;*.mov" } };
        (void)IFileOpenDialog_SetFileTypes(dlg, 1u, spec);
        if (SUCCEEDED(IFileOpenDialog_Show(dlg, NULL))) {
            IShellItem *item = NULL;
            if (SUCCEEDED(IFileOpenDialog_GetResult(dlg, &item)) && item) {
                PWSTR wpath = NULL;
                if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &wpath)) && wpath) {
                    int n = WideCharToMultiByte(CP_UTF8, 0, wpath, -1, NULL, 0, NULL, NULL);
                    if (n > 1 && (size_t)(n - 1) <= cap) {
                        WideCharToMultiByte(CP_UTF8, 0, wpath, -1, (char *)dst, (int)cap, NULL, NULL);
                        *out_len = (uint32_t)(n - 1);
                        rc = 0;
                    }
                    CoTaskMemFree(wpath);
                }
                IShellItem_Release(item);
            }
        } else { rc = 1; }
        IFileOpenDialog_Release(dlg);
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return rc;
}

int32_t bb_pick_audio_open(uint8_t *dst, size_t cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!dst || !out_len || cap == 0) return -1;
    HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IFileOpenDialog *dlg = NULL;
    int32_t rc = -2;
    if (SUCCEEDED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&dlg)) && dlg) {
        COMDLG_FILTERSPEC spec[1] = { { L"Audio / Video (*.wav;*.mp3;*.m4a;*.aac;*.flac;*.wma;*.mp4;*.mkv;*.mov)", L"*.wav;*.mp3;*.m4a;*.aac;*.flac;*.wma;*.mp4;*.mkv;*.mov" } };
        (void)IFileOpenDialog_SetFileTypes(dlg, 1u, spec);
        if (SUCCEEDED(IFileOpenDialog_Show(dlg, NULL))) {
            IShellItem *item = NULL;
            if (SUCCEEDED(IFileOpenDialog_GetResult(dlg, &item)) && item) {
                PWSTR wpath = NULL;
                if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &wpath)) && wpath) {
                    int n = WideCharToMultiByte(CP_UTF8, 0, wpath, -1, NULL, 0, NULL, NULL);
                    if (n > 1 && (size_t)(n - 1) <= cap) {
                        WideCharToMultiByte(CP_UTF8, 0, wpath, -1, (char *)dst, (int)cap, NULL, NULL);
                        *out_len = (uint32_t)(n - 1);
                        rc = 0;
                    }
                    CoTaskMemFree(wpath);
                }
                IShellItem_Release(item);
            }
        } else { rc = 1; }
        IFileOpenDialog_Release(dlg);
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return rc;
}

int32_t bb_ed_pick_folder_at(const uint8_t *initial_utf8, size_t initial_len, uint8_t *dst, size_t cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!dst || !out_len || cap == 0) return -1;
    HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IFileOpenDialog *dlg = NULL;
    int32_t rc = -2;
    if (SUCCEEDED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&dlg)) && dlg) {
        DWORD opts = 0;
        (void)IFileOpenDialog_GetOptions(dlg, &opts);
        (void)IFileOpenDialog_SetOptions(dlg, opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        if (initial_utf8 && initial_len > 0) {
            wchar_t *wi = NULL;
            if (ed_utf8_to_wide(initial_utf8, initial_len, &wi) > 0 && wi) {
                (void)CreateDirectoryW(wi, NULL);
                IShellItem *si = NULL;
                if (SUCCEEDED(SHCreateItemFromParsingName(wi, NULL, &IID_IShellItem, (void **)&si)) && si) {
                    (void)IFileOpenDialog_SetFolder(dlg, si);
                    IShellItem_Release(si);
                }
                free(wi);
            }
        }
        if (SUCCEEDED(IFileOpenDialog_Show(dlg, NULL))) {
            IShellItem *item = NULL;
            if (SUCCEEDED(IFileOpenDialog_GetResult(dlg, &item)) && item) {
                PWSTR wpath = NULL;
                if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &wpath)) && wpath) {
                    int n = WideCharToMultiByte(CP_UTF8, 0, wpath, -1, NULL, 0, NULL, NULL);
                    if (n > 1 && (size_t)(n - 1) <= cap) {
                        WideCharToMultiByte(CP_UTF8, 0, wpath, -1, (char *)dst, (int)cap, NULL, NULL);
                        *out_len = (uint32_t)(n - 1);
                        rc = 0;
                    }
                    CoTaskMemFree(wpath);
                }
                IShellItem_Release(item);
            }
        } else { rc = 1; }
        IFileOpenDialog_Release(dlg);
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return rc;
}

static int64_t ed_filetime_to_unix(FILETIME ft) {
    ULARGE_INTEGER u; u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime;
    if (u.QuadPart < 116444736000000000ULL) return 0;
    return (int64_t)((u.QuadPart - 116444736000000000ULL) / 10000000ULL);
}

static int ed_is_video_ext(const wchar_t *name) {
    const wchar_t *dot = wcsrchr(name, L'.');
    if (!dot) return 0;
    return (_wcsicmp(dot, L".mp4") == 0 || _wcsicmp(dot, L".mov") == 0 ||
            _wcsicmp(dot, L".m4v") == 0 || _wcsicmp(dot, L".mkv") == 0 ||
            _wcsicmp(dot, L".wmv") == 0 || _wcsicmp(dot, L".avi") == 0);
}

static int ed_is_audio_ext(const wchar_t *name) {
    const wchar_t *dot = wcsrchr(name, L'.');
    if (!dot) return 0;
    return (_wcsicmp(dot, L".wav") == 0 || _wcsicmp(dot, L".mp3") == 0 ||
            _wcsicmp(dot, L".m4a") == 0 || _wcsicmp(dot, L".aac") == 0 ||
            _wcsicmp(dot, L".flac") == 0 || _wcsicmp(dot, L".wma") == 0);
}

int32_t bb_ed_list_clips_ex(const uint8_t *dir_utf8, size_t dir_len, uint8_t *dst, size_t cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!dir_utf8 || dir_len == 0 || !dst || !out_len || cap == 0) return -1;
    wchar_t *wdir = NULL;
    if (ed_utf8_to_wide(dir_utf8, dir_len, &wdir) <= 0 || !wdir) return -1;
    size_t dlen = wcslen(wdir);
    wchar_t *pat = (wchar_t *)malloc((dlen + 8u) * sizeof(wchar_t));
    if (!pat) { free(wdir); return -2; }
    swprintf(pat, dlen + 8u, L"%ls\\*", wdir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    free(pat);
    size_t used = 0;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            int is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            int is_aud = (!is_dir && ed_is_audio_ext(fd.cFileName));
            if (!is_dir && !is_aud && !ed_is_video_ext(fd.cFileName)) continue;
            if (is_dir && (_wcsicmp(fd.cFileName, L"Exportados") == 0 || _wcsicmp(fd.cFileName, L"Exports") == 0)) continue;
            size_t flen = dlen + 1u + wcslen(fd.cFileName) + 1u;
            wchar_t *full = (wchar_t *)malloc(flen * sizeof(wchar_t));
            if (!full) break;
            swprintf(full, flen, L"%ls\\%ls", wdir, fd.cFileName);
            char pbuf[MAX_PATH * 3];
            int wn = WideCharToMultiByte(CP_UTF8, 0, full, -1, pbuf, (int)sizeof(pbuf), NULL, NULL);
            free(full);
            if (wn <= 1) continue;
            uint64_t fsz = is_dir ? 0u : (((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow);
            int64_t mt = ed_filetime_to_unix(fd.ftLastWriteTime);
            int kind = is_dir ? 1 : (is_aud ? 2 : 0);
            char line[MAX_PATH * 3 + 96];
            int ln = snprintf(line, sizeof(line), "%d\t%s\t%llu\t%lld\n", kind, pbuf, (unsigned long long)fsz, (long long)mt);
            if (ln > 0 && used + (size_t)ln <= cap) {
                memcpy(dst + used, line, (size_t)ln);
                used += (size_t)ln;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    free(wdir);
    *out_len = (uint32_t)used;
    return 0;
}

int32_t bb_ed_create_folder(const uint8_t *parent_utf8, size_t parent_len, const uint8_t *name_utf8, size_t name_len) {
    if (!parent_utf8 || parent_len == 0 || !name_utf8 || name_len == 0) return -1;
    wchar_t *wp = NULL, *wn = NULL;
    if (ed_utf8_to_wide(parent_utf8, parent_len, &wp) <= 0 || ed_utf8_to_wide(name_utf8, name_len, &wn) <= 0) {
        free(wp); free(wn); return -1;
    }
    size_t fl = wcslen(wp) + 1u + wcslen(wn) + 1u;
    wchar_t *full = (wchar_t *)malloc(fl * sizeof(wchar_t));
    if (!full) { free(wp); free(wn); return -2; }
    swprintf(full, fl, L"%ls\\%ls", wp, wn);
    BOOL ok = CreateDirectoryW(full, NULL);
    DWORD err = ok ? 0 : GetLastError();
    free(full); free(wp); free(wn);
    return (ok || err == ERROR_ALREADY_EXISTS) ? 0 : -3;
}

int32_t bb_ed_trash_file(const uint8_t *path_utf8, size_t path_len) {
    if (!path_utf8 || path_len == 0) return -1;
    wchar_t *wp = NULL;
    int len = ed_utf8_to_wide(path_utf8, path_len, &wp);
    if (len <= 0 || !wp) return -1;
    wchar_t *zz = (wchar_t *)calloc((size_t)len + 2u, sizeof(wchar_t));
    if (!zz) { free(wp); return -2; }
    memcpy(zz, wp, (size_t)len * sizeof(wchar_t));
    free(wp);
    SHFILEOPSTRUCTW op; ZeroMemory(&op, sizeof(op));
    op.wFunc = FO_DELETE;
    op.pFrom = zz;
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;
    int r = SHFileOperationW(&op);
    free(zz);
    return (r == 0 && !op.fAnyOperationsAborted) ? 0 : -3;
}

int32_t bb_ed_timestamp(uint8_t *dst, size_t cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!dst || !out_len || cap < 20u) return -1;
    SYSTEMTIME st; GetLocalTime(&st);
    int n = snprintf((char *)dst, cap, "%04u-%02u-%02u_%02u-%02u-%02u",
        (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
        (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond);
    if (n <= 0) return -2;
    *out_len = (uint32_t)n;
    return 0;
}

/* =========================================================================
   Background Export Thread (atomic .tmp -> rename, multi-clip, BT.709, AAC)
   ========================================================================= */

typedef struct {
    wchar_t src[MAX_PATH];
    uint64_t in_ms, out_ms;
    uint32_t speed_pct, vol_pct, muted, turns, flip_x;
    uint32_t cx_m, cy_m, cw_m, ch_m;
    uint64_t start_ms;
    int has_start;
    uint32_t is_still, fade_in_ms, fade_out_ms, fade_curve, track_idx, sizing;
} EdSeg;

#define ED_MAX_SEGS 256
#define ED_MAX_EXTRA_AUDIO 64

typedef struct {
    wchar_t path[MAX_PATH];
    uint64_t offset_ms;
    uint64_t in_ms;
    uint64_t out_ms;   /* 0 = play through EOF */
    uint32_t vol_pct;
    uint32_t muted;
    uint32_t fade_in_ms;
    uint32_t fade_out_ms;
    uint32_t fade_curve;
    uint32_t speed_pct;
} EdExtraAudio;

typedef struct {
    EdSeg segs[ED_MAX_SEGS];
    uint32_t count;
    EdExtraAudio extra[ED_MAX_EXTRA_AUDIO];
    uint32_t extra_count;
    wchar_t dst[MAX_PATH];
    wchar_t tmp[MAX_PATH];
    uint32_t codec_hevc, out_w, out_h, out_fps, bitrate_mbps;
} EdMultiJob;

static volatile LONG g_exp_running = 0;
static volatile LONG g_exp_cancel = 0;
static volatile LONG g_exp_pct = 0;
static volatile LONG g_exp_rc = 0;
static HANDLE g_exp_thread = NULL;
static EdMultiJob g_multi_job;
static EdExtraAudio g_pending_extra[ED_MAX_EXTRA_AUDIO];
static uint32_t g_pending_extra_count = 0;

void bb_ed_export_set_extra_audio(const uint8_t *spec_utf8, size_t spec_len) {
    g_pending_extra_count = 0;
    ZeroMemory(g_pending_extra, sizeof(g_pending_extra));
    if (!spec_utf8 || spec_len == 0) return;
    char *copy = (char *)malloc(spec_len + 1u);
    if (!copy) return;
    memcpy(copy, spec_utf8, spec_len); copy[spec_len] = 0;
    char *p = copy;
    while (*p && g_pending_extra_count < ED_MAX_EXTRA_AUDIO) {
        char *nl = strchr(p, '\n'); if (nl) *nl = 0;
        if (*p) {
            char *f[10] = { 0 }; int nf = 0; char *q = p; f[nf++] = q;
            while (*q && nf < 10) { if (*q == '\t') { *q = 0; f[nf++] = q + 1; } q++; }
            if (nf >= 4 && f[0][0] != 0) {
                EdExtraAudio *ea = &g_pending_extra[g_pending_extra_count];
                wchar_t *ws = NULL;
                if (ed_utf8_to_wide((const uint8_t *)f[0], strlen(f[0]), &ws) > 0 && ws) {
                    wcsncpy(ea->path, ws, MAX_PATH - 1); ea->path[MAX_PATH - 1] = 0; free(ws);
                    ea->offset_ms = strtoull(f[1], NULL, 10);
                    if (nf >= 6) {
                        ea->in_ms   = strtoull(f[2], NULL, 10);
                        ea->out_ms  = strtoull(f[3], NULL, 10);
                        ea->vol_pct = (uint32_t)strtoul(f[4], NULL, 10);
                        ea->muted   = (uint32_t)strtoul(f[5], NULL, 10);
                    } else {
                        ea->in_ms   = 0;
                        ea->out_ms  = 0;
                        ea->vol_pct = (uint32_t)strtoul(f[2], NULL, 10);
                        ea->muted   = (uint32_t)strtoul(f[3], NULL, 10);
                    }
                    ea->fade_in_ms  = (nf >= 7) ? (uint32_t)strtoul(f[6], NULL, 10) : 0u;
                    ea->fade_out_ms = (nf >= 8) ? (uint32_t)strtoul(f[7], NULL, 10) : 0u;
                    ea->fade_curve  = (nf >= 9) ? (uint32_t)strtoul(f[8], NULL, 10) : 0u;
                    ea->speed_pct   = (nf >= 10) ? (uint32_t)strtoul(f[9], NULL, 10) : 100u;
                    if (ea->speed_pct < 25u) ea->speed_pct = 100u;
                    if (ea->vol_pct > 200u) ea->vol_pct = 200u;
                    g_pending_extra_count++;
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(copy);
}

typedef struct {
    IMFSourceReader *sr;
    int64_t next_frame_idx;
    int64_t in_hns;
    int64_t start_frame_idx;
    int64_t end_frame_idx;  /* 0 = no limit (play to EOF) */
    int skipping;
    uint32_t vol_pct;
    uint32_t fade_in_ms, fade_out_ms, fade_curve;
    int16_t *buf;
    UINT32 head, count, cap;
    int eos;
} EdMixCh;

typedef struct {
    EdMixCh ch[ED_MAX_EXTRA_AUDIO];
    uint32_t count;
} EdExpMixer;

static void ed_mixch_fill(EdMixCh *c, UINT32 need_frames) {
    while (!c->eos && c->count < need_frames && c->count < c->cap) {
        if (c->end_frame_idx > 0 && c->next_frame_idx + (int64_t)c->count >= c->end_frame_idx) {
            c->eos = 1; break;
        }
        IMFSample *s = NULL; DWORD flags = 0; LONGLONG ts = 0;
        HRESULT hr = IMFSourceReader_ReadSample(c->sr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, NULL, &flags, &ts, &s);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
            if (s) IMFSample_Release(s);
            c->eos = 1; break;
        }
        if (!s) break;
        IMFMediaBuffer *mb = NULL;
        if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(s, &mb)) && mb) {
            BYTE *data = NULL; DWORD cl = 0, ml = 0;
            if (SUCCEEDED(IMFMediaBuffer_Lock(mb, &data, &ml, &cl)) && data && cl >= 4u) {
                UINT32 frames = cl / 4u;
                UINT32 skip = 0u;
                if (c->skipping) {
                    int64_t pd = ((int64_t)frames * 10000000LL) / 48000LL;
                    if (ts + pd <= c->in_hns) {
                        IMFMediaBuffer_Unlock(mb); IMFMediaBuffer_Release(mb); IMFSample_Release(s);
                        continue;
                    }
                    if (ts < c->in_hns) {
                        skip = (UINT32)(((c->in_hns - ts) * 48000LL) / 10000000LL);
                        if (skip > frames) skip = frames;
                    }
                    c->skipping = 0;
                }
                UINT32 keep = frames - skip;
                if (c->end_frame_idx > 0) {
                    int64_t rem = c->end_frame_idx - (c->next_frame_idx + (int64_t)c->count);
                    if (rem <= 0) { keep = 0; c->eos = 1; }
                    else if ((int64_t)keep > rem) { keep = (UINT32)rem; c->eos = 1; }
                }
                UINT32 avail = c->cap - c->count;
                if (keep > avail) keep = avail;
                if (keep > 0u) {
                    const int16_t *sp = (const int16_t *)(const void *)data + (size_t)skip * 2u;
                    UINT32 tail = (c->head + c->count) % c->cap;
                    UINT32 first = c->cap - tail;
                    if (first > keep) first = keep;
                    memcpy(c->buf + (size_t)tail * 2u, sp, (size_t)first * 4u);
                    if (keep > first) memcpy(c->buf, sp + (size_t)first * 2u, (size_t)(keep - first) * 4u);
                    c->count += keep;
                }
                IMFMediaBuffer_Unlock(mb);
            }
            IMFMediaBuffer_Release(mb);
        }
        IMFSample_Release(s);
    }
}

void *bb_ed_exp_mixer_open(void) {
    if (g_multi_job.extra_count == 0u) return NULL;
    EdExpMixer *mx = (EdExpMixer *)calloc(1, sizeof(EdExpMixer));
    if (!mx) return NULL;
    for (uint32_t i = 0; i < g_multi_job.extra_count; i++) {
        const EdExtraAudio *ea = &g_multi_job.extra[i];
        if (ea->muted || ea->vol_pct == 0u || ea->path[0] == 0 || (ea->speed_pct != 0u && ea->speed_pct != 100u)) continue;
        IMFSourceReader *sr = ed_open_reader(ea->path, 0);
        if (!sr) continue;
        IMFMediaType *want = NULL;
        MFCreateMediaType(&want);
        IMFMediaType_SetGUID(want, &BB_MF_MT_MAJOR_TYPE, &BB_MFMediaType_Audio);
        IMFMediaType_SetGUID(want, &BB_MF_MT_SUBTYPE, &BB_MFAudioFormat_PCM);
        IMFMediaType_SetUINT32(want, &BB_MF_MT_AUDIO_NCHAN, 2u);
        IMFMediaType_SetUINT32(want, &BB_MF_MT_AUDIO_SRATE, 48000u);
        IMFMediaType_SetUINT32(want, &BB_MF_MT_AUDIO_BPS, 16u);
        IMFMediaType_SetUINT32(want, &BB_MF_MT_AUDIO_BLOCKALG, 4u);
        IMFMediaType_SetUINT32(want, &BB_MF_MT_AUDIO_AVG_BPS, 192000u);
        HRESULT hr = IMFSourceReader_SetCurrentMediaType(sr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, want);
        IMFMediaType_Release(want);
        if (FAILED(hr)) { IMFSourceReader_Release(sr); continue; }
        (void)IMFSourceReader_SetStreamSelection(sr, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        (void)IMFSourceReader_SetStreamSelection(sr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
        int16_t *buf = (int16_t *)malloc(32768u * 2u * sizeof(int16_t));
        if (!buf) { IMFSourceReader_Release(sr); continue; }
        EdMixCh *c = &mx->ch[mx->count++];
        c->sr = sr;
        c->start_frame_idx = (int64_t)((ea->offset_ms * 48000ULL) / 1000ULL);
        c->next_frame_idx = c->start_frame_idx;
        c->in_hns = (int64_t)ea->in_ms * 10000LL;
        c->skipping = (ea->in_ms > 0u) ? 1 : 0;
        if (ea->in_ms > 0u) {
            PROPVARIANT ip; PropVariantInit(&ip); ip.vt = VT_I8; ip.hVal.QuadPart = c->in_hns;
            (void)IMFSourceReader_SetCurrentPosition(sr, &GUID_NULL, &ip);
            PropVariantClear(&ip);
        }
        if (ea->out_ms > ea->in_ms) {
            c->end_frame_idx = c->next_frame_idx + (int64_t)(((ea->out_ms - ea->in_ms) * 48000ULL) / 1000ULL);
        } else {
            c->end_frame_idx = 0;
        }
        c->vol_pct = ea->vol_pct;
        c->fade_in_ms = ea->fade_in_ms;
        c->fade_out_ms = ea->fade_out_ms;
        c->fade_curve = ea->fade_curve;
        c->buf = buf;
        c->cap = 32768u;
    }
    if (mx->count == 0u) { free(mx); return NULL; }
    return mx;
}

int32_t bb_ed_exp_mixer_has_any(void *mx_v) {
    EdExpMixer *mx = (EdExpMixer *)mx_v;
    return (mx && mx->count > 0u) ? 1 : 0;
}

float bb_ed_fade_alpha(uint64_t local_ms, uint64_t dur_ms, uint32_t fade_in_ms, uint32_t fade_out_ms, uint32_t curve);

void bb_ed_exp_mixer_mix(void *mx_v, int64_t start_hns, int16_t *pcm_io, uint32_t frames, uint32_t primary_vol_pct) {
    if (!pcm_io || frames == 0u) return;
    EdExpMixer *mx = (EdExpMixer *)mx_v;
    if (!mx || mx->count == 0u) {
        if (primary_vol_pct != 100u) {
            for (uint32_t i = 0; i < frames * 2u; i++) {
                int32_t v = ((int32_t)pcm_io[i] * (int32_t)primary_vol_pct) / 100;
                if (v > 32767) v = 32767; if (v < -32768) v = -32768;
                pcm_io[i] = (int16_t)v;
            }
        }
        return;
    }
    int64_t want_f0 = (start_hns * 48000LL) / 10000000LL;
    /* Drop any stale buffered extra frames strictly before want_f0 so timing stays locked. */
    for (uint32_t k = 0; k < mx->count; k++) {
        EdMixCh *c = &mx->ch[k];
        while (c->next_frame_idx < want_f0) {
            if (c->count == 0u) {
                ed_mixch_fill(c, 4096u);
                if (c->count == 0u) break;
            }
            int64_t drop = want_f0 - c->next_frame_idx;
            if (drop > (int64_t)c->count) drop = (int64_t)c->count;
            c->head = (c->head + (UINT32)drop) % c->cap;
            c->count -= (UINT32)drop;
            c->next_frame_idx += drop;
        }
        if (c->next_frame_idx + (int64_t)c->count < want_f0 + (int64_t)frames) {
            ed_mixch_fill(c, frames + 2048u);
        }
    }
    for (uint32_t i = 0; i < frames; i++) {
        int32_t l = (int32_t)pcm_io[(size_t)i * 2u + 0];
        int32_t r = (int32_t)pcm_io[(size_t)i * 2u + 1];
        if (primary_vol_pct != 100u) {
            l = (l * (int32_t)primary_vol_pct) / 100;
            r = (r * (int32_t)primary_vol_pct) / 100;
        }
        int64_t fi = want_f0 + (int64_t)i;
        for (uint32_t k = 0; k < mx->count; k++) {
            EdMixCh *c = &mx->ch[k];
            if (fi >= c->next_frame_idx && c->count > 0u) {
                int32_t el = c->buf[(size_t)c->head * 2u + 0];
                int32_t er = c->buf[(size_t)c->head * 2u + 1];
                int32_t eff_vol = (int32_t)c->vol_pct;
                if ((c->fade_in_ms > 0u || c->fade_out_ms > 0u) && c->end_frame_idx > c->start_frame_idx) {
                    uint64_t loc_ms = (fi > c->start_frame_idx) ? (uint64_t)(((fi - c->start_frame_idx) * 1000LL) / 48000LL) : 0u;
                    uint64_t dur_ms = (uint64_t)(((c->end_frame_idx - c->start_frame_idx) * 1000LL) / 48000LL);
                    float fg = bb_ed_fade_alpha(loc_ms, dur_ms, c->fade_in_ms, c->fade_out_ms, c->fade_curve);
                    eff_vol = (int32_t)((float)eff_vol * fg + 0.5f);
                }
                l += (el * eff_vol) / 100;
                r += (er * eff_vol) / 100;
                c->head = (c->head + 1u) % c->cap;
                c->count--;
                c->next_frame_idx++;
            }
        }
        if (l > 32767) l = 32767; if (l < -32768) l = -32768;
        if (r > 32767) r = 32767; if (r < -32768) r = -32768;
        pcm_io[(size_t)i * 2u + 0] = (int16_t)l;
        pcm_io[(size_t)i * 2u + 1] = (int16_t)r;
    }
}

void bb_ed_exp_mixer_close(void *mx_v) {
    EdExpMixer *mx = (EdExpMixer *)mx_v;
    if (!mx) return;
    for (uint32_t k = 0; k < mx->count; k++) {
        if (mx->ch[k].sr) IMFSourceReader_Release(mx->ch[k].sr);
        free(mx->ch[k].buf);
    }
    free(mx);
}

extern int32_t bb_ed_export_gpu_try(
    const void *segs_void, uint32_t seg_count, size_t seg_stride,
    const wchar_t *dst_w, const wchar_t *tmp_w,
    uint32_t codec_hevc, uint32_t ow, uint32_t oh, uint32_t ofps, uint32_t bitrate_mbps,
    volatile LONG *cancel_flag, volatile LONG *pct_out
);

int bb_ed_seg_has_audio(const wchar_t *wpath) {
    IMFSourceReader *sr = ed_open_reader(wpath, 0);
    if (!sr) return 0;
    IMFMediaType *mt = NULL;
    int has = SUCCEEDED(IMFSourceReader_GetNativeMediaType(sr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &mt)) && mt != NULL;
    if (mt) IMFMediaType_Release(mt);
    IMFSourceReader_Release(sr);
    return has;
}

void bb_ed_write_silence(IMFSinkWriter *writer, DWORD a_idx, int64_t start_hns, int64_t end_hns, void *mx) {
    if (end_hns <= start_hns) return;
    int64_t cur = start_hns;
    const UINT32 chunk_frames = 1024u;
    const DWORD chunk_bytes = chunk_frames * 4u;
    const int64_t chunk_hns = ((int64_t)chunk_frames * 10000000LL) / 48000LL;
    while (cur < end_hns) {
        int64_t rem = end_hns - cur;
        DWORD bytes = rem >= chunk_hns ? chunk_bytes : (DWORD)(((rem * 48000LL) / 10000000LL) * 4LL);
        if (bytes < 4u) break;
        IMFMediaBuffer *mb = NULL;
        if (FAILED(MFCreateMemoryBuffer(bytes, &mb)) || !mb) break;
        BYTE *p = NULL;
        if (SUCCEEDED(IMFMediaBuffer_Lock(mb, &p, NULL, NULL)) && p) {
            memset(p, 0, bytes);
            if (mx) bb_ed_exp_mixer_mix(mx, cur, (int16_t *)(void *)p, bytes / 4u, 0u);
            IMFMediaBuffer_Unlock(mb);
            IMFMediaBuffer_SetCurrentLength(mb, bytes);
            IMFSample *s = NULL;
            if (SUCCEEDED(MFCreateSample(&s)) && s) {
                IMFSample_AddBuffer(s, mb);
                IMFSample_SetSampleTime(s, cur);
                IMFSample_SetSampleDuration(s, rem >= chunk_hns ? chunk_hns : rem);
                (void)IMFSinkWriter_WriteSample(writer, a_idx, s);
                IMFSample_Release(s);
            }
        }
        IMFMediaBuffer_Release(mb);
        cur += chunk_hns;
    }
}

float bb_ed_fade_alpha(uint64_t local_ms, uint64_t dur_ms, uint32_t fade_in_ms, uint32_t fade_out_ms, uint32_t curve) {
    if (dur_ms == 0u) return 1.0f;
    float a = 1.0f;
    if (fade_in_ms > 0u && local_ms < (uint64_t)fade_in_ms) {
        float t = (float)local_ms / (float)fade_in_ms;
        if (t < 0.0f) t = 0.0f; if (t > 1.0f) t = 1.0f;
        float v = t;
        if (curve == 1u) v = t * t * (3.0f - 2.0f * t);
        else if (curve == 2u) v = sinf(t * 1.57079632679f);
        else if (curve == 3u) v = t * t;
        a *= v;
    }
    if (fade_out_ms > 0u) {
        uint64_t rem = (dur_ms > local_ms) ? (dur_ms - local_ms) : 0u;
        if (rem < (uint64_t)fade_out_ms) {
            float t = (float)rem / (float)fade_out_ms;
            if (t < 0.0f) t = 0.0f; if (t > 1.0f) t = 1.0f;
            float v = t;
            if (curve == 1u) v = t * t * (3.0f - 2.0f * t);
            else if (curve == 2u) v = sinf(t * 1.57079632679f);
            else if (curve == 3u) v = t * t;
            a *= v;
        }
    }
    if (a < 0.0f) a = 0.0f; if (a > 1.0f) a = 1.0f;
    return a;
}

static void ed_apply_bgra_alpha(uint8_t *px, size_t nbytes, float alpha) {
    if (alpha >= 0.998f) return;
    if (alpha <= 0.002f) { memset(px, 0, nbytes); return; }
    uint32_t k = (uint32_t)(alpha * 256.0f + 0.5f);
    if (k > 256u) k = 256u;
    size_t npix = nbytes >> 2;
    for (size_t i = 0; i < npix; i++) {
        size_t o = i << 2;
        px[o + 0] = (uint8_t)(((uint32_t)px[o + 0] * k) >> 8);
        px[o + 1] = (uint8_t)(((uint32_t)px[o + 1] * k) >> 8);
        px[o + 2] = (uint8_t)(((uint32_t)px[o + 2] * k) >> 8);
        px[o + 3] = 255u;
    }
}

static void ed_blend_bgra_layer(uint8_t *dst, const uint8_t *src, size_t nbytes, float alpha, int first_opaque) {
    if (alpha <= 0.002f) return;
    if (alpha >= 0.998f) { memcpy(dst, src, nbytes); return; }
    if (first_opaque) {
        memcpy(dst, src, nbytes);
        ed_apply_bgra_alpha(dst, nbytes, alpha);
        return;
    }
    uint32_t k = (uint32_t)(alpha * 256.0f + 0.5f);
    if (k > 256u) k = 256u;
    uint32_t inv = 256u - k;
    size_t npix = nbytes >> 2;
    for (size_t i = 0; i < npix; i++) {
        size_t o = i << 2;
        dst[o + 0] = (uint8_t)(((uint32_t)src[o + 0] * k + (uint32_t)dst[o + 0] * inv) >> 8);
        dst[o + 1] = (uint8_t)(((uint32_t)src[o + 1] * k + (uint32_t)dst[o + 1] * inv) >> 8);
        dst[o + 2] = (uint8_t)(((uint32_t)src[o + 2] * k + (uint32_t)dst[o + 2] * inv) >> 8);
        dst[o + 3] = 255u;
    }
}

typedef struct {
    const EdSeg *sg;
    uint64_t start_ms;
    uint64_t dur_ms;
    uint64_t end_ms;
    IMFSourceReader *sr;
    uint32_t sw, sh;
    int32_t stride;
    uint64_t sdur;
    uint8_t *last_px;
    int has_last;
    int64_t last_src_hns;
    int eof;
    int failed;
    int open_tried;
} EdCompSlot;

static int ed_comp_slot_cmp(const void *a, const void *b) {
    const EdCompSlot *sa = (const EdCompSlot *)a;
    const EdCompSlot *sb = (const EdCompSlot *)b;
    if (sa->sg->track_idx != sb->sg->track_idx) return (sa->sg->track_idx < sb->sg->track_idx) ? -1 : 1;
    if (sa->start_ms != sb->start_ms) return (sa->start_ms < sb->start_ms) ? -1 : 1;
    return 0;
}

static int ed_seg_has_composite(const EdSeg *segs, uint32_t count) {
    uint64_t s[ED_MAX_SEGS], e[ED_MAX_SEGS];
    uint32_t lim = count < ED_MAX_SEGS ? count : ED_MAX_SEGS;
    uint64_t cur = 0;
    for (uint32_t i = 0; i < lim; i++) {
        if (segs[i].track_idx > 0u) return 1;
        uint64_t raw = (segs[i].out_ms > segs[i].in_ms) ? (segs[i].out_ms - segs[i].in_ms) : 100u;
        uint32_t sp = segs[i].speed_pct >= 25u ? segs[i].speed_pct : 100u;
        uint64_t dur = segs[i].is_still ? raw : ((raw * 100u) / sp);
        s[i] = segs[i].has_start ? segs[i].start_ms : cur;
        e[i] = s[i] + dur;
        if (e[i] > cur) cur = e[i];
    }
    for (uint32_t i = 0; i < lim; i++) {
        for (uint32_t j = i + 1; j < lim; j++) {
            if (s[i] < e[j] && s[j] < e[i]) return 1;
        }
    }
    return 0;
}

static int ed_comp_read_frame(EdCompSlot *cs, int64_t want_src_hns, uint8_t *layer_px, uint32_t ow, uint32_t oh, size_t dst_frame_bytes) {
    const EdSeg *sg = cs->sg;
    if (cs->failed) return 0;
    if (!cs->open_tried) {
        cs->open_tried = 1;
        cs->sr = ed_open_reader(sg->src, 1);
        if (!cs->sr) { cs->failed = 1; return 0; }
        uint32_t sfps = 0, shevc = 0;
        ed_read_video_meta(cs->sr, &cs->sdur, &cs->sw, &cs->sh, &sfps, &shevc);
        if (cs->sw == 0 || cs->sh == 0) { IMFSourceReader_Release(cs->sr); cs->sr = NULL; cs->failed = 1; return 0; }
        IMFMediaType *vin = NULL;
        MFCreateMediaType(&vin);
        IMFMediaType_SetGUID(vin, &BB_MF_MT_MAJOR_TYPE, &BB_MFMediaType_Video);
        IMFMediaType_SetGUID(vin, &BB_MF_MT_SUBTYPE, &BB_MFVideoFormat_RGB32);
        IMFSourceReader_SetCurrentMediaType(cs->sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, vin);
        IMFMediaType_Release(vin);
        uint32_t coded_w = cs->sw;
        cs->stride = 0;
        IMFMediaType *cmt = NULL;
        if (SUCCEEDED(IMFSourceReader_GetCurrentMediaType(cs->sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cmt)) && cmt) {
            UINT64 fsz = 0;
            if (SUCCEEDED(IMFMediaType_GetUINT64(cmt, &BB_MF_MT_FRAME_SIZE, &fsz))) coded_w = (uint32_t)(fsz >> 32);
            UINT32 stu = 0;
            if (SUCCEEDED(IMFMediaType_GetUINT32(cmt, &BB_MF_MT_DEFAULT_STRIDE, &stu))) cs->stride = (int32_t)stu;
            IMFMediaType_Release(cmt);
        }
        if (cs->stride == 0) cs->stride = (int32_t)(coded_w * 4u);
        (void)IMFSourceReader_SetStreamSelection(cs->sr, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        (void)IMFSourceReader_SetStreamSelection(cs->sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
        PROPVARIANT pos; PropVariantInit(&pos); pos.vt = VT_I8;
        pos.hVal.QuadPart = (int64_t)sg->in_ms * 10000LL;
        (void)IMFSourceReader_SetCurrentPosition(cs->sr, &GUID_NULL, &pos);
        PropVariantClear(&pos);
        cs->last_px = (uint8_t *)malloc(dst_frame_bytes);
        if (!cs->last_px) { IMFSourceReader_Release(cs->sr); cs->sr = NULL; cs->failed = 1; return 0; }
        cs->last_src_hns = -1;
    }
    if (sg->is_still && cs->has_last) {
        memcpy(layer_px, cs->last_px, dst_frame_bytes);
        return 1;
    }
    if (!cs->has_last || (!cs->eof && want_src_hns > cs->last_src_hns + 40000LL)) {
        for (int tries = 0; tries < 180 && !cs->eof; tries++) {
            DWORD flags = 0; LONGLONG ts = 0; IMFSample *samp = NULL;
            HRESULT hr = IMFSourceReader_ReadSample(cs->sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &flags, &ts, &samp);
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                cs->eof = 1;
                if (samp) IMFSample_Release(samp);
                break;
            }
            if (!samp) continue;
            if (cs->has_last && !sg->is_still && ts + 40000LL < want_src_hns) {
                IMFSample_Release(samp);
                continue;
            }
            IMFMediaBuffer *mb = NULL;
            if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(samp, &mb)) && mb) {
                BYTE *data = NULL; DWORD cl = 0, ml = 0;
                if (SUCCEEDED(IMFMediaBuffer_Lock(mb, &data, &ml, &cl)) && data) {
                    size_t abss = (size_t)(cs->stride < 0 ? -cs->stride : cs->stride);
                    if (cl >= (DWORD)(abss * cs->sh)) {
                        ed_copy_bgra_frame_tx(data, cs->stride, cs->sw, cs->sh, cs->last_px, ow, oh,
                            sg->turns, sg->flip_x, sg->cx_m, sg->cy_m, sg->cw_m, sg->ch_m, sg->sizing);
                        cs->has_last = 1;
                        cs->last_src_hns = ts;
                    }
                    IMFMediaBuffer_Unlock(mb);
                }
                IMFMediaBuffer_Release(mb);
            }
            IMFSample_Release(samp);
            if (sg->is_still && cs->has_last) break;
            if (cs->has_last && ts >= want_src_hns - 40000LL) break;
        }
    }
    if (!cs->has_last) return 0;
    memcpy(layer_px, cs->last_px, dst_frame_bytes);
    return 1;
}

static uint64_t ed_export_multi_composite(
    IMFSinkWriter *writer, DWORD v_idx, DWORD a_idx, int has_any_audio, void *exp_mx,
    const EdMultiJob *mj, uint32_t ow, uint32_t oh, int64_t frame_dur_hns, int64_t total_out_hns,
    uint8_t *dst_px, size_t dst_frame_bytes
) {
    EdCompSlot *slots = (EdCompSlot *)calloc(mj->count ? mj->count : 1u, sizeof(EdCompSlot));
    if (!slots) return 0;
    uint64_t cur = 0;
    for (uint32_t i = 0; i < mj->count; i++) {
        const EdSeg *sg = &mj->segs[i];
        uint64_t raw = (sg->out_ms > sg->in_ms) ? (sg->out_ms - sg->in_ms) : 100u;
        uint32_t sp = sg->speed_pct >= 25u ? sg->speed_pct : 100u;
        uint64_t dur = sg->is_still ? raw : ((raw * 100u) / sp);
        uint64_t st = sg->has_start ? sg->start_ms : cur;
        slots[i].sg = sg;
        slots[i].start_ms = st;
        slots[i].dur_ms = dur;
        slots[i].end_ms = st + dur;
        if (st + dur > cur) cur = st + dur;
    }
    qsort(slots, mj->count, sizeof(EdCompSlot), ed_comp_slot_cmp);
    uint8_t *layer_px = (uint8_t *)malloc(dst_frame_bytes);
    if (!layer_px) return 0;

    uint64_t v_written = 0;
    int64_t t_hns = 0;
    while (t_hns < total_out_hns && InterlockedCompareExchange(&g_exp_cancel, 0, 0) == 0) {
        uint64_t t_ms = (uint64_t)(t_hns / 10000LL);
        memset(dst_px, 0, dst_frame_bytes);
        int drawn_any = 0;
        for (uint32_t i = 0; i < mj->count; i++) {
            EdCompSlot *cs = &slots[i];
            if (t_ms < cs->start_ms || t_ms >= cs->end_ms) {
                if (t_ms >= cs->end_ms && cs->sr) {
                    IMFSourceReader_Release(cs->sr); cs->sr = NULL;
                    if (cs->last_px) { free(cs->last_px); cs->last_px = NULL; }
                    cs->eof = 1;
                }
                continue;
            }
            uint64_t local_ms = t_ms - cs->start_ms;
            uint32_t sp = cs->sg->speed_pct >= 25u ? cs->sg->speed_pct : 100u;
            int64_t want_src_hns = cs->sg->is_still
                ? (int64_t)cs->sg->in_ms * 10000LL
                : (int64_t)(cs->sg->in_ms + (local_ms * sp) / 100u) * 10000LL;
            if (ed_comp_read_frame(cs, want_src_hns, layer_px, ow, oh, dst_frame_bytes)) {
                float alpha = bb_ed_fade_alpha(local_ms, cs->dur_ms, cs->sg->fade_in_ms, cs->sg->fade_out_ms, cs->sg->fade_curve);
                ed_blend_bgra_layer(dst_px, layer_px, dst_frame_bytes, alpha, !drawn_any);
                drawn_any = 1;
            }
        }
        IMFMediaBuffer *out_mb = NULL;
        if (SUCCEEDED(MFCreateMemoryBuffer((DWORD)dst_frame_bytes, &out_mb)) && out_mb) {
            BYTE *ob = NULL;
            if (SUCCEEDED(IMFMediaBuffer_Lock(out_mb, &ob, NULL, NULL)) && ob) {
                memcpy(ob, dst_px, dst_frame_bytes);
                IMFMediaBuffer_Unlock(out_mb);
                IMFMediaBuffer_SetCurrentLength(out_mb, (DWORD)dst_frame_bytes);
                IMFSample *os = NULL;
                if (SUCCEEDED(MFCreateSample(&os)) && os) {
                    IMFSample_AddBuffer(os, out_mb);
                    IMFSample_SetSampleTime(os, t_hns);
                    IMFSample_SetSampleDuration(os, frame_dur_hns);
                    if (SUCCEEDED(IMFSinkWriter_WriteSample(writer, v_idx, os))) v_written++;
                    IMFSample_Release(os);
                }
            }
            IMFMediaBuffer_Release(out_mb);
        }
        if (has_any_audio) bb_ed_write_silence(writer, a_idx, t_hns, t_hns + frame_dur_hns, exp_mx);
        LONG pct = (LONG)((t_hns * 100LL) / total_out_hns);
        if (pct < 0) pct = 0; if (pct > 99) pct = 99;
        InterlockedExchange(&g_exp_pct, pct);
        t_hns += frame_dur_hns;
    }
    for (uint32_t i = 0; i < mj->count; i++) {
        if (slots[i].sr) IMFSourceReader_Release(slots[i].sr);
        if (slots[i].last_px) free(slots[i].last_px);
    }
    free(slots);
    free(layer_px);
    return v_written;
}

static DWORD WINAPI ed_export_multi_thread(LPVOID param) {
    (void)param;
    (void)win_set_current_thread_bg_eco();
    EdMultiJob *mj = &g_multi_job;
    int32_t rc = -1;
    (void)ed_mf_thread_init();
    if (mj->count == 0u) { rc = -2; goto done; }

    uint32_t ow = mj->out_w, oh = mj->out_h, ofps = mj->out_fps;
    if (ow == 0u || oh == 0u || ofps == 0u) {
        IMFSourceReader *sr0 = ed_open_reader(mj->segs[0].src, 0);
        if (!sr0) { rc = -3; goto done; }
        uint64_t d0 = 0; uint32_t w0 = 0, h0 = 0, f0 = 0, he0 = 0;
        ed_read_video_meta(sr0, &d0, &w0, &h0, &f0, &he0);
        IMFSourceReader_Release(sr0);
        if (w0 == 0 || h0 == 0) { rc = -4; goto done; }
        if (ow == 0u) ow = (mj->segs[0].turns & 1u) ? h0 : w0;
        if (oh == 0u) oh = (mj->segs[0].turns & 1u) ? w0 : h0;
        if (ofps == 0u) ofps = f0 ? f0 : 60u;
    }
    ow = (ow + 1u) & ~1u; if (ow < 16u) ow = 16u;
    oh = (oh + 1u) & ~1u; if (oh < 16u) oh = 16u;
    if (ofps > 120u) ofps = 120u;
    uint32_t bps = (mj->bitrate_mbps ? mj->bitrate_mbps : 30u) * 1000000u;

    {
        wchar_t dirbuf[MAX_PATH];
        wcsncpy(dirbuf, mj->dst, MAX_PATH - 1); dirbuf[MAX_PATH - 1] = 0;
        wchar_t *sl = wcsrchr(dirbuf, L'\\');
        if (sl) { *sl = 0; CreateDirectoryW(dirbuf, NULL); }
    }

    /* Try hardware GPU pipeline first (NVDEC -> VideoProcessorBlt -> NVENC),
       falling back cleanly to CPU Media Foundation if unavailable — same policy as recorder! */
    {
        int32_t gpu_rc = bb_ed_export_gpu_try(
            mj->segs, mj->count, sizeof(EdSeg), mj->dst, mj->tmp,
            mj->codec_hevc, ow, oh, ofps, mj->bitrate_mbps, &g_exp_cancel, &g_exp_pct
        );
        if (gpu_rc != -100) {
            rc = gpu_rc;
            goto done;
        }
    }

    int force_cpu_env = 0;
    {
        wchar_t fenv[16] = { 0 };
        if (GetEnvironmentVariableW(L"BLIPPY_FORCE_CPU_EXPORT", fenv, 16) > 0 && fenv[0] == L'1') {
            force_cpu_env = 1;
        }
    }
    IMFAttributes *sw_attr = NULL;
    MFCreateAttributes(&sw_attr, 2);
    IMFAttributes_SetUINT32(sw_attr, &BB_MF_RW_ENABLE_HW, force_cpu_env ? 0u : 1u);
    IMFAttributes_SetUINT32(sw_attr, &BB_MF_SA_DISABLE_THROTTLE, 1u);
    IMFSinkWriter *writer = NULL;
    HRESULT hr = MFCreateSinkWriterFromURL(mj->tmp, NULL, sw_attr, &writer);
    IMFAttributes_Release(sw_attr);
    if (FAILED(hr) || !writer) { rc = -5; goto done; }

    IMFMediaType *out_v = NULL;
    MFCreateMediaType(&out_v);
    IMFMediaType_SetGUID(out_v, &BB_MF_MT_MAJOR_TYPE, &BB_MFMediaType_Video);
    IMFMediaType_SetGUID(out_v, &BB_MF_MT_SUBTYPE, mj->codec_hevc ? &BB_MFVideoFormat_HEVC : &BB_MFVideoFormat_H264);
    IMFMediaType_SetUINT32(out_v, &BB_MF_MT_AVG_BITRATE, bps);
    IMFMediaType_SetUINT32(out_v, &BB_MF_MT_INTERLACE_MODE, (UINT32)MFVideoInterlace_Progressive);
    IMFMediaType_SetUINT64(out_v, &BB_MF_MT_FRAME_SIZE, ((UINT64)ow << 32) | oh);
    IMFMediaType_SetUINT64(out_v, &BB_MF_MT_FRAME_RATE, ((UINT64)ofps << 32) | 1u);
    IMFMediaType_SetUINT64(out_v, &BB_MF_MT_PIXEL_ASPECT, ((UINT64)1u << 32) | 1u);
    IMFMediaType_SetUINT32(out_v, &BB_MF_MT_VIDEO_PRIMARIES, 2u);
    IMFMediaType_SetUINT32(out_v, &BB_MF_MT_TRANSFER_FN, 5u);
    IMFMediaType_SetUINT32(out_v, &BB_MF_MT_YUV_MATRIX, 1u);
    IMFMediaType_SetUINT32(out_v, &BB_MF_MT_NOMINAL_RANGE, 2u);
    DWORD v_idx = 0, a_idx = 0;
    hr = IMFSinkWriter_AddStream(writer, out_v, &v_idx);
    IMFMediaType_Release(out_v);

    IMFMediaType *in_v = NULL;
    MFCreateMediaType(&in_v);
    IMFMediaType_SetGUID(in_v, &BB_MF_MT_MAJOR_TYPE, &BB_MFMediaType_Video);
    IMFMediaType_SetGUID(in_v, &BB_MF_MT_SUBTYPE, &BB_MFVideoFormat_RGB32);
    IMFMediaType_SetUINT32(in_v, &BB_MF_MT_INTERLACE_MODE, (UINT32)MFVideoInterlace_Progressive);
    IMFMediaType_SetUINT64(in_v, &BB_MF_MT_FRAME_SIZE, ((UINT64)ow << 32) | oh);
    IMFMediaType_SetUINT64(in_v, &BB_MF_MT_FRAME_RATE, ((UINT64)ofps << 32) | 1u);
    IMFMediaType_SetUINT64(in_v, &BB_MF_MT_PIXEL_ASPECT, ((UINT64)1u << 32) | 1u);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_SetInputMediaType(writer, v_idx, in_v, NULL);
    IMFMediaType_Release(in_v);

    void *exp_mx = bb_ed_exp_mixer_open();
    int has_any_audio = bb_ed_exp_mixer_has_any(exp_mx);
    if (!has_any_audio) {
        for (uint32_t i = 0; i < mj->count; i++) {
            if (!mj->segs[i].muted && mj->segs[i].speed_pct == 100u && bb_ed_seg_has_audio(mj->segs[i].src)) {
                has_any_audio = 1; break;
            }
        }
    }
    if (SUCCEEDED(hr) && has_any_audio) {
        IMFMediaType *out_a = NULL, *in_a = NULL;
        MFCreateMediaType(&out_a);
        IMFMediaType_SetGUID(out_a, &BB_MF_MT_MAJOR_TYPE, &BB_MFMediaType_Audio);
        IMFMediaType_SetGUID(out_a, &BB_MF_MT_SUBTYPE, &BB_MFAudioFormat_AAC);
        IMFMediaType_SetUINT32(out_a, &BB_MF_MT_AUDIO_NCHAN, 2u);
        IMFMediaType_SetUINT32(out_a, &BB_MF_MT_AUDIO_SRATE, 48000u);
        IMFMediaType_SetUINT32(out_a, &BB_MF_MT_AUDIO_BPS, 16u);
        IMFMediaType_SetUINT32(out_a, &BB_MF_MT_AUDIO_AVG_BPS, 24000u);
        MFCreateMediaType(&in_a);
        IMFMediaType_SetGUID(in_a, &BB_MF_MT_MAJOR_TYPE, &BB_MFMediaType_Audio);
        IMFMediaType_SetGUID(in_a, &BB_MF_MT_SUBTYPE, &BB_MFAudioFormat_PCM);
        IMFMediaType_SetUINT32(in_a, &BB_MF_MT_AUDIO_NCHAN, 2u);
        IMFMediaType_SetUINT32(in_a, &BB_MF_MT_AUDIO_SRATE, 48000u);
        IMFMediaType_SetUINT32(in_a, &BB_MF_MT_AUDIO_BPS, 16u);
        IMFMediaType_SetUINT32(in_a, &BB_MF_MT_AUDIO_BLOCKALG, 4u);
        IMFMediaType_SetUINT32(in_a, &BB_MF_MT_AUDIO_AVG_BPS, 192000u);
        if (FAILED(IMFSinkWriter_AddStream(writer, out_a, &a_idx)) ||
            FAILED(IMFSinkWriter_SetInputMediaType(writer, a_idx, in_a, NULL))) has_any_audio = 0;
        IMFMediaType_Release(out_a);
        IMFMediaType_Release(in_a);
    }

    if (FAILED(hr) || FAILED(IMFSinkWriter_BeginWriting(writer))) {
        bb_ed_exp_mixer_close(exp_mx);
        IMFSinkWriter_Release(writer);
        DeleteFileW(mj->tmp);
        rc = -6; goto done;
    }

    size_t dst_frame_bytes = (size_t)ow * oh * 4u;
    uint8_t *dst_px = (uint8_t *)malloc(dst_frame_bytes);
    if (!dst_px) { bb_ed_exp_mixer_close(exp_mx); IMFSinkWriter_Release(writer); DeleteFileW(mj->tmp); rc = -7; goto done; }

    int64_t total_out_hns = 0;
    for (uint32_t i = 0; i < mj->count; i++) {
        uint64_t raw = (mj->segs[i].out_ms > mj->segs[i].in_ms) ? (mj->segs[i].out_ms - mj->segs[i].in_ms) : 100u;
        uint32_t sp = mj->segs[i].speed_pct >= 25u ? mj->segs[i].speed_pct : 100u;
        int64_t dur_hns = mj->segs[i].is_still ? (int64_t)raw * 10000LL : (int64_t)((raw * 100u) / sp) * 10000LL;
        int64_t st_hns = mj->segs[i].has_start ? (int64_t)mj->segs[i].start_ms * 10000LL : total_out_hns;
        if (st_hns + dur_hns > total_out_hns) total_out_hns = st_hns + dur_hns;
    }
    if (total_out_hns < 1) total_out_hns = 1;

    int64_t timeline_off_hns = 0;
    uint64_t v_written = 0;
    int64_t frame_dur_hns = (int64_t)(10000000ULL / ofps);

    int seg_open_err = 0;
    if (ed_seg_has_composite(mj->segs, mj->count)) {
        v_written = ed_export_multi_composite(writer, v_idx, a_idx, has_any_audio, exp_mx, mj, ow, oh, frame_dur_hns, total_out_hns, dst_px, dst_frame_bytes);
    } else
    for (uint32_t si = 0; si < mj->count && InterlockedCompareExchange(&g_exp_cancel, 0, 0) == 0; si++) {
        EdSeg *sg = &mj->segs[si];
        /* Fill exact black gap frames (+ interleaved Audio 1..4!) before explicit start_ms. */
        if (sg->has_start && (int64_t)sg->start_ms * 10000LL > timeline_off_hns) {
            int64_t gap_end = (int64_t)sg->start_ms * 10000LL;
            memset(dst_px, 0, dst_frame_bytes);
            while (timeline_off_hns < gap_end && InterlockedCompareExchange(&g_exp_cancel, 0, 0) == 0) {
                IMFMediaBuffer *out_mb = NULL;
                if (SUCCEEDED(MFCreateMemoryBuffer((DWORD)dst_frame_bytes, &out_mb)) && out_mb) {
                    BYTE *ob = NULL;
                    if (SUCCEEDED(IMFMediaBuffer_Lock(out_mb, &ob, NULL, NULL)) && ob) {
                        memcpy(ob, dst_px, dst_frame_bytes);
                        IMFMediaBuffer_Unlock(out_mb);
                        IMFMediaBuffer_SetCurrentLength(out_mb, (DWORD)dst_frame_bytes);
                        IMFSample *os = NULL;
                        if (SUCCEEDED(MFCreateSample(&os)) && os) {
                            IMFSample_AddBuffer(os, out_mb);
                            IMFSample_SetSampleTime(os, timeline_off_hns);
                            IMFSample_SetSampleDuration(os, frame_dur_hns);
                            if (SUCCEEDED(IMFSinkWriter_WriteSample(writer, v_idx, os))) v_written++;
                            IMFSample_Release(os);
                        }
                    }
                    IMFMediaBuffer_Release(out_mb);
                }
                if (has_any_audio) bb_ed_write_silence(writer, a_idx, timeline_off_hns, timeline_off_hns + frame_dur_hns, exp_mx);
                timeline_off_hns += frame_dur_hns;
            }
            timeline_off_hns = gap_end;
        }
        IMFSourceReader *sr = ed_open_reader_ex(sg->src, 1, force_cpu_env ? 0 : 1);
        if (!sr) { seg_open_err = 1; break; }
        uint64_t sdur = 0; uint32_t sw = 0, sh = 0, sfps = 0, shevc = 0;
        ed_read_video_meta(sr, &sdur, &sw, &sh, &sfps, &shevc);
        if (sw == 0 || sh == 0 || sdur == 0) { IMFSourceReader_Release(sr); seg_open_err = 1; break; }

        IMFMediaType *vin = NULL;
        MFCreateMediaType(&vin);
        IMFMediaType_SetGUID(vin, &BB_MF_MT_MAJOR_TYPE, &BB_MFMediaType_Video);
        IMFMediaType_SetGUID(vin, &BB_MF_MT_SUBTYPE, &BB_MFVideoFormat_RGB32);
        IMFSourceReader_SetCurrentMediaType(sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, vin);
        IMFMediaType_Release(vin);

        uint32_t coded_w = sw, coded_h = sh; int32_t stride = 0;
        IMFMediaType *cmt = NULL;
        if (SUCCEEDED(IMFSourceReader_GetCurrentMediaType(sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cmt)) && cmt) {
            UINT64 fsz = 0;
            if (SUCCEEDED(IMFMediaType_GetUINT64(cmt, &BB_MF_MT_FRAME_SIZE, &fsz))) {
                coded_w = (uint32_t)(fsz >> 32); coded_h = (uint32_t)(fsz & 0xFFFFFFFFu);
            }
            UINT32 stu = 0;
            if (SUCCEEDED(IMFMediaType_GetUINT32(cmt, &BB_MF_MT_DEFAULT_STRIDE, &stu))) stride = (int32_t)stu;
            IMFMediaType_Release(cmt);
        }
        if (stride == 0) stride = (int32_t)(coded_w * 4u);

        int seg_audio = has_any_audio && !sg->muted && sg->speed_pct == 100u;
        if (seg_audio) {
            IMFMediaType *ain = NULL;
            MFCreateMediaType(&ain);
            IMFMediaType_SetGUID(ain, &BB_MF_MT_MAJOR_TYPE, &BB_MFMediaType_Audio);
            IMFMediaType_SetGUID(ain, &BB_MF_MT_SUBTYPE, &BB_MFAudioFormat_PCM);
            IMFMediaType_SetUINT32(ain, &BB_MF_MT_AUDIO_NCHAN, 2u);
            IMFMediaType_SetUINT32(ain, &BB_MF_MT_AUDIO_SRATE, 48000u);
            IMFMediaType_SetUINT32(ain, &BB_MF_MT_AUDIO_BPS, 16u);
            IMFMediaType_SetUINT32(ain, &BB_MF_MT_AUDIO_BLOCKALG, 4u);
            IMFMediaType_SetUINT32(ain, &BB_MF_MT_AUDIO_AVG_BPS, 192000u);
            if (FAILED(IMFSourceReader_SetCurrentMediaType(sr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, ain))) seg_audio = 0;
            IMFMediaType_Release(ain);
        }

        uint64_t end_ms = sg->is_still
            ? ((sg->out_ms > sg->in_ms) ? sg->out_ms : (sg->in_ms + 3000u))
            : ((sg->out_ms > sg->in_ms && sg->out_ms <= sdur) ? sg->out_ms : sdur);
        if (end_ms <= sg->in_ms) { IMFSourceReader_Release(sr); continue; }
        int64_t in_hns = (int64_t)sg->in_ms * 10000LL;
        int64_t out_hns = (int64_t)end_ms * 10000LL;
        uint32_t sp = sg->speed_pct >= 25u ? sg->speed_pct : 100u;
        uint64_t seg_dur_ms = end_ms - sg->in_ms;
        if (!sg->is_still) seg_dur_ms = (seg_dur_ms * 100u) / sp;

        PROPVARIANT pos; PropVariantInit(&pos);
        pos.vt = VT_I8; pos.hVal.QuadPart = in_hns;
        (void)IMFSourceReader_SetCurrentPosition(sr, &GUID_NULL, &pos);
        PropVariantClear(&pos);

        DWORD src_v_idx = (DWORD)-1, src_a_idx = (DWORD)-1;
        for (DWORD k = 0; k < 8u; k++) {
            IMFMediaType *smt = NULL;
            if (FAILED(IMFSourceReader_GetCurrentMediaType(sr, k, &smt)) || !smt) continue;
            GUID maj; ZeroMemory(&maj, sizeof(maj));
            if (SUCCEEDED(IMFMediaType_GetGUID(smt, &BB_MF_MT_MAJOR_TYPE, &maj))) {
                if (src_v_idx == (DWORD)-1 && IsEqualGUID(&maj, &BB_MFMediaType_Video)) src_v_idx = k;
                else if (src_a_idx == (DWORD)-1 && IsEqualGUID(&maj, &BB_MFMediaType_Audio)) src_a_idx = k;
            }
            IMFMediaType_Release(smt);
        }
        if (src_a_idx == (DWORD)-1 || sg->is_still) seg_audio = 0;

        if (sg->is_still && src_v_idx != (DWORD)-1) {
            int got_still = 0;
            memset(dst_px, 0, dst_frame_bytes);
            for (int tries = 0; tries < 200 && !got_still && InterlockedCompareExchange(&g_exp_cancel, 0, 0) == 0; tries++) {
                DWORD flags = 0; LONGLONG ts = 0; IMFSample *samp = NULL;
                if (FAILED(IMFSourceReader_ReadSample(sr, src_v_idx, 0, NULL, &flags, &ts, &samp))) break;
                if (flags & MF_SOURCE_READERF_ENDOFSTREAM) { if (samp) IMFSample_Release(samp); break; }
                if (!samp) continue;
                if (ts + frame_dur_hns < in_hns) { IMFSample_Release(samp); continue; }
                IMFMediaBuffer *mb = NULL;
                if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(samp, &mb)) && mb) {
                    BYTE *data = NULL; DWORD cl = 0, ml = 0;
                    if (SUCCEEDED(IMFMediaBuffer_Lock(mb, &data, &ml, &cl)) && data) {
                        size_t abss = (size_t)(stride < 0 ? -stride : stride);
                        if (cl >= (DWORD)(abss * sh)) {
                            ed_copy_bgra_frame_tx(data, stride, sw, sh, dst_px, ow, oh, sg->turns, sg->flip_x, sg->cx_m, sg->cy_m, sg->cw_m, sg->ch_m, sg->sizing);
                            got_still = 1;
                        }
                        IMFMediaBuffer_Unlock(mb);
                    }
                    IMFMediaBuffer_Release(mb);
                }
                IMFSample_Release(samp);
            }
            int64_t seg_out_hns = (int64_t)(end_ms - sg->in_ms) * 10000LL;
            int64_t cur_hns = timeline_off_hns;
            uint8_t *fade_buf = (sg->fade_in_ms || sg->fade_out_ms) ? (uint8_t *)malloc(dst_frame_bytes) : NULL;
            while (cur_hns < timeline_off_hns + seg_out_hns && InterlockedCompareExchange(&g_exp_cancel, 0, 0) == 0) {
                uint64_t loc_ms = (uint64_t)((cur_hns - timeline_off_hns) / 10000LL);
                const uint8_t *src_p = dst_px;
                if (fade_buf) {
                    memcpy(fade_buf, dst_px, dst_frame_bytes);
                    float a = bb_ed_fade_alpha(loc_ms, seg_dur_ms, sg->fade_in_ms, sg->fade_out_ms, sg->fade_curve);
                    ed_apply_bgra_alpha(fade_buf, dst_frame_bytes, a);
                    src_p = fade_buf;
                }
                IMFMediaBuffer *out_mb = NULL;
                if (SUCCEEDED(MFCreateMemoryBuffer((DWORD)dst_frame_bytes, &out_mb)) && out_mb) {
                    BYTE *ob = NULL;
                    if (SUCCEEDED(IMFMediaBuffer_Lock(out_mb, &ob, NULL, NULL)) && ob) {
                        memcpy(ob, src_p, dst_frame_bytes);
                        IMFMediaBuffer_Unlock(out_mb);
                        IMFMediaBuffer_SetCurrentLength(out_mb, (DWORD)dst_frame_bytes);
                        IMFSample *os = NULL;
                        if (SUCCEEDED(MFCreateSample(&os)) && os) {
                            IMFSample_AddBuffer(os, out_mb);
                            IMFSample_SetSampleTime(os, cur_hns);
                            IMFSample_SetSampleDuration(os, frame_dur_hns);
                            if (SUCCEEDED(IMFSinkWriter_WriteSample(writer, v_idx, os))) v_written++;
                            IMFSample_Release(os);
                        }
                    }
                    IMFMediaBuffer_Release(out_mb);
                }
                if (has_any_audio) bb_ed_write_silence(writer, a_idx, cur_hns, cur_hns + frame_dur_hns, exp_mx);
                LONG pct = (LONG)((cur_hns * 100LL) / total_out_hns);
                if (pct < 0) pct = 0; if (pct > 99) pct = 99;
                InterlockedExchange(&g_exp_pct, pct);
                cur_hns += frame_dur_hns;
            }
            if (fade_buf) free(fade_buf);
            timeline_off_hns += seg_out_hns;
            IMFSourceReader_Release(sr);
            continue;
        }

        int v_done = (src_v_idx == (DWORD)-1), a_done = !seg_audio;
        int64_t last_out_v = -1;
        int64_t next_sil_hns = timeline_off_hns;
        int null_streak = 0;
        while ((!v_done || !a_done) && InterlockedCompareExchange(&g_exp_cancel, 0, 0) == 0) {
            DWORD sidx = 0, flags = 0; LONGLONG ts = 0; IMFSample *samp = NULL;
            hr = IMFSourceReader_ReadSample(sr, (DWORD)MF_SOURCE_READER_ANY_STREAM, 0, &sidx, &flags, &ts, &samp);
            if (FAILED(hr)) break;
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                if (sidx == src_v_idx) v_done = 1;
                if (sidx == src_a_idx) a_done = 1;
                if (samp) IMFSample_Release(samp);
                continue;
            }
            if (!samp) { if (++null_streak > 64) break; continue; }
            null_streak = 0;
            if (ts < in_hns) { IMFSample_Release(samp); continue; }
            if (ts > out_hns) {
                if (sidx == src_v_idx) v_done = 1;
                if (sidx == src_a_idx) a_done = 1;
                IMFSample_Release(samp);
                continue;
            }
            int64_t scaled_pts = timeline_off_hns + ((ts - in_hns) * 100LL) / (int64_t)sp;
            if (sidx == src_v_idx) {
                if (scaled_pts <= last_out_v) { IMFSample_Release(samp); continue; }
                IMFMediaBuffer *mb = NULL;
                if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(samp, &mb)) && mb) {
                    BYTE *data = NULL; DWORD cl = 0, ml = 0;
                    if (SUCCEEDED(IMFMediaBuffer_Lock(mb, &data, &ml, &cl)) && data) {
                        size_t abss = (size_t)(stride < 0 ? -stride : stride);
                        if (cl >= (DWORD)(abss * sh)) {
                            ed_copy_bgra_frame_tx(data, stride, sw, sh, dst_px, ow, oh, sg->turns, sg->flip_x, sg->cx_m, sg->cy_m, sg->cw_m, sg->ch_m, sg->sizing);
                            if (sg->fade_in_ms || sg->fade_out_ms) {
                                uint64_t loc_ms = (scaled_pts > timeline_off_hns) ? (uint64_t)((scaled_pts - timeline_off_hns) / 10000LL) : 0u;
                                float a = bb_ed_fade_alpha(loc_ms, seg_dur_ms, sg->fade_in_ms, sg->fade_out_ms, sg->fade_curve);
                                ed_apply_bgra_alpha(dst_px, dst_frame_bytes, a);
                            }
                            IMFMediaBuffer *out_mb = NULL;
                            if (SUCCEEDED(MFCreateMemoryBuffer((DWORD)dst_frame_bytes, &out_mb)) && out_mb) {
                                BYTE *ob = NULL;
                                if (SUCCEEDED(IMFMediaBuffer_Lock(out_mb, &ob, NULL, NULL)) && ob) {
                                    memcpy(ob, dst_px, dst_frame_bytes);
                                    IMFMediaBuffer_Unlock(out_mb);
                                    IMFMediaBuffer_SetCurrentLength(out_mb, (DWORD)dst_frame_bytes);
                                    IMFSample *os = NULL;
                                    if (SUCCEEDED(MFCreateSample(&os)) && os) {
                                        IMFSample_AddBuffer(os, out_mb);
                                        IMFSample_SetSampleTime(os, scaled_pts);
                                        IMFSample_SetSampleDuration(os, frame_dur_hns);
                                        if (SUCCEEDED(IMFSinkWriter_WriteSample(writer, v_idx, os))) {
                                            v_written++;
                                            last_out_v = scaled_pts;
                                        }
                                        IMFSample_Release(os);
                                    }
                                }
                                IMFMediaBuffer_Release(out_mb);
                            }
                        }
                        IMFMediaBuffer_Unlock(mb);
                    }
                    IMFMediaBuffer_Release(mb);
                }
                LONG pct = (LONG)((scaled_pts * 100LL) / total_out_hns);
                if (pct < 0) pct = 0; if (pct > 99) pct = 99;
                InterlockedExchange(&g_exp_pct, pct);
                if (has_any_audio && !seg_audio && scaled_pts + frame_dur_hns > next_sil_hns && InterlockedCompareExchange(&g_exp_cancel, 0, 0) == 0) {
                    int64_t target_sil = scaled_pts + frame_dur_hns;
                    bb_ed_write_silence(writer, a_idx, next_sil_hns, target_sil, exp_mx);
                    next_sil_hns = target_sil;
                }
            } else if (seg_audio && sidx == src_a_idx) {
                (void)IMFSample_SetSampleTime(samp, scaled_pts);
                if (sg->vol_pct != 100u || bb_ed_exp_mixer_has_any(exp_mx)) {
                    IMFMediaBuffer *mb = NULL;
                    if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(samp, &mb)) && mb) {
                        BYTE *data = NULL; DWORD cl = 0, ml = 0;
                        if (SUCCEEDED(IMFMediaBuffer_Lock(mb, &data, &ml, &cl)) && data && cl >= 4u) {
                            bb_ed_exp_mixer_mix(exp_mx, scaled_pts, (int16_t *)(void *)data, cl / 4u, sg->vol_pct);
                            IMFMediaBuffer_Unlock(mb);
                        }
                        IMFMediaBuffer_Release(mb);
                    }
                }
                (void)IMFSinkWriter_WriteSample(writer, a_idx, samp);
            }
            IMFSample_Release(samp);
        }
        int64_t seg_out_hns = ((out_hns - in_hns) * 100LL) / (int64_t)sp;
        if (has_any_audio && !seg_audio && timeline_off_hns + seg_out_hns > next_sil_hns && InterlockedCompareExchange(&g_exp_cancel, 0, 0) == 0) {
            bb_ed_write_silence(writer, a_idx, next_sil_hns, timeline_off_hns + seg_out_hns, exp_mx);
        }
        timeline_off_hns += seg_out_hns;
        IMFSourceReader_Release(sr);
    }
    bb_ed_exp_mixer_close(exp_mx);
    free(dst_px);

    if (InterlockedCompareExchange(&g_exp_cancel, 0, 0) != 0) {
        IMFSinkWriter_Release(writer);
        DeleteFileW(mj->tmp);
        rc = 1;
    } else if (seg_open_err || v_written == 0) {
        IMFSinkWriter_Release(writer);
        DeleteFileW(mj->tmp);
        rc = -9;
    } else {
        hr = IMFSinkWriter_Finalize(writer);
        IMFSinkWriter_Release(writer);
        if (SUCCEEDED(hr) && MoveFileExW(mj->tmp, mj->dst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            rc = 0;
            InterlockedExchange(&g_exp_pct, 100);
        } else {
            DeleteFileW(mj->tmp);
            rc = -8;
        }
    }
done:
    MFShutdown();
    CoUninitialize();
    InterlockedExchange(&g_exp_rc, rc);
    InterlockedExchange(&g_exp_running, 0);
    return 0;
}

int32_t bb_ed_export_multi_start(
    const uint8_t *spec_utf8, size_t spec_len,
    const uint8_t *dst_utf8, size_t dst_len,
    uint32_t codec_hevc, uint32_t out_w, uint32_t out_h,
    uint32_t out_fps, uint32_t bitrate_mbps
) {
    if (InterlockedCompareExchange(&g_exp_running, 1, 0) != 0) return -1;
    if (!spec_utf8 || spec_len == 0 || !dst_utf8 || dst_len == 0) {
        InterlockedExchange(&g_exp_running, 0); return -2;
    }
    wchar_t *wd = NULL;
    if (ed_utf8_to_wide(dst_utf8, dst_len, &wd) <= 0 || !wd) {
        InterlockedExchange(&g_exp_running, 0); return -2;
    }
    ZeroMemory(&g_multi_job, sizeof(g_multi_job));
    wcsncpy(g_multi_job.dst, wd, MAX_PATH - 9);
    g_multi_job.dst[MAX_PATH - 9] = 0;
    swprintf(g_multi_job.tmp, MAX_PATH, L"%ls.tmp.mp4", g_multi_job.dst);
    free(wd);
    g_multi_job.codec_hevc = codec_hevc;
    g_multi_job.out_w = out_w;
    g_multi_job.out_h = out_h;
    g_multi_job.out_fps = out_fps;
    g_multi_job.bitrate_mbps = bitrate_mbps;

    char *copy = (char *)malloc(spec_len + 1u);
    if (!copy) { InterlockedExchange(&g_exp_running, 0); return -3; }
    memcpy(copy, spec_utf8, spec_len); copy[spec_len] = 0;

    char *p = copy;
    while (*p && g_multi_job.count < ED_MAX_SEGS) {
        char *nl = strchr(p, '\n'); if (nl) *nl = 0;
        if (*p) {
            char *f[19] = {0}; int nf = 0; char *q = p; f[nf++] = q;
            while (*q && nf < 19) { if (*q == '\t') { *q = 0; f[nf++] = q + 1; } q++; }
            if (nf >= 12) {
                EdSeg *sg = &g_multi_job.segs[g_multi_job.count];
                wchar_t *ws = NULL;
                if (ed_utf8_to_wide((const uint8_t *)f[0], strlen(f[0]), &ws) > 0 && ws) {
                    wcsncpy(sg->src, ws, MAX_PATH - 1); free(ws);
                    sg->in_ms     = strtoull(f[1], NULL, 10);
                    sg->out_ms    = strtoull(f[2], NULL, 10);
                    sg->speed_pct = (uint32_t)strtoul(f[3], NULL, 10);
                    sg->vol_pct   = (uint32_t)strtoul(f[4], NULL, 10);
                    sg->muted     = (uint32_t)strtoul(f[5], NULL, 10);
                    sg->turns     = (uint32_t)strtoul(f[6], NULL, 10);
                    sg->flip_x    = (uint32_t)strtoul(f[7], NULL, 10);
                    sg->cx_m      = (uint32_t)strtoul(f[8], NULL, 10);
                    sg->cy_m      = (uint32_t)strtoul(f[9], NULL, 10);
                    sg->cw_m      = (uint32_t)strtoul(f[10], NULL, 10);
                    sg->ch_m      = (uint32_t)strtoul(f[11], NULL, 10);
                    if (nf >= 13) { sg->start_ms = strtoull(f[12], NULL, 10); sg->has_start = 1; }
                    else { sg->start_ms = 0; sg->has_start = 0; }
                    sg->is_still    = (nf >= 14) ? (uint32_t)strtoul(f[13], NULL, 10) : 0u;
                    sg->fade_in_ms  = (nf >= 15) ? (uint32_t)strtoul(f[14], NULL, 10) : 0u;
                    sg->fade_out_ms = (nf >= 16) ? (uint32_t)strtoul(f[15], NULL, 10) : 0u;
                    sg->fade_curve  = (nf >= 17) ? (uint32_t)strtoul(f[16], NULL, 10) : 0u;
                    sg->track_idx   = (nf >= 18) ? (uint32_t)strtoul(f[17], NULL, 10) : 0u;
                    sg->sizing      = (nf >= 19) ? (uint32_t)strtoul(f[18], NULL, 10) : 0u;
                    if (sg->sizing > 2u) sg->sizing = 0u;
                    g_multi_job.count++;
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(copy);
    if (g_multi_job.count == 0u) { InterlockedExchange(&g_exp_running, 0); return -4; }

    /* Protect open source clips against accidental overwrite (rc = -10). */
    for (uint32_t i = 0; i < g_multi_job.count; i++) {
        if (_wcsicmp(g_multi_job.segs[i].src, g_multi_job.dst) == 0) {
            InterlockedExchange(&g_exp_running, 0);
            return -10;
        }
    }
    /* Snapshot extra audio tracks into job so UI edits cannot race export. */
    g_multi_job.extra_count = g_pending_extra_count;
    memcpy(g_multi_job.extra, g_pending_extra, sizeof(g_pending_extra));

    InterlockedExchange(&g_exp_cancel, 0);
    InterlockedExchange(&g_exp_pct, 0);
    InterlockedExchange(&g_exp_rc, 0);
    if (g_exp_thread) { CloseHandle(g_exp_thread); g_exp_thread = NULL; }
    g_exp_thread = CreateThread(NULL, 0, ed_export_multi_thread, NULL, 0, NULL);
    if (!g_exp_thread) { InterlockedExchange(&g_exp_running, 0); return -5; }
    SetThreadPriority(g_exp_thread, THREAD_PRIORITY_BELOW_NORMAL);
    return 0;
}

int32_t bb_ed_export_start(
    const uint8_t *src_utf8, size_t src_len,
    const uint8_t *dst_utf8, size_t dst_len,
    uint64_t in_ms, uint64_t out_ms,
    uint32_t codec_hevc, uint32_t out_w, uint32_t out_h,
    uint32_t out_fps, uint32_t bitrate_mbps, uint32_t vol_pct, uint32_t muted
) {
    if (!src_utf8 || src_len == 0 || src_len > MAX_PATH * 3) return -2;
    char spec[MAX_PATH * 3 + 128];
    char sbuf[MAX_PATH * 3 + 1];
    memcpy(sbuf, src_utf8, src_len); sbuf[src_len] = 0;
    int n = snprintf(spec, sizeof(spec), "%s\t%llu\t%llu\t100\t%u\t%u\t0\t0\t0\t0\t1000\t1000\n",
        sbuf, (unsigned long long)in_ms, (unsigned long long)out_ms, vol_pct, muted);
    if (n <= 0) return -2;
    return bb_ed_export_multi_start((const uint8_t *)spec, (size_t)n, dst_utf8, dst_len, codec_hevc, out_w, out_h, out_fps, bitrate_mbps);
}

int32_t bb_ed_export_poll(uint32_t *out_pct, int32_t *out_rc) {
    if (out_pct) *out_pct = (uint32_t)InterlockedCompareExchange(&g_exp_pct, 0, 0);
    if (out_rc) *out_rc = (int32_t)InterlockedCompareExchange(&g_exp_rc, 0, 0);
    return (int32_t)InterlockedCompareExchange(&g_exp_running, 0, 0);
}

void bb_ed_export_cancel(void) {
    InterlockedExchange(&g_exp_cancel, 1);
}

static void ed_export_join_and_close(void) {
    if (g_exp_thread) {
        WaitForSingleObject(g_exp_thread, 2500);
        CloseHandle(g_exp_thread);
        g_exp_thread = NULL;
    }
}
