/* Zero-copy D3D11 GPU Video Player + GPU Hardware Export + Live WASAPI Audio for Blippy Editor.
   Hardened invariants:
   - Explicit hardware DXGI adapter picker (skips software/virtual adapters such as MuMuPlayer).
   - Deterministic 20/20 cold-boot: child HWND created hidden, backbuffer cleared before show,
     SWP_SHOWWINDOW (never SW_SHOWNA!), g_last_nv12 VRAM cache re-presented on Resize/Paint/Alt+Tab,
     and g_gp_first_presented gate so background thumbs never contend with first NVDEC frame.
   - True ~0% idle CPU/GPU when paused (INFINITE event waits on both GPU and audio threads).
   - Latest-seek-wins: ReadSample loop aborts immediately on new g_seek_gen.
   - Anti-pop 4 ms micro-fade in WASAPI PCM FIFO (250 ms buffer, 0 truncation, silent-clip aware).
   - DXGI_ERROR_DEVICE_REMOVED / DXGI_ERROR_DEVICE_RESET auto-recovery.
   - Bulletproof GPU export (NVDEC -> VideoProcessorBlt -> NVENC, 4-surface NV12 ring,
     actual audio stream probe, silence PCM injection for no-audio/muted/speed!=100 clips,
     FPS resampling, BLIPPY_FORCE_CPU_EXPORT=1 switch, strict error reporting).
   - Optional BLIPPY_PROFILE_BOOT=1 QPC boot timeline logging. */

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
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <limits.h>

extern HWND bb_resolve_hwnd_pub(uint64_t hwnd_u64);
extern float bb_win_dpi_scale(uint64_t hwnd_u64);
extern void *blood_win_shared_d3d11_device(void);
extern int bb_ed_seg_has_audio(const wchar_t *wpath);
extern void bb_ed_write_silence(IMFSinkWriter *writer, DWORD a_idx, int64_t start_hns, int64_t end_hns, void *mx);
extern void *bb_ed_exp_mixer_open(void);
extern int32_t bb_ed_exp_mixer_has_any(void *mx_v);
extern void bb_ed_exp_mixer_mix(void *mx_v, int64_t start_hns, int16_t *pcm_io, uint32_t frames, uint32_t primary_vol_pct);
extern void bb_ed_exp_mixer_close(void *mx_v);

static const GUID G_IID_ID3D11Multithread   = { 0x9b7e4e00, 0x342c, 0x4106, { 0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0 } };
static const GUID G_IID_ID3D11VideoDevice   = { 0x10ec4d5b, 0x975a, 0x4689, { 0xb9, 0xe4, 0xd0, 0xaa, 0xc3, 0x0f, 0xe3, 0x33 } };
static const GUID G_IID_ID3D11VideoContext  = { 0x61f21c45, 0x3c0e, 0x4a74, { 0x9c, 0xea, 0x67, 0x10, 0x0d, 0x9a, 0xd5, 0xe4 } };
static const GUID G_IID_ID3D11VideoContext1 = { 0xa7f026da, 0xa5f8, 0x4487, { 0xa5, 0x64, 0x15, 0xe3, 0x43, 0x57, 0x65, 0x1e } };
static const GUID G_IID_ID3D11Texture2D     = { 0x6f15aaf2, 0xd208, 0x4e89, { 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c } };
static const GUID G_IID_IDXGIDevice         = { 0x54ec77fa, 0x1377, 0x44e6, { 0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c } };
static const GUID G_IID_IDXGIFactory2       = { 0x50c83a1c, 0xe072, 0x4c48, { 0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0 } };
static const GUID G_IID_IMFDXGIBuffer       = { 0xe7174cfa, 0x1c9e, 0x48b1, { 0x88, 0x66, 0x62, 0x62, 0x26, 0xbf, 0xc2, 0x58 } };
static const GUID G_IID_IMF2DBuffer         = { 0x7dc9d5f9, 0x9ed9, 0x44ec, { 0x9b, 0xbf, 0x06, 0x00, 0xbb, 0x58, 0x9f, 0xbb } };
static const GUID G_IID_IMMDeviceEnumerator = { 0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 } };
static const GUID G_CLSID_MMDeviceEnum      = { 0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e } };
static const GUID G_IID_IAudioClient        = { 0x1cb9ad4c, 0xdbfa, 0x4c32, { 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2 } };
static const GUID G_IID_IAudioRenderClient  = { 0xf294acfc, 0x3146, 0x4483, { 0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2 } };

static const GUID G_MF_MT_MAJOR_TYPE        = { 0x48eba18e, 0xf8c9, 0x4687, { 0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f } };
static const GUID G_MF_MT_SUBTYPE           = { 0xf7e34c9a, 0x42e8, 0x4714, { 0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5 } };
static const GUID G_MF_MT_FRAME_SIZE        = { 0x1652c33d, 0xd6b2, 0x4012, { 0xb8, 0x34, 0x72, 0x03, 0x08, 0x49, 0xa3, 0x7d } };
static const GUID G_MF_MT_FRAME_RATE        = { 0xc459a2e8, 0x3d2c, 0x4e44, { 0xb1, 0x32, 0xfe, 0xe5, 0x15, 0x6c, 0x7b, 0xb0 } };
static const GUID G_MF_MT_PIXEL_ASPECT      = { 0xc6376a1e, 0x8d0a, 0x4027, { 0xbe, 0x45, 0x6d, 0x9a, 0x0a, 0xd3, 0x9b, 0xb6 } };
static const GUID G_MF_MT_INTERLACE_MODE    = { 0xe2724bb8, 0xe676, 0x4806, { 0xb4, 0xb2, 0xa8, 0xd6, 0xef, 0xb4, 0x4c, 0xcd } };
static const GUID G_MF_MT_AVG_BITRATE       = { 0x20332624, 0xfb0d, 0x4d9e, { 0xbd, 0x0d, 0xcb, 0xf6, 0x78, 0x6c, 0x10, 0x2e } };
static const GUID G_MF_MT_VIDEO_PRIMARIES   = { 0xdbfbe4d7, 0x0740, 0x4ee0, { 0x81, 0x92, 0x85, 0x0a, 0xb0, 0xe2, 0x19, 0x35 } };
static const GUID G_MF_MT_TRANSFER_FN       = { 0x5fb0fce9, 0xbe5c, 0x4935, { 0xa8, 0x11, 0xec, 0x83, 0x8f, 0x8e, 0xed, 0x93 } };
static const GUID G_MF_MT_YUV_MATRIX        = { 0x3e23d450, 0x2c75, 0x4d25, { 0xa0, 0x0e, 0xb9, 0x16, 0x70, 0xd1, 0x23, 0x27 } };
static const GUID G_MF_MT_NOMINAL_RANGE     = { 0xc21b8ee5, 0xb956, 0x4071, { 0x8d, 0xaf, 0x32, 0x5e, 0xdf, 0x5c, 0xab, 0x11 } };
static const GUID G_MF_MT_MIN_DISPLAY_AP    = { 0x85100856, 0x4d3a, 0x4b74, { 0x96, 0x4c, 0x2c, 0x6d, 0x2f, 0x58, 0x0e, 0x61 } };
static const GUID G_MF_MT_AUDIO_NCHAN       = { 0x37e48bf5, 0x645e, 0x4c5b, { 0x89, 0xde, 0xad, 0xa9, 0xe2, 0x9b, 0x69, 0x6a } };
static const GUID G_MF_MT_AUDIO_SRATE       = { 0x5faeeae7, 0x0290, 0x4c31, { 0x9e, 0x8a, 0xc5, 0x34, 0xf6, 0x8d, 0x9d, 0xba } };
static const GUID G_MF_MT_AUDIO_BPS         = { 0xf2deb57f, 0x40fa, 0x4764, { 0xaa, 0x33, 0xed, 0x4f, 0x2d, 0x1f, 0xf6, 0x69 } };
static const GUID G_MF_MT_AUDIO_BLOCKALG    = { 0x322de230, 0x9eeb, 0x43bd, { 0xab, 0x7a, 0xff, 0x41, 0x22, 0x51, 0x54, 0x1d } };
static const GUID G_MF_MT_AUDIO_AVG_BPS     = { 0x1aab75c8, 0xcfef, 0x451c, { 0xab, 0x95, 0xac, 0x03, 0x4b, 0x8e, 0x17, 0x31 } };

static const GUID G_MFMediaType_Video       = { 0x73646976, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID G_MFMediaType_Audio       = { 0x73647561, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID G_MFVideoFormat_NV12      = { 0x3231564e, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID G_MFVideoFormat_H264      = { 0x34363248, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID G_MFVideoFormat_HEVC      = { 0x43564548, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID G_MFAudioFormat_PCM       = { 0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID G_MFAudioFormat_AAC       = { 0x00001610, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };

static const GUID G_MF_PD_DURATION          = { 0x6c990d33, 0xbb8e, 0x477a, { 0x85, 0x98, 0x0d, 0x5d, 0x96, 0xfc, 0xd8, 0x8a } };
static const GUID G_MF_RW_ENABLE_HW         = { 0xa634a91c, 0x822b, 0x41b9, { 0xa4, 0x94, 0x4d, 0xe4, 0x64, 0x36, 0x12, 0xb0 } };
static const GUID G_MF_SR_D3D_MANAGER       = { 0xec822da2, 0xe1e9, 0x4b29, { 0xa0, 0xd8, 0x56, 0x3c, 0x71, 0x9f, 0x52, 0x69 } };
static const GUID G_MFSampleExt_Discont     = { 0x9cdf01d9, 0xa0f0, 0x43ba, { 0xb0, 0x77, 0xea, 0xa0, 0x6c, 0xbd, 0x72, 0x8a } };
static const GUID G_IID_ICodecAPI           = { 0x901db4c7, 0x31ce, 0x41a2, { 0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda } };
static const GUID G_CODECAPI_ForceKeyFrame  = { 0x398c1b98, 0x8353, 0x475a, { 0x9e, 0xf2, 0x8f, 0x26, 0x5d, 0x26, 0x03, 0x45 } };
typedef struct BBIUnknownVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(void *, REFIID, void **);
    ULONG   (STDMETHODCALLTYPE *AddRef)(void *);
    ULONG   (STDMETHODCALLTYPE *Release)(void *);
    HRESULT (STDMETHODCALLTYPE *IsSupported)(void *, const GUID *);
    HRESULT (STDMETHODCALLTYPE *IsModifiable)(void *, const GUID *);
    HRESULT (STDMETHODCALLTYPE *GetParameterRange)(void *, const GUID *, VARIANT *, VARIANT *, VARIANT *);
    HRESULT (STDMETHODCALLTYPE *GetParameterValues)(void *, const GUID *, VARIANT **, ULONG *);
    HRESULT (STDMETHODCALLTYPE *GetDefaultValue)(void *, const GUID *, VARIANT *);
    HRESULT (STDMETHODCALLTYPE *GetValue)(void *, const GUID *, VARIANT *);
    HRESULT (STDMETHODCALLTYPE *SetValue)(void *, const GUID *, VARIANT *);
} BBICodecAPIVtbl;
typedef struct { BBICodecAPIVtbl *lpVtbl; } BBICodecAPI;

static int64_t g_qpc_freq = 0;

static int64_t gpu_qpc_now_hns(void) {
    if (g_qpc_freq == 0) {
        LARGE_INTEGER f; QueryPerformanceFrequency(&f);
        g_qpc_freq = f.QuadPart > 0 ? f.QuadPart : 10000000LL;
    }
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    int64_t q = c.QuadPart / g_qpc_freq;
    int64_t r = c.QuadPart % g_qpc_freq;
    return q * 10000000LL + (r * 10000000LL) / g_qpc_freq;
}

static int gpu_utf8_to_wide(const uint8_t *src, size_t len, wchar_t *dst, size_t cap) {
    if (!src || len == 0 || !dst || cap < 2) return -1;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)src, (int)len, dst, (int)(cap - 1));
    if (n <= 0) { dst[0] = 0; return -1; }
    dst[n] = 0;
    return n;
}

static int gpu_create_d3d11_and_dm(
    ID3D11Device **out_dev, ID3D11DeviceContext **out_ctx,
    IMFDXGIDeviceManager **out_dm, UINT *out_token
) {
    *out_dev = NULL; *out_ctx = NULL; *out_dm = NULL; *out_token = 0;

    ID3D11Device *dev = (ID3D11Device *)blood_win_shared_d3d11_device();
    ID3D11DeviceContext *ctx = NULL;
    if (dev) {
        ID3D11VideoDevice *vprobe = NULL;
        HRESULT vhr = ID3D11Device_QueryInterface(dev, &G_IID_ID3D11VideoDevice, (void **)&vprobe);
        if (SUCCEEDED(vhr) && vprobe) {
            ID3D11VideoDevice_Release(vprobe);
            ID3D11Device_GetImmediateContext(dev, &ctx);
            if (!ctx) {
                ID3D11Device_Release(dev);
                dev = NULL;
            }
        } else {
            if (vprobe) ID3D11VideoDevice_Release(vprobe);
            ID3D11Device_Release(dev);
            dev = NULL;
        }
    }

    if (!dev) {
        IDXGIFactory1 *fac = NULL;
        if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac)) || !fac) return -1;

        IDXGIAdapter1 *best = NULL;
        SIZE_T best_vram = 0;
        for (UINT i = 0; ; i++) {
            IDXGIAdapter1 *ad = NULL;
            if (FAILED(IDXGIFactory1_EnumAdapters1(fac, i, &ad)) || !ad) break;
            DXGI_ADAPTER_DESC1 desc;
            ZeroMemory(&desc, sizeof(desc));
            if (SUCCEEDED(IDXGIAdapter1_GetDesc1(ad, &desc))) {
                int is_sw = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
                int is_virt = (wcsstr(desc.Description, L"Virtual") != NULL ||
                               wcsstr(desc.Description, L"MuMu") != NULL ||
                               wcsstr(desc.Description, L"Basic Render") != NULL);
                if (!is_sw && !is_virt && desc.DedicatedVideoMemory >= best_vram) {
                    if (best) IDXGIAdapter1_Release(best);
                    best = ad;
                    best_vram = desc.DedicatedVideoMemory;
                    continue;
                }
            }
            IDXGIAdapter1_Release(ad);
        }
        IDXGIFactory1_Release(fac);
        if (!best) return -2;

        D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
        UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        HRESULT hr = D3D11CreateDevice(
            (IDXGIAdapter *)best, D3D_DRIVER_TYPE_UNKNOWN, NULL, flags,
            levels, 2, D3D11_SDK_VERSION, &dev, &got, &ctx
        );
        IDXGIAdapter1_Release(best);
        if (FAILED(hr) || !dev || !ctx) return -3;
    }

    ID3D11Multithread *mt = NULL;
    if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &G_IID_ID3D11Multithread, (void **)&mt)) && mt) {
        ID3D11Multithread_SetMultithreadProtected(mt, TRUE);
        ID3D11Multithread_Release(mt);
    }

    IMFDXGIDeviceManager *dm = NULL;
    UINT tok = 0;
    HRESULT hr = MFCreateDXGIDeviceManager(&tok, &dm);
    if (FAILED(hr) || !dm) {
        ID3D11DeviceContext_Release(ctx);
        ID3D11Device_Release(dev);
        return -4;
    }
    hr = IMFDXGIDeviceManager_ResetDevice(dm, (IUnknown *)dev, tok);
    if (FAILED(hr)) {
        IMFDXGIDeviceManager_Release(dm);
        ID3D11DeviceContext_Release(ctx);
        ID3D11Device_Release(dev);
        return -5;
    }
    *out_dev = dev; *out_ctx = ctx; *out_dm = dm; *out_token = tok;
    return 0;
}

static void gpu_read_meta(
    IMFSourceReader *sr, uint64_t *out_dur_ms,
    uint32_t *out_disp_w, uint32_t *out_disp_h, uint32_t *out_fps
) {
    *out_dur_ms = 0; *out_disp_w = 0; *out_disp_h = 0; *out_fps = 0;
    PROPVARIANT pv; PropVariantInit(&pv);
    if (SUCCEEDED(IMFSourceReader_GetPresentationAttribute(sr, (DWORD)MF_SOURCE_READER_MEDIASOURCE, &G_MF_PD_DURATION, &pv))) {
        if (pv.vt == VT_UI8) *out_dur_ms = (uint64_t)(pv.uhVal.QuadPart / 10000ULL);
        else if (pv.vt == VT_I8 && pv.hVal.QuadPart > 0) *out_dur_ms = (uint64_t)(pv.hVal.QuadPart / 10000LL);
        PropVariantClear(&pv);
    }
    IMFMediaType *mt = NULL;
    if (SUCCEEDED(IMFSourceReader_GetNativeMediaType(sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &mt)) && mt) {
        UINT64 sz = 0, fr = 0;
        if (SUCCEEDED(IMFMediaType_GetUINT64(mt, &G_MF_MT_FRAME_SIZE, &sz))) {
            *out_disp_w = (uint32_t)(sz >> 32);
            *out_disp_h = (uint32_t)(sz & 0xFFFFFFFFu);
        }
        MFVideoArea area; ZeroMemory(&area, sizeof(area)); UINT32 blob_sz = 0;
        if (SUCCEEDED(IMFMediaType_GetBlob(mt, &G_MF_MT_MIN_DISPLAY_AP, (UINT8 *)&area, sizeof(area), &blob_sz)) && blob_sz == sizeof(area)) {
            if (area.Area.cx > 0 && area.Area.cy > 0) {
                *out_disp_w = (uint32_t)area.Area.cx;
                *out_disp_h = (uint32_t)area.Area.cy;
            }
        }
        if (SUCCEEDED(IMFMediaType_GetUINT64(mt, &G_MF_MT_FRAME_RATE, &fr))) {
            UINT32 num = (UINT32)(fr >> 32), den = (UINT32)(fr & 0xFFFFFFFFu);
            if (den > 0) *out_fps = (uint32_t)((num + den / 2u) / den);
        }
        IMFMediaType_Release(mt);
    }
    if (*out_disp_h == 1088u && *out_disp_w == 1920u) *out_disp_h = 1080u;
    if (*out_disp_h == 736u && *out_disp_w == 1280u) *out_disp_h = 720u;
}

static IMFSourceReader *gpu_open_nv12_reader(const wchar_t *wpath, IMFDXGIDeviceManager *dm, uint32_t *out_w, uint32_t *out_h, uint32_t *out_fps, uint64_t *out_dur_ms) {
    IMFAttributes *attr = NULL;
    if (FAILED(MFCreateAttributes(&attr, 3)) || !attr) return NULL;
    (void)IMFAttributes_SetUINT32(attr, &G_MF_RW_ENABLE_HW, 1u);
    (void)IMFAttributes_SetUnknown(attr, &G_MF_SR_D3D_MANAGER, (IUnknown *)dm);
    IMFSourceReader *sr = NULL;
    HRESULT hr = MFCreateSourceReaderFromURL(wpath, attr, &sr);
    IMFAttributes_Release(attr);
    if (FAILED(hr) || !sr) return NULL;

    IMFMediaType *want = NULL;
    if (FAILED(MFCreateMediaType(&want)) || !want) { IMFSourceReader_Release(sr); return NULL; }
    (void)IMFMediaType_SetGUID(want, &G_MF_MT_MAJOR_TYPE, &G_MFMediaType_Video);
    (void)IMFMediaType_SetGUID(want, &G_MF_MT_SUBTYPE, &G_MFVideoFormat_NV12);
    hr = IMFSourceReader_SetCurrentMediaType(sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, want);
    IMFMediaType_Release(want);
    if (FAILED(hr)) { IMFSourceReader_Release(sr); return NULL; }

    (void)IMFSourceReader_SetStreamSelection(sr, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    (void)IMFSourceReader_SetStreamSelection(sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    gpu_read_meta(sr, out_dur_ms, out_w, out_h, out_fps);
    return sr;
}

static void gpu_sleep_hns(HANDLE timer, int64_t delta_hns) {
    if (delta_hns <= 5000LL) return;
    if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -delta_hns;
        if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) {
            WaitForSingleObject(timer, 50);
            return;
        }
    }
    DWORD ms = (DWORD)(delta_hns / 10000LL);
    if (ms > 0) Sleep(ms > 20 ? 20 : ms);
}

static void gpu_clear_swapchain(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Multithread *mt, IDXGISwapChain1 *sc) {
    ID3D11Texture2D *bb = NULL;
    if (SUCCEEDED(IDXGISwapChain1_GetBuffer(sc, 0, &G_IID_ID3D11Texture2D, (void **)&bb)) && bb) {
        ID3D11RenderTargetView *rtv = NULL;
        if (SUCCEEDED(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)bb, NULL, &rtv)) && rtv) {
            const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            if (mt) ID3D11Multithread_Enter(mt);
            ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, black);
            if (mt) ID3D11Multithread_Leave(mt);
            ID3D11RenderTargetView_Release(rtv);
        }
        ID3D11Texture2D_Release(bb);
        (void)IDXGISwapChain1_Present(sc, 0, 0);
    }
}

/* =========================================================================
   Dedicated Zero-Copy Child HWND D3D11 Video Player
   ========================================================================= */

#define GPU_MAX_CLIPS 256
#define GPU_MAX_EXTRA_AUDIO 64

typedef struct {
    wchar_t path[MAX_PATH];
    uint64_t offset_ms;
    uint64_t in_ms;
    uint64_t out_ms;   /* 0 = EOF */
    uint32_t vol_pct;
    uint32_t muted;
    uint32_t fade_in_ms;
    uint32_t fade_out_ms;
    uint32_t fade_curve;
    uint32_t speed_pct;
} GpuExtraAudio;

typedef struct {
    wchar_t path[MAX_PATH];
    uint64_t in_ms, out_ms;
    uint32_t speed_pct, vol_pct, muted, turns, flip_x;
    uint32_t cx_m, cy_m, cw_m, ch_m;
    uint64_t tl_start_ms, tl_dur_ms;
    uint32_t is_still, fade_in_ms, fade_out_ms, fade_curve, track_idx, sizing;
} GpuClip;

extern float bb_ed_fade_alpha(uint64_t local_ms, uint64_t dur_ms, uint32_t fade_in_ms, uint32_t fade_out_ms, uint32_t curve);

static const wchar_t *GPU_CHILD_CLS = L"BlippyGpuVideoHost";
static CRITICAL_SECTION g_gp_cs;
static volatile LONG g_gp_inited = 0;
static volatile LONG g_gp_stop = 0;
static volatile LONG g_gp_failed = 0;
static volatile LONG g_gp_active = 0;
static volatile LONG g_gp_first_presented = 0;
static HANDLE g_gp_thread = NULL;
static HANDLE g_wake_ev = NULL;
static HANDLE g_gp_aud_thread = NULL;
static HANDLE g_gp_aud_ev = NULL;

static HWND g_gp_hwnd = NULL;
static int g_gp_visible = 0;
static int g_gp_x = 0, g_gp_y = 0, g_gp_w = 0, g_gp_h = 0;
static volatile LONG g_gp_resize_dirty = 0;
static volatile LONG g_gp_force_redraw = 0;
static volatile LONG g_gp_seek_dirty = 0;

/* Lock-free seek & state atomics (never guarded by g_gp_cs on callers). */
static volatile LONG64 g_seek_target_ms = 0;
static volatile LONG   g_seek_gen = 0;
static volatile LONG64 g_cur_pos_ms = 0;
static volatile LONG   g_playing_atom = 0;
static volatile LONG   g_fps_x10_atom = 0;
static volatile LONG   g_dropped_atom = 0;

static GpuClip g_gp_clips[GPU_MAX_CLIPS];
static uint32_t g_gp_clip_count = 0;
static GpuExtraAudio g_gp_extra[GPU_MAX_EXTRA_AUDIO];
static uint32_t g_gp_extra_count = 0;
static volatile LONG g_gp_extra_gen = 0;
static uint64_t g_gp_total_ms = 0;
static uint64_t g_gp_extra_end_ms = 0;
static LONG g_gp_applied_seek_gen = 0; /* guarded by g_gp_cs */
static int g_gp_aud_track_muted = 0;

static int g_gp_playing = 0;
static int64_t g_gp_pos_hns = 0;
static int64_t g_gp_epoch_qpc_hns = 0;
static int64_t g_gp_epoch_pos_hns = 0;

static LRESULT CALLBACK gpu_child_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        InterlockedExchange(&g_gp_force_redraw, 1);
        if (g_wake_ev) SetEvent(g_wake_ev);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void gp_ensure_init(void) {
    if (InterlockedCompareExchange(&g_gp_inited, 1, 0) == 0) {
        InitializeCriticalSection(&g_gp_cs);
        g_wake_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
        g_gp_aud_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
        WNDCLASSEXW wc; ZeroMemory(&wc, sizeof(wc));
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = gpu_child_wndproc;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.lpszClassName = GPU_CHILD_CLS;
        wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
        RegisterClassExW(&wc);
        InterlockedExchange(&g_gp_inited, 2);
    }
    while (InterlockedCompareExchange(&g_gp_inited, 2, 2) != 2) Sleep(0);
}

static int gp_find_clip_at(uint64_t tl_ms, uint64_t *out_src_ms, GpuClip *out_clip) {
    if (g_gp_clip_count == 0) return -1;
    int best = -1;
    uint32_t best_trk = 0;
    for (uint32_t i = 0; i < g_gp_clip_count; i++) {
        GpuClip *c = &g_gp_clips[i];
        if (tl_ms >= c->tl_start_ms && tl_ms < c->tl_start_ms + c->tl_dur_ms) {
            if (best < 0 || c->track_idx >= best_trk) {
                best = (int)i;
                best_trk = c->track_idx;
            }
        }
    }
    if (best < 0) return -1;
    GpuClip *c = &g_gp_clips[best];
    uint64_t local = tl_ms - c->tl_start_ms;
    uint64_t st;
    if (c->is_still) {
        st = c->in_ms;
    } else {
        uint64_t sp = c->speed_pct >= 25u ? c->speed_pct : 100u;
        st = c->in_ms + (local * sp) / 100u;
        if (st > c->out_ms) st = c->out_ms;
    }
    if (out_src_ms) *out_src_ms = st;
    if (out_clip) *out_clip = *c;
    return best;
}

static int gp_apply_pending_seek_locked(void) {
    LONG gen = InterlockedCompareExchange(&g_seek_gen, 0, 0);
    if (gen == g_gp_applied_seek_gen) return 0;
    LONG64 t_ms = InterlockedCompareExchange64(&g_seek_target_ms, 0, 0);
    if (t_ms < 0) t_ms = 0;
    uint64_t pos_ms = (uint64_t)t_ms;
    uint64_t eff_tot_ms = g_gp_extra_end_ms > g_gp_total_ms ? g_gp_extra_end_ms : g_gp_total_ms;
    if (eff_tot_ms > 0 && pos_ms > eff_tot_ms) pos_ms = eff_tot_ms;
    int64_t hns = (int64_t)pos_ms * 10000LL;
    g_gp_pos_hns = hns;
    g_gp_epoch_pos_hns = hns;
    g_gp_epoch_qpc_hns = gpu_qpc_now_hns();
    g_gp_applied_seek_gen = gen;
    if (InterlockedCompareExchange(&g_seek_gen, 0, 0) == gen) {
        InterlockedExchange64(&g_cur_pos_ms, (LONG64)pos_ms);
    }
    return 1;
}

static int64_t gp_current_pos_hns_locked(void) {
    int64_t p;
    if (!g_gp_playing) {
        p = g_gp_pos_hns;
    } else {
        int64_t elapsed = gpu_qpc_now_hns() - g_gp_epoch_qpc_hns;
        if (elapsed < 0) elapsed = 0;
        p = g_gp_epoch_pos_hns + elapsed;
        uint64_t eff_tot_ms = g_gp_extra_end_ms > g_gp_total_ms ? g_gp_extra_end_ms : g_gp_total_ms;
        int64_t tot = (int64_t)eff_tot_ms * 10000LL;
        if (tot > 0 && p >= tot) {
            p = tot;
            g_gp_pos_hns = tot;
            g_gp_playing = 0;
            InterlockedExchange(&g_playing_atom, 0);
        } else {
            g_gp_pos_hns = p;
        }
    }
    if (InterlockedCompareExchange(&g_gp_seek_dirty, 0, 0) == 0 &&
        InterlockedCompareExchange(&g_seek_gen, 0, 0) == g_gp_applied_seek_gen) {
        InterlockedExchange64(&g_cur_pos_ms, (LONG64)(p / 10000LL));
    }
    return p;
}

/* Companion WASAPI shared-mode PCM audio thread:
   - True 0% CPU when paused (INFINITE wait on g_gp_aud_ev).
   - 250 ms buffer + 32768-frame FIFO (zero truncated AAC packets).
   - Detects silent clips once per file (zero 20 ms retry storm).
   - Re-seeks on clip index change (handles jump cuts within same file).
   - 4 ms anti-pop linear micro-fade-in after seek/unpause/cut. */
static int ed_open_default_audio_out(
    IMMDeviceEnumerator *en,
    IMMDevice **out_dev, IAudioClient **out_ac, IAudioRenderClient **out_rc,
    UINT32 *out_buf_frames, wchar_t *out_ep_id, size_t ep_cap
) {
    *out_dev = NULL; *out_ac = NULL; *out_rc = NULL; *out_buf_frames = 0;
    if (out_ep_id && ep_cap > 0) out_ep_id[0] = 0;
    if (!en) return -1;
    IMMDevice *dev = NULL;
    IAudioClient *ac = NULL;
    IAudioRenderClient *rc = NULL;
    UINT32 buf_frames = 0;
    WAVEFORMATEX wfx; ZeroMemory(&wfx, sizeof(wfx));
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 2; wfx.nSamplesPerSec = 48000;
    wfx.wBitsPerSample = 16; wfx.nBlockAlign = 4; wfx.nAvgBytesPerSec = 192000;
    if (FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev)) || !dev) return -2;
    LPWSTR wid = NULL;
    if (out_ep_id && ep_cap > 0 && SUCCEEDED(IMMDevice_GetId(dev, &wid)) && wid) {
        wcsncpy(out_ep_id, wid, ep_cap - 1); out_ep_id[ep_cap - 1] = 0;
        CoTaskMemFree(wid);
    }
    if (SUCCEEDED(IMMDevice_Activate(dev, &G_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac)) && ac) {
        REFERENCE_TIME dur = 2500000; /* 250 ms */
        if (SUCCEEDED(IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, dur, 0, &wfx, NULL))) {
            (void)IAudioClient_GetBufferSize(ac, &buf_frames);
            (void)IAudioClient_GetService(ac, &G_IID_IAudioRenderClient, (void **)&rc);
        }
    }
    if (!rc || buf_frames == 0) {
        if (rc) IAudioRenderClient_Release(rc);
        if (ac) IAudioClient_Release(ac);
        IMMDevice_Release(dev);
        if (out_ep_id && ep_cap > 0) out_ep_id[0] = 0;
        return -3;
    }
    *out_dev = dev; *out_ac = ac; *out_rc = rc; *out_buf_frames = buf_frames;
    return 0;
}

static int ed_check_reopen_audio_out(
    IMMDeviceEnumerator *en,
    IMMDevice **p_dev, IAudioClient **p_ac, IAudioRenderClient **p_rc,
    UINT32 *p_buf_frames, int *p_ac_running, UINT32 *p_fade_pos,
    wchar_t *cur_ep_id, size_t ep_cap, int force_reopen
) {
    if (!en) return 0;
    wchar_t new_id[256] = { 0 };
    IMMDevice *probe = NULL;
    if (FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &probe)) || !probe) return 0;
    LPWSTR wid = NULL;
    if (SUCCEEDED(IMMDevice_GetId(probe, &wid)) && wid) {
        wcsncpy(new_id, wid, 255); new_id[255] = 0;
        CoTaskMemFree(wid);
    }
    IMMDevice_Release(probe);
    if (!force_reopen && cur_ep_id[0] != 0 && new_id[0] != 0 && _wcsicmp(cur_ep_id, new_id) == 0) {
        return 0;
    }
    if (*p_ac && *p_ac_running) { (void)IAudioClient_Stop(*p_ac); }
    if (*p_rc) { IAudioRenderClient_Release(*p_rc); *p_rc = NULL; }
    if (*p_ac) { IAudioClient_Release(*p_ac); *p_ac = NULL; }
    if (*p_dev) { IMMDevice_Release(*p_dev); *p_dev = NULL; }
    *p_buf_frames = 0; *p_ac_running = 0; *p_fade_pos = 0; cur_ep_id[0] = 0;
    return ed_open_default_audio_out(en, p_dev, p_ac, p_rc, p_buf_frames, cur_ep_id, ep_cap) == 0 ? 1 : -1;
}

static DWORD WINAPI ed_audio_player_thread(LPVOID param) {
    (void)param;
    (void)CoInitializeEx(NULL, COINIT_MULTITHREADED);
    (void)MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);

    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IAudioClient *ac = NULL;
    IAudioRenderClient *rc = NULL;
    UINT32 buf_frames = 0;
    wchar_t cur_ep_id[256] = { 0 };
    int64_t next_ep_check_hns = 0;

    if (SUCCEEDED(CoCreateInstance(&G_CLSID_MMDeviceEnum, NULL, CLSCTX_ALL, &G_IID_IMMDeviceEnumerator, (void **)&en)) && en) {
        (void)ed_open_default_audio_out(en, &dev, &ac, &rc, &buf_frames, cur_ep_id, 256);
    }
    if (!rc || buf_frames == 0) goto aud_exit;

    int ac_running = 0;
    int prev_aud_playing = 0;
    HANDLE atimer = CreateWaitableTimerExW(NULL, NULL, 0x00000002, TIMER_ALL_ACCESS);
    if (!atimer) atimer = CreateWaitableTimerW(NULL, FALSE, NULL);

    enum { PEND_CAP = 32768, FADE_FRAMES = 192 }; /* 192 frames @ 48 kHz = 4 ms anti-pop ramp */
    int16_t *pend = (int16_t *)malloc((size_t)PEND_CAP * 2u * sizeof(int16_t));
    UINT32 pend_head = 0, pend_count = 0;
    if (!pend) { if (atimer) CloseHandle(atimer); goto aud_exit; }

    IMFSourceReader *asr = NULL;
    wchar_t cur_path[MAX_PATH] = { 0 };
    wchar_t no_audio_path[MAX_PATH] = { 0 };
    LONG last_seek_gen = -1;
    LONG last_extra_gen = -1;
    int last_ci = -1;
    int64_t seek_target_hns = 0;
    int skipping_preroll = 0;
    int eos = 0;
    UINT32 fade_pos = 0;

    typedef struct {
        IMFSourceReader *sr;
        wchar_t path[MAX_PATH];
        int16_t *pend;
        UINT32 head, count;
        int eos, skipping;
        int64_t seek_hns;
    } LiveEx;
    LiveEx lex[GPU_MAX_EXTRA_AUDIO];
    ZeroMemory(lex, sizeof(lex));
    enum { EX_PEND_CAP = 16384 };

    while (InterlockedCompareExchange(&g_gp_stop, 0, 0) == 0) {
        int playing = 0, track_muted = 0;
        uint32_t vol_pct = 100;
        GpuClip clip; ZeroMemory(&clip, sizeof(clip));
        GpuExtraAudio ex_snap[GPU_MAX_EXTRA_AUDIO];
        uint32_t ex_cnt = 0;
        LONG ex_gen = 0;
        uint64_t src_ms = 0;
        int64_t pos_hns = 0;
        LONG seek_gen = 0;

        EnterCriticalSection(&g_gp_cs);
        gp_apply_pending_seek_locked();
        pos_hns = gp_current_pos_hns_locked();
        playing = g_gp_playing;
        track_muted = g_gp_aud_track_muted;
        seek_gen = InterlockedCompareExchange(&g_seek_gen, 0, 0);
        ex_gen = InterlockedCompareExchange(&g_gp_extra_gen, 0, 0);
        ex_cnt = g_gp_extra_count;
        if (ex_cnt > 0) memcpy(ex_snap, g_gp_extra, sizeof(ex_snap));
        int ci = gp_find_clip_at((uint64_t)(pos_hns / 10000LL), &src_ms, &clip);
        LeaveCriticalSection(&g_gp_cs);

        uint64_t tl_ms_now = (uint64_t)(pos_hns / 10000LL);
        int has_primary = (ci >= 0 && !clip.muted && !track_muted && clip.speed_pct == 100u);
        int has_any_extra = 0;
        for (uint32_t e = 0; e < ex_cnt; e++) {
            if (!ex_snap[e].muted && ex_snap[e].vol_pct > 0u && ex_snap[e].path[0] != 0 &&
                (ex_snap[e].speed_pct == 0u || ex_snap[e].speed_pct == 100u)) {
                has_any_extra = 1; break;
            }
        }

        if (!playing || (!has_primary && !has_any_extra)) {
            if (ac_running) {
                (void)IAudioClient_Stop(ac);
                (void)IAudioClient_Reset(ac);
                ac_running = 0;
            }
            prev_aud_playing = 0;
            pend_head = 0; pend_count = 0; eos = 0; last_seek_gen = -1; last_ci = -1; fade_pos = 0;
            for (uint32_t e = 0; e < GPU_MAX_EXTRA_AUDIO; e++) { lex[e].head = 0; lex[e].count = 0; lex[e].eos = 0; }
            /* True 0% CPU when paused! */
            if (!playing) WaitForSingleObject(g_gp_aud_ev, INFINITE);
            else gpu_sleep_hns(atimer, 160000LL);
            continue;
        }
        {
            int64_t now_ep = gpu_qpc_now_hns();
            if (!prev_aud_playing || !rc || now_ep >= next_ep_check_hns) {
                next_ep_check_hns = now_ep + 2500000LL; /* 250 ms */
                int rrc = ed_check_reopen_audio_out(en, &dev, &ac, &rc, &buf_frames, &ac_running, &fade_pos, cur_ep_id, 256, !rc);
                if (rrc < 0 || !rc || buf_frames == 0) {
                    gpu_sleep_hns(atimer, 2500000LL);
                    continue;
                }
            }
            prev_aud_playing = 1;
        }
        int need_primary_reader = has_primary && !(no_audio_path[0] != 0 && _wcsicmp(no_audio_path, clip.path) == 0);
        if (!need_primary_reader && !has_any_extra) {
            if (ac_running) { (void)IAudioClient_Stop(ac); (void)IAudioClient_Reset(ac); ac_running = 0; }
            gpu_sleep_hns(atimer, 200000LL);
            continue;
        }

        int did_seek = (last_seek_gen != seek_gen);
        int extra_changed = (last_extra_gen != ex_gen);
        if (extra_changed || did_seek) {
            for (uint32_t e = 0; e < GPU_MAX_EXTRA_AUDIO; e++) {
                int active = (e < ex_cnt && !ex_snap[e].muted && ex_snap[e].vol_pct > 0u && ex_snap[e].path[0] != 0 &&
                    (ex_snap[e].speed_pct == 0u || ex_snap[e].speed_pct == 100u));
                if (!active || (lex[e].sr && _wcsicmp(lex[e].path, ex_snap[e].path) != 0)) {
                    if (lex[e].sr) { IMFSourceReader_Release(lex[e].sr); lex[e].sr = NULL; }
                    lex[e].path[0] = 0; lex[e].head = 0; lex[e].count = 0; lex[e].eos = 0;
                }
                if (active && !lex[e].sr) {
                    IMFSourceReader *esr = NULL;
                    if (SUCCEEDED(MFCreateSourceReaderFromURL(ex_snap[e].path, NULL, &esr)) && esr) {
                        IMFMediaType *want = NULL; MFCreateMediaType(&want);
                        IMFMediaType_SetGUID(want, &G_MF_MT_MAJOR_TYPE, &G_MFMediaType_Audio);
                        IMFMediaType_SetGUID(want, &G_MF_MT_SUBTYPE, &G_MFAudioFormat_PCM);
                        IMFMediaType_SetUINT32(want, &G_MF_MT_AUDIO_NCHAN, 2u);
                        IMFMediaType_SetUINT32(want, &G_MF_MT_AUDIO_SRATE, 48000u);
                        IMFMediaType_SetUINT32(want, &G_MF_MT_AUDIO_BPS, 16u);
                        IMFMediaType_SetUINT32(want, &G_MF_MT_AUDIO_BLOCKALG, 4u);
                        IMFMediaType_SetUINT32(want, &G_MF_MT_AUDIO_AVG_BPS, 192000u);
                        if (SUCCEEDED(IMFSourceReader_SetCurrentMediaType(esr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, want))) {
                            (void)IMFSourceReader_SetStreamSelection(esr, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
                            (void)IMFSourceReader_SetStreamSelection(esr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
                            if (!lex[e].pend) lex[e].pend = (int16_t *)malloc((size_t)EX_PEND_CAP * 2u * sizeof(int16_t));
                            if (lex[e].pend) {
                                lex[e].sr = esr;
                                _snwprintf(lex[e].path, MAX_PATH, L"%ls", ex_snap[e].path);
                                esr = NULL;
                            }
                        }
                        IMFMediaType_Release(want);
                        if (esr) IMFSourceReader_Release(esr);
                    }
                }
                if (active && lex[e].sr && (did_seek || extra_changed)) {
                    uint64_t rel_ms = (tl_ms_now > ex_snap[e].offset_ms) ? (tl_ms_now - ex_snap[e].offset_ms) : 0;
                    lex[e].seek_hns = (int64_t)(ex_snap[e].in_ms + rel_ms) * 10000LL;
                    (void)IMFSourceReader_Flush(lex[e].sr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM);
                    PROPVARIANT epos; PropVariantInit(&epos); epos.vt = VT_I8; epos.hVal.QuadPart = lex[e].seek_hns;
                    (void)IMFSourceReader_SetCurrentPosition(lex[e].sr, &GUID_NULL, &epos);
                    PropVariantClear(&epos);
                    lex[e].head = 0; lex[e].count = 0; lex[e].eos = 0; lex[e].skipping = 1;
                }
            }
            last_extra_gen = ex_gen;
        }

        if (need_primary_reader) {
            vol_pct = clip.vol_pct;
            if (!asr || _wcsicmp(cur_path, clip.path) != 0) {
                if (asr) { IMFSourceReader_Release(asr); asr = NULL; }
                HRESULT hr = MFCreateSourceReaderFromURL(clip.path, NULL, &asr);
                if (SUCCEEDED(hr) && asr) {
                    IMFMediaType *want = NULL; MFCreateMediaType(&want);
                    IMFMediaType_SetGUID(want, &G_MF_MT_MAJOR_TYPE, &G_MFMediaType_Audio);
                    IMFMediaType_SetGUID(want, &G_MF_MT_SUBTYPE, &G_MFAudioFormat_PCM);
                    IMFMediaType_SetUINT32(want, &G_MF_MT_AUDIO_NCHAN, 2u);
                    IMFMediaType_SetUINT32(want, &G_MF_MT_AUDIO_SRATE, 48000u);
                    IMFMediaType_SetUINT32(want, &G_MF_MT_AUDIO_BPS, 16u);
                    IMFMediaType_SetUINT32(want, &G_MF_MT_AUDIO_BLOCKALG, 4u);
                    IMFMediaType_SetUINT32(want, &G_MF_MT_AUDIO_AVG_BPS, 192000u);
                    if (FAILED(IMFSourceReader_SetCurrentMediaType(asr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, want))) {
                        IMFSourceReader_Release(asr); asr = NULL;
                        _snwprintf(no_audio_path, MAX_PATH, L"%ls", clip.path);
                    } else {
                        (void)IMFSourceReader_SetStreamSelection(asr, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
                        (void)IMFSourceReader_SetStreamSelection(asr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
                        _snwprintf(cur_path, MAX_PATH, L"%ls", clip.path);
                        no_audio_path[0] = 0;
                        last_seek_gen = -1;
                    }
                    IMFMediaType_Release(want);
                } else {
                    _snwprintf(no_audio_path, MAX_PATH, L"%ls", clip.path);
                }
            }
            if (asr && (last_seek_gen != seek_gen || last_ci != ci)) {
                seek_target_hns = (int64_t)src_ms * 10000LL;
                (void)IMFSourceReader_Flush(asr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM);
                PROPVARIANT pos; PropVariantInit(&pos);
                pos.vt = VT_I8; pos.hVal.QuadPart = seek_target_hns;
                (void)IMFSourceReader_SetCurrentPosition(asr, &GUID_NULL, &pos);
                PropVariantClear(&pos);
                if (ac_running) { (void)IAudioClient_Stop(ac); (void)IAudioClient_Reset(ac); ac_running = 0; }
                pend_head = 0; pend_count = 0; eos = 0; skipping_preroll = 1; fade_pos = 0;
                last_seek_gen = seek_gen;
                last_ci = ci;
            }
        } else {
            pend_head = 0; pend_count = 0;
            if (did_seek) {
                if (ac_running) { (void)IAudioClient_Stop(ac); (void)IAudioClient_Reset(ac); ac_running = 0; }
                fade_pos = 0; last_seek_gen = seek_gen;
            }
        }

        if (need_primary_reader && asr) {
            while (!eos && pend_count < 8192u) {
                IMFSample *samp = NULL; DWORD flags = 0; LONGLONG ts = 0;
                HRESULT hr = IMFSourceReader_ReadSample(asr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, NULL, &flags, &ts, &samp);
                if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                    if (samp) IMFSample_Release(samp);
                    eos = 1; break;
                }
                if (!samp) break;
                IMFMediaBuffer *mb = NULL;
                if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(samp, &mb)) && mb) {
                    BYTE *data = NULL; DWORD cl = 0, ml = 0;
                    if (SUCCEEDED(IMFMediaBuffer_Lock(mb, &data, &ml, &cl)) && data && cl >= 4) {
                        UINT32 frames = cl / 4u;
                        UINT32 skip = 0;
                        if (skipping_preroll) {
                            int64_t pkt_dur_hns = ((int64_t)frames * 10000000LL) / 48000LL;
                            if (ts + pkt_dur_hns <= seek_target_hns) {
                                IMFMediaBuffer_Unlock(mb); IMFMediaBuffer_Release(mb); IMFSample_Release(samp);
                                continue;
                            }
                            if (ts < seek_target_hns) {
                                skip = (UINT32)(((seek_target_hns - ts) * 48000LL) / 10000000LL);
                                if (skip > frames) skip = frames;
                            }
                            skipping_preroll = 0;
                        }
                        const int16_t *sp = (const int16_t *)(const void *)data + (size_t)skip * 2u;
                        UINT32 keep = frames - skip;
                        if (keep > (UINT32)(PEND_CAP - pend_count)) keep = (UINT32)(PEND_CAP - pend_count);
                        UINT32 tail = (pend_head + pend_count) % (UINT32)PEND_CAP;
                        UINT32 first = (UINT32)PEND_CAP - tail;
                        if (first > keep) first = keep;
                        memcpy(pend + (size_t)tail * 2u, sp, (size_t)first * 4u);
                        if (keep > first) memcpy(pend, sp + (size_t)first * 2u, (size_t)(keep - first) * 4u);
                        pend_count += keep;
                        IMFMediaBuffer_Unlock(mb);
                    }
                    IMFMediaBuffer_Release(mb);
                }
                IMFSample_Release(samp);
            }
        }

        /* Fill active independent audio pieces (Audio 1..4) when playhead is inside [start_ms, end_ms)! */
        UINT32 any_extra_ready = 0;
        for (uint32_t e = 0; e < ex_cnt; e++) {
            if (!lex[e].sr || !lex[e].pend || ex_snap[e].muted || ex_snap[e].vol_pct == 0u) continue;
            if (tl_ms_now < ex_snap[e].offset_ms) continue;
            if (ex_snap[e].out_ms > ex_snap[e].in_ms && tl_ms_now >= ex_snap[e].offset_ms + (ex_snap[e].out_ms - ex_snap[e].in_ms)) continue;
            int64_t ex_end_hns = (ex_snap[e].out_ms > ex_snap[e].in_ms) ? (int64_t)ex_snap[e].out_ms * 10000LL : 0;
            while (!lex[e].eos && lex[e].count < 4096u) {
                IMFSample *es = NULL; DWORD ef = 0; LONGLONG ets = 0;
                HRESULT ehr = IMFSourceReader_ReadSample(lex[e].sr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, NULL, &ef, &ets, &es);
                if (FAILED(ehr) || (ef & MF_SOURCE_READERF_ENDOFSTREAM)) {
                    if (es) IMFSample_Release(es);
                    lex[e].eos = 1; break;
                }
                if (!es) break;
                if (ex_end_hns > 0 && ets >= ex_end_hns) {
                    IMFSample_Release(es); lex[e].eos = 1; break;
                }
                IMFMediaBuffer *emb = NULL;
                if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(es, &emb)) && emb) {
                    BYTE *edata = NULL; DWORD ecl = 0, eml = 0;
                    if (SUCCEEDED(IMFMediaBuffer_Lock(emb, &edata, &eml, &ecl)) && edata && ecl >= 4) {
                        UINT32 efrm = ecl / 4u, eskip = 0;
                        if (lex[e].skipping) {
                            int64_t pd = ((int64_t)efrm * 10000000LL) / 48000LL;
                            if (ets + pd <= lex[e].seek_hns) {
                                IMFMediaBuffer_Unlock(emb); IMFMediaBuffer_Release(emb); IMFSample_Release(es);
                                continue;
                            }
                            if (ets < lex[e].seek_hns) {
                                eskip = (UINT32)(((lex[e].seek_hns - ets) * 48000LL) / 10000000LL);
                                if (eskip > efrm) eskip = efrm;
                            }
                            lex[e].skipping = 0;
                        }
                        const int16_t *esp = (const int16_t *)(const void *)edata + (size_t)eskip * 2u;
                        UINT32 ekeep = efrm - eskip;
                        if (ekeep > (UINT32)EX_PEND_CAP - lex[e].count) ekeep = (UINT32)EX_PEND_CAP - lex[e].count;
                        UINT32 etail = (lex[e].head + lex[e].count) % (UINT32)EX_PEND_CAP;
                        UINT32 efirst = (UINT32)EX_PEND_CAP - etail;
                        if (efirst > ekeep) efirst = ekeep;
                        memcpy(lex[e].pend + (size_t)etail * 2u, esp, (size_t)efirst * 4u);
                        if (ekeep > efirst) memcpy(lex[e].pend, esp + (size_t)efirst * 2u, (size_t)(ekeep - efirst) * 4u);
                        lex[e].count += ekeep;
                        IMFMediaBuffer_Unlock(emb);
                    }
                    IMFMediaBuffer_Release(emb);
                }
                IMFSample_Release(es);
            }
            if (lex[e].count > any_extra_ready) any_extra_ready = lex[e].count;
        }

        if (!ac_running && (pend_count > 0 || any_extra_ready > 0)) {
            (void)IAudioClient_Start(ac);
            ac_running = 1;
        }
        if (ac_running) {
            UINT32 pad = 0;
            HRESULT hr_pad = IAudioClient_GetCurrentPadding(ac, &pad);
            if (hr_pad == (HRESULT)0x88890004L /* AUDCLNT_E_DEVICE_INVALIDATED */) {
                (void)ed_check_reopen_audio_out(en, &dev, &ac, &rc, &buf_frames, &ac_running, &fade_pos, cur_ep_id, 256, 1);
                next_ep_check_hns = gpu_qpc_now_hns() + 2500000LL;
            } else if (SUCCEEDED(hr_pad)) {
                UINT32 free_f = buf_frames > pad ? (buf_frames - pad) : 0;
                UINT32 target_fill = 4800u; /* 100 ms */
                UINT32 want_write = pad < target_fill ? (target_fill - pad) : 0;
                if (want_write > free_f) want_write = free_f;
                UINT32 avail_mix = pend_count > any_extra_ready ? pend_count : any_extra_ready;
                if (want_write > avail_mix) want_write = avail_mix;
                if (want_write > 0) {
                    BYTE *out = NULL;
                    if (SUCCEEDED(IAudioRenderClient_GetBuffer(rc, want_write, &out)) && out) {
                        int16_t *dp = (int16_t *)(void *)out;
                        for (UINT32 f = 0; f < want_write; f++) {
                            int32_t l = 0, r = 0;
                            if (f < pend_count) {
                                UINT32 idx = (pend_head + f) % (UINT32)PEND_CAP;
                                l = ((int32_t)pend[(size_t)idx * 2u + 0] * (int32_t)vol_pct) / 100;
                                r = ((int32_t)pend[(size_t)idx * 2u + 1] * (int32_t)vol_pct) / 100;
                            }
                            for (uint32_t e = 0; e < ex_cnt; e++) {
                                int in_ex = (lex[e].sr && lex[e].pend && !ex_snap[e].muted && tl_ms_now >= ex_snap[e].offset_ms &&
                                    (ex_snap[e].out_ms <= ex_snap[e].in_ms || tl_ms_now < ex_snap[e].offset_ms + (ex_snap[e].out_ms - ex_snap[e].in_ms)));
                                if (in_ex && f < lex[e].count) {
                                    UINT32 eidx = (lex[e].head + f) % (UINT32)EX_PEND_CAP;
                                    int32_t eff_vol = (int32_t)ex_snap[e].vol_pct;
                                    if ((ex_snap[e].fade_in_ms > 0u || ex_snap[e].fade_out_ms > 0u) && ex_snap[e].out_ms > ex_snap[e].in_ms) {
                                        uint64_t f_ms = tl_ms_now + ((uint64_t)f * 1000u) / 48000u;
                                        uint64_t loc_ms = (f_ms > ex_snap[e].offset_ms) ? (f_ms - ex_snap[e].offset_ms) : 0u;
                                        uint64_t dur_ms = ex_snap[e].out_ms - ex_snap[e].in_ms;
                                        float fg = bb_ed_fade_alpha(loc_ms, dur_ms, ex_snap[e].fade_in_ms, ex_snap[e].fade_out_ms, ex_snap[e].fade_curve);
                                        eff_vol = (int32_t)((float)eff_vol * fg + 0.5f);
                                    }
                                    l += ((int32_t)lex[e].pend[(size_t)eidx * 2u + 0] * eff_vol) / 100;
                                    r += ((int32_t)lex[e].pend[(size_t)eidx * 2u + 1] * eff_vol) / 100;
                                }
                            }
                            if (fade_pos < FADE_FRAMES) {
                                l = (l * (int32_t)fade_pos) / FADE_FRAMES;
                                r = (r * (int32_t)fade_pos) / FADE_FRAMES;
                                fade_pos++;
                            }
                            if (l > 32767) l = 32767; if (l < -32768) l = -32768;
                            if (r > 32767) r = 32767; if (r < -32768) r = -32768;
                            dp[(size_t)f * 2u + 0] = (int16_t)l;
                            dp[(size_t)f * 2u + 1] = (int16_t)r;
                        }
                        UINT32 adv_p = want_write < pend_count ? want_write : pend_count;
                        pend_head = (pend_head + adv_p) % (UINT32)PEND_CAP;
                        pend_count -= adv_p;
                        for (uint32_t e = 0; e < ex_cnt; e++) {
                            int in_ex = (lex[e].sr && lex[e].pend && !ex_snap[e].muted && tl_ms_now >= ex_snap[e].offset_ms &&
                                (ex_snap[e].out_ms <= ex_snap[e].in_ms || tl_ms_now < ex_snap[e].offset_ms + (ex_snap[e].out_ms - ex_snap[e].in_ms)));
                            if (in_ex) {
                                UINT32 adv_e = want_write < lex[e].count ? want_write : lex[e].count;
                                lex[e].head = (lex[e].head + adv_e) % (UINT32)EX_PEND_CAP;
                                lex[e].count -= adv_e;
                            }
                        }
                        (void)IAudioRenderClient_ReleaseBuffer(rc, want_write, 0);
                    }
                }
            }
        }
        gpu_sleep_hns(atimer, 80000LL);
    }

    for (uint32_t e = 0; e < GPU_MAX_EXTRA_AUDIO; e++) {
        if (lex[e].sr) IMFSourceReader_Release(lex[e].sr);
        free(lex[e].pend);
    }
    free(pend);
    if (atimer) CloseHandle(atimer);
    if (asr) IMFSourceReader_Release(asr);
    if (ac_running) (void)IAudioClient_Stop(ac);
aud_exit:
    if (rc) IAudioRenderClient_Release(rc);
    if (ac) IAudioClient_Release(ac);
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    MFShutdown();
    CoUninitialize();
    return 0;
}

static void gp_calc_sizing_rects(
    uint32_t disp_w, uint32_t disp_h,
    uint32_t cx_m, uint32_t cy_m, uint32_t cw_m, uint32_t ch_m,
    uint32_t turns, uint32_t out_w, uint32_t out_h, uint32_t sizing,
    RECT *out_src, RECT *out_dst
) {
    if (cx_m > 900u) cx_m = 0u;
    if (cy_m > 900u) cy_m = 0u;
    if (cw_m < 50u || cx_m + cw_m > 1000u) cw_m = 1000u - cx_m;
    if (ch_m < 50u || cy_m + ch_m > 1000u) ch_m = 1000u - cy_m;
    RECT sr = {
        (LONG)(((uint64_t)disp_w * cx_m) / 1000u), (LONG)(((uint64_t)disp_h * cy_m) / 1000u),
        (LONG)(((uint64_t)disp_w * (cx_m + cw_m)) / 1000u), (LONG)(((uint64_t)disp_h * (cy_m + ch_m)) / 1000u)
    };
    if (sr.right > (LONG)disp_w) sr.right = (LONG)disp_w;
    if (sr.bottom > (LONG)disp_h) sr.bottom = (LONG)disp_h;
    if (sr.right <= sr.left + 1) { sr.left = 0; sr.right = (LONG)disp_w; }
    if (sr.bottom <= sr.top + 1) { sr.top = 0; sr.bottom = (LONG)disp_h; }

    uint32_t t = turns & 3u;
    uint32_t efw = (uint32_t)(sr.right - sr.left);
    uint32_t efh = (uint32_t)(sr.bottom - sr.top);
    uint32_t oaw = (t & 1u) ? efh : efw;
    uint32_t oah = (t & 1u) ? efw : efh;
    if (oaw < 2u) oaw = 2u;
    if (oah < 2u) oah = 2u;

    RECT dr = { 0, 0, (LONG)out_w, (LONG)out_h };
    if (sizing == 1u) {
        /* Fill: center-crop source rect to match destination aspect ratio. */
        double src_ar = (double)oaw / (double)oah;
        double dst_ar = (double)out_w / (double)(out_h ? out_h : 1u);
        if (src_ar > dst_ar) {
            LONG keep = (LONG)((double)oah * dst_ar + 0.5);
            if (keep < 2) keep = 2;
            if (t & 1u) {
                LONG d = (sr.bottom - sr.top - keep) / 2;
                if (d > 0) { sr.top += d; sr.bottom = sr.top + keep; }
            } else {
                LONG d = (sr.right - sr.left - keep) / 2;
                if (d > 0) { sr.left += d; sr.right = sr.left + keep; }
            }
        } else if (src_ar < dst_ar) {
            LONG keep = (LONG)((double)oaw / dst_ar + 0.5);
            if (keep < 2) keep = 2;
            if (t & 1u) {
                LONG d = (sr.right - sr.left - keep) / 2;
                if (d > 0) { sr.left += d; sr.right = sr.left + keep; }
            } else {
                LONG d = (sr.bottom - sr.top - keep) / 2;
                if (d > 0) { sr.top += d; sr.bottom = sr.top + keep; }
            }
        }
    } else if (sizing == 0u) {
        /* Fit: preserve aspect ratio with black bars (even dimensions for NV12). */
        double sx = (double)out_w / (double)oaw;
        double sy = (double)out_h / (double)oah;
        double s = sx < sy ? sx : sy;
        LONG dw = ((LONG)(oaw * s) + 1) & ~1;
        LONG dh = ((LONG)(oah * s) + 1) & ~1;
        if (dw < 2) dw = 2; if (dh < 2) dh = 2;
        if (dw > (LONG)out_w) dw = (LONG)out_w;
        if (dh > (LONG)out_h) dh = (LONG)out_h;
        dr.left = ((LONG)out_w - dw) / 2;
        dr.top = ((LONG)out_h - dh) / 2;
        dr.right = dr.left + dw;
        dr.bottom = dr.top + dh;
    }
    *out_src = sr;
    *out_dst = dr;
}

static HRESULT gp_present_sample(
    ID3D11DeviceContext *ctx, ID3D11Texture2D *copy_dst,
    ID3D11VideoDevice *vdev, ID3D11VideoContext *vctx, ID3D11Multithread *mt,
    IDXGISwapChain1 *sc,
    ID3D11VideoProcessorEnumerator **p_vpe, ID3D11VideoProcessor **p_vp,
    uint32_t *p_in_w, uint32_t *p_in_h, uint32_t *p_out_w, uint32_t *p_out_h,
    ID3D11Texture2D *in_tex, UINT in_sub,
    uint32_t coded_w, uint32_t coded_h, uint32_t disp_w, uint32_t disp_h,
    uint32_t sw_w, uint32_t sw_h,
    uint32_t turns, uint32_t flip_x,
    uint32_t cx_m, uint32_t cy_m, uint32_t cw_m, uint32_t ch_m, uint32_t sizing, float alpha
) {
    if (!in_tex || sw_w < 2 || sw_h < 2 || disp_w < 2 || disp_h < 2) return E_INVALIDARG;
    if (!*p_vp || *p_in_w != coded_w || *p_in_h != coded_h || sw_w > *p_out_w || sw_h > *p_out_h) {
        if (*p_vp) { ID3D11VideoProcessor_Release(*p_vp); *p_vp = NULL; }
        if (*p_vpe) { ID3D11VideoProcessorEnumerator_Release(*p_vpe); *p_vpe = NULL; }
        uint32_t cap_w = sw_w > *p_out_w ? sw_w : *p_out_w;
        uint32_t cap_h = sw_h > *p_out_h ? sw_h : *p_out_h;
        if (cap_w < 1920u) cap_w = 1920u;
        if (cap_h < 1080u) cap_h = 1080u;
        int mon_w = GetSystemMetrics(SM_CXSCREEN);
        int mon_h = GetSystemMetrics(SM_CYSCREEN);
        if (mon_w > 0 && (uint32_t)mon_w > cap_w) cap_w = (uint32_t)mon_w;
        if (mon_h > 0 && (uint32_t)mon_h > cap_h) cap_h = (uint32_t)mon_h;
        cap_w = (cap_w + 1u) & ~1u;
        cap_h = (cap_h + 1u) & ~1u;
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd; ZeroMemory(&cd, sizeof(cd));
        cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cd.InputWidth = coded_w; cd.InputHeight = coded_h;
        cd.OutputWidth = cap_w; cd.OutputHeight = cap_h;
        cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        HRESULT hr = ID3D11VideoDevice_CreateVideoProcessorEnumerator(vdev, &cd, p_vpe);
        if (FAILED(hr) || !*p_vpe) return hr;
        hr = ID3D11VideoDevice_CreateVideoProcessor(vdev, *p_vpe, 0, p_vp);
        if (FAILED(hr) || !*p_vp) return hr;
        *p_in_w = coded_w; *p_in_h = coded_h; *p_out_w = cap_w; *p_out_h = cap_h;
    }

    ID3D11Texture2D *bb = NULL;
    HRESULT hr = IDXGISwapChain1_GetBuffer(sc, 0, &G_IID_ID3D11Texture2D, (void **)&bb);
    if (FAILED(hr) || !bb) return hr;

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd; ZeroMemory(&ovd, sizeof(ovd));
    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ID3D11VideoProcessorOutputView *ov = NULL;
    hr = ID3D11VideoDevice_CreateVideoProcessorOutputView(vdev, (ID3D11Resource *)bb, *p_vpe, &ovd, &ov);
    if (FAILED(hr) || !ov) { ID3D11Texture2D_Release(bb); return hr; }

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd; ZeroMemory(&ivd, sizeof(ivd));
    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ivd.Texture2D.ArraySlice = in_sub;
    ID3D11VideoProcessorInputView *iv = NULL;
    hr = ID3D11VideoDevice_CreateVideoProcessorInputView(vdev, (ID3D11Resource *)in_tex, *p_vpe, &ivd, &iv);
    if (FAILED(hr) || !iv) {
        ID3D11VideoProcessorOutputView_Release(ov); ID3D11Texture2D_Release(bb); return hr;
    }

    uint32_t t = turns & 3u;
    RECT src_rc, dst_rc;
    gp_calc_sizing_rects(disp_w, disp_h, cx_m, cy_m, cw_m, ch_m, t, sw_w, sw_h, sizing, &src_rc, &dst_rc);
    RECT target_rc = { 0, 0, (LONG)sw_w, (LONG)sw_h };

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs; ZeroMemory(&in_cs, sizeof(in_cs));
    in_cs.YCbCr_Matrix = 1; in_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs; ZeroMemory(&out_cs, sizeof(out_cs));
    out_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    D3D11_VIDEO_COLOR bg; ZeroMemory(&bg, sizeof(bg)); bg.RGBA.A = 1.0f;
    ID3D11VideoContext1 *vctx1 = NULL;
    (void)ID3D11VideoContext_QueryInterface(vctx, &G_IID_ID3D11VideoContext1, (void **)&vctx1);

    if (mt) ID3D11Multithread_Enter(mt);
    /* Fuse VRAM cache copy + VideoProcessorBlt into ONE lock hold to eliminate double contention with UI D3D11. */
    if (copy_dst && ctx && copy_dst != in_tex) {
        ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)copy_dst, 0, 0, 0, 0, (ID3D11Resource *)in_tex, in_sub, NULL);
    }
    ID3D11VideoContext_VideoProcessorSetStreamColorSpace(vctx, *p_vp, 0, &in_cs);
    ID3D11VideoContext_VideoProcessorSetOutputColorSpace(vctx, *p_vp, &out_cs);
    ID3D11VideoContext_VideoProcessorSetStreamAutoProcessingMode(vctx, *p_vp, 0, FALSE);
    ID3D11VideoContext_VideoProcessorSetOutputBackgroundColor(vctx, *p_vp, FALSE, &bg);
    ID3D11VideoContext_VideoProcessorSetOutputTargetRect(vctx, *p_vp, TRUE, &target_rc);
    ID3D11VideoContext_VideoProcessorSetStreamSourceRect(vctx, *p_vp, 0, TRUE, &src_rc);
    ID3D11VideoContext_VideoProcessorSetStreamDestRect(vctx, *p_vp, 0, TRUE, &dst_rc);
    ID3D11VideoContext_VideoProcessorSetStreamFrameFormat(vctx, *p_vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    ID3D11VideoContext_VideoProcessorSetStreamRotation(vctx, *p_vp, 0, t != 0u, (D3D11_VIDEO_PROCESSOR_ROTATION)t);
    ID3D11VideoContext_VideoProcessorSetStreamOutputRate(vctx, *p_vp, 0, D3D11_VIDEO_PROCESSOR_OUTPUT_RATE_NORMAL, FALSE, NULL);
    ID3D11VideoContext_VideoProcessorSetStreamAlpha(vctx, *p_vp, 0, alpha < 0.998f, alpha);
    if (vctx1) {
        ID3D11VideoContext1_VideoProcessorSetStreamMirror(vctx1, *p_vp, 0, flip_x != 0u, flip_x != 0u, FALSE);
    }

    D3D11_VIDEO_PROCESSOR_STREAM st; ZeroMemory(&st, sizeof(st));
    st.Enable = TRUE; st.pInputSurface = iv;
    hr = ID3D11VideoContext_VideoProcessorBlt(vctx, *p_vp, ov, 0, 1, &st);
    if (mt) ID3D11Multithread_Leave(mt);
    if (vctx1) ID3D11VideoContext1_Release(vctx1);

    if (SUCCEEDED(hr)) {
        hr = IDXGISwapChain1_Present(sc, 0, 0);
    }

    ID3D11VideoProcessorInputView_Release(iv);
    ID3D11VideoProcessorOutputView_Release(ov);
    ID3D11Texture2D_Release(bb);
    return hr;
}

static int gp_is_device_lost(HRESULT hr) {
    return (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR);
}

static DWORD WINAPI ed_gpu_player_thread(LPVOID param) {
    (void)param;
    (void)CoInitializeEx(NULL, COINIT_MULTITHREADED);
    (void)MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);

    HANDLE htimer = CreateWaitableTimerExW(NULL, NULL, 0x00000002, TIMER_ALL_ACCESS);
    if (!htimer) htimer = CreateWaitableTimerW(NULL, FALSE, NULL);

    int retries = 0;
    while (InterlockedCompareExchange(&g_gp_stop, 0, 0) == 0 && retries < 3) {
        ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL;
        ID3D11Multithread *mt = NULL;
        IMFDXGIDeviceManager *dm = NULL; UINT dm_tok = 0;
        ID3D11VideoDevice *vdev = NULL; ID3D11VideoContext *vctx = NULL;
        IDXGIDevice *dxgi_dev = NULL; IDXGIAdapter *ad = NULL; IDXGIFactory2 *fac2 = NULL;
        IDXGISwapChain1 *sc = NULL;
        ID3D11VideoProcessorEnumerator *vpe = NULL; ID3D11VideoProcessor *vp = NULL;
        uint32_t vp_iw = 0, vp_ih = 0, vp_ow = 0, vp_oh = 0;
        uint32_t sc_w = 0, sc_h = 0;

        /* Dedicated VRAM cache of the last presented NV12 texture for instant deterministic re-present! */
        ID3D11Texture2D *g_last_nv12 = NULL;
        uint32_t last_cw = 0, last_ch = 0, last_dw = 0, last_dh = 0;
        int has_last_nv12 = 0;

        IMFSourceReader *sr = NULL;
        wchar_t cur_path[MAX_PATH] = { 0 };
        uint32_t disp_w = 0, disp_h = 0, coded_w = 0, coded_h = 0, fps = 60;
        uint64_t dur_ms = 0;
        LONGLONG last_ts = -1;
        int64_t fps_win_start = gpu_qpc_now_hns();
        int fps_count = 0, prev_playing = 0, device_lost = 0;
        int first_present_logged = 0;
        LONG last_video_seek_gen = -1;

        if (gpu_create_d3d11_and_dm(&dev, &ctx, &dm, &dm_tok) != 0) {
            InterlockedExchange(&g_gp_failed, 1); break;
        }
        (void)ID3D11Device_QueryInterface(dev, &G_IID_ID3D11Multithread, (void **)&mt);
        if (FAILED(ID3D11Device_QueryInterface(dev, &G_IID_ID3D11VideoDevice, (void **)&vdev)) ||
            FAILED(ID3D11DeviceContext_QueryInterface(ctx, &G_IID_ID3D11VideoContext, (void **)&vctx)) ||
            FAILED(ID3D11Device_QueryInterface(dev, &G_IID_IDXGIDevice, (void **)&dxgi_dev)) ||
            FAILED(IDXGIDevice_GetAdapter(dxgi_dev, &ad)) ||
            FAILED(IDXGIAdapter_GetParent(ad, &G_IID_IDXGIFactory2, (void **)&fac2))) {
            InterlockedExchange(&g_gp_failed, 1);
            goto dev_cleanup;
        }

        EnterCriticalSection(&g_gp_cs);
        sc_w = g_gp_w > 16 ? (UINT)g_gp_w : 640u;
        sc_h = g_gp_h > 16 ? (UINT)g_gp_h : 360u;
        LeaveCriticalSection(&g_gp_cs);

        DXGI_SWAP_CHAIN_DESC1 sd; ZeroMemory(&sd, sizeof(sd));
        sd.Width = sc_w; sd.Height = sc_h;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 3;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (FAILED(IDXGIFactory2_CreateSwapChainForHwnd(fac2, (IUnknown *)dev, g_gp_hwnd, &sd, NULL, NULL, &sc)) || !sc) {
            InterlockedExchange(&g_gp_failed, 1);
            goto dev_cleanup;
        }
        /* Clear backbuffer to solid black BEFORE revealing child HWND (never uninitialized!). */
        gpu_clear_swapchain(dev, ctx, mt, sc);
        InterlockedExchange(&g_gp_active, 1);

        while (InterlockedCompareExchange(&g_gp_stop, 0, 0) == 0 && !device_lost) {
            if (InterlockedExchange(&g_gp_resize_dirty, 0) != 0) {
                EnterCriticalSection(&g_gp_cs);
                UINT nw = g_gp_w > 16 ? (UINT)g_gp_w : 16u;
                UINT nh = g_gp_h > 16 ? (UINT)g_gp_h : 16u;
                LeaveCriticalSection(&g_gp_cs);
                if (nw != sc_w || nh != sc_h) {
                    HRESULT hr_r = IDXGISwapChain1_ResizeBuffers(sc, 0, nw, nh, DXGI_FORMAT_UNKNOWN, 0);
                    if (gp_is_device_lost(hr_r)) { device_lost = 1; break; }
                    if (SUCCEEDED(hr_r)) {
                        sc_w = nw; sc_h = nh;
                        InterlockedExchange(&g_gp_force_redraw, 1);
                    }
                }
            }

            int playing = 0, vis = 0;
            int64_t pos_hns = 0; uint64_t src_ms = 0;
            uint32_t clip_cnt = 0;
            GpuClip clip; ZeroMemory(&clip, sizeof(clip));
            EnterCriticalSection(&g_gp_cs);
            gp_apply_pending_seek_locked();
            LONG local_gen = InterlockedCompareExchange(&g_seek_gen, 0, 0);
            pos_hns = gp_current_pos_hns_locked();
            playing = g_gp_playing;
            vis = g_gp_visible;
            clip_cnt = g_gp_clip_count;
            int ci = gp_find_clip_at((uint64_t)(pos_hns / 10000LL), &src_ms, &clip);
            LeaveCriticalSection(&g_gp_cs);

            int do_seek = InterlockedExchange(&g_gp_seek_dirty, 0) || (local_gen != last_video_seek_gen);
            int force_redraw = InterlockedExchange(&g_gp_force_redraw, 0);

            if (ci < 0 || !vis) {
                /* Inside an empty video gap while visible: clear swapchain to crisp black! */
                if (ci < 0 && vis && clip_cnt > 0 && (has_last_nv12 || do_seek || force_redraw)) {
                    gpu_clear_swapchain(dev, ctx, mt, sc);
                    has_last_nv12 = 0;
                }
                if (playing && vis) {
                    WaitForSingleObject(g_wake_ev, 16);
                } else {
                    WaitForSingleObject(g_wake_ev, INFINITE);
                }
                continue;
            }

            if (!sr || _wcsicmp(cur_path, clip.path) != 0) {
                if (sr) { IMFSourceReader_Release(sr); sr = NULL; }
                has_last_nv12 = 0;
                sr = gpu_open_nv12_reader(clip.path, dm, &disp_w, &disp_h, &fps, &dur_ms);
                if (!sr) {
                    /* Preserve force_redraw and back off gracefully (handles deleted/contended files!). */
                    if (force_redraw) InterlockedExchange(&g_gp_force_redraw, 1);
                    WaitForSingleObject(g_wake_ev, 200);
                    continue;
                }
                coded_w = disp_w; coded_h = disp_h;
                _snwprintf(cur_path, MAX_PATH, L"%ls", clip.path);
                do_seek = 1; force_redraw = 1; last_ts = -1;
            }

            if (!has_last_nv12) do_seek = 1;

            int64_t target_hns = (int64_t)src_ms * 10000LL;
            int64_t frame_dur_hns = (fps >= 10u && fps <= 240u) ? (10000000LL / (int64_t)fps) : 83333LL;

            /* Paused with no seek/redraw? Sleep INFINITE = TRUE 0.00% CPU & 0.00% GPU! */
            if (!playing && !do_seek && !force_redraw) {
                prev_playing = 0;
                WaitForSingleObject(g_wake_ev, INFINITE);
                continue;
            }
            if (playing && !prev_playing) {
                if (last_ts < 0 || target_hns + 500000LL < last_ts || target_hns > last_ts + 5000000LL) do_seek = 1;
                prev_playing = 1;
                fps_win_start = gpu_qpc_now_hns(); fps_count = 0;
            }
            uint64_t tl_ms_now_v = (uint64_t)(pos_hns / 10000LL);
            uint64_t clip_loc_ms = (tl_ms_now_v > clip.tl_start_ms) ? (tl_ms_now_v - clip.tl_start_ms) : 0u;
            float live_alpha = bb_ed_fade_alpha(clip_loc_ms, clip.tl_dur_ms, clip.fade_in_ms, clip.fade_out_ms, clip.fade_curve);

            /* Deterministic instant re-present from g_last_nv12 VRAM cache (Resize, Paint, Alt+Tab, Rotate, Freeze)! */
            if (((!playing && force_redraw && !do_seek) || (clip.is_still && !do_seek && last_ts >= 0)) && has_last_nv12 && g_last_nv12) {
                HRESULT hr_p = gp_present_sample(ctx, NULL, vdev, vctx, mt, sc, &vpe, &vp, &vp_iw, &vp_ih, &vp_ow, &vp_oh,
                    g_last_nv12, 0, last_cw, last_ch, last_dw, last_dh, sc_w, sc_h,
                    clip.turns, clip.flip_x, clip.cx_m, clip.cy_m, clip.cw_m, clip.ch_m, clip.sizing, live_alpha);
                if (gp_is_device_lost(hr_p)) { device_lost = 1; break; }
                if (playing && clip.is_still) gpu_sleep_hns(htimer, 160000LL);
                continue;
            }

            if (do_seek) {
                last_video_seek_gen = local_gen;
                (void)IMFSourceReader_Flush(sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM);
                PROPVARIANT pos; PropVariantInit(&pos);
                pos.vt = VT_I8; pos.hVal.QuadPart = target_hns;
                (void)IMFSourceReader_SetCurrentPosition(sr, &GUID_NULL, &pos);
                PropVariantClear(&pos);
                last_ts = -1;
            }

            /* Latest-seek-wins: abort stale decode immediately if another seek arrives! */
            IMFSample *samp = NULL; DWORD flags = 0; LONGLONG ts = 0;
            int seek_aborted = 0;
            int iters = do_seek ? 260 : 24;
            for (int k = 0; k < iters; k++) {
                if (InterlockedCompareExchange(&g_seek_gen, 0, 0) != local_gen) {
                    seek_aborted = 1; break;
                }
                if (samp) { IMFSample_Release(samp); samp = NULL; }
                HRESULT hr = IMFSourceReader_ReadSample(sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &flags, &ts, &samp);
                if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
                if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                    IMFMediaType *cmt = NULL;
                    if (SUCCEEDED(IMFSourceReader_GetCurrentMediaType(sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cmt)) && cmt) {
                        UINT64 fsz = 0;
                        if (SUCCEEDED(IMFMediaType_GetUINT64(cmt, &G_MF_MT_FRAME_SIZE, &fsz))) {
                            coded_w = (uint32_t)(fsz >> 32); coded_h = (uint32_t)(fsz & 0xFFFFFFFFu);
                        }
                        IMFMediaType_Release(cmt);
                    }
                }
                if (!samp) continue;
                if (do_seek) {
                    if (ts + frame_dur_hns >= target_hns) break;
                } else if (playing) {
                    if (ts + (frame_dur_hns * 3LL) / 2LL >= target_hns) break;
                    InterlockedIncrement(&g_dropped_atom);
                } else {
                    break;
                }
            }
            if (seek_aborted) { if (samp) IMFSample_Release(samp); continue; }
            if (!samp) {
                if (!has_last_nv12) WaitForSingleObject(g_wake_ev, 25);
                else if (playing) WaitForSingleObject(g_wake_ev, 4);
                else WaitForSingleObject(g_wake_ev, INFINITE);
                continue;
            }

            if (playing && !do_seek && ts > target_hns + 15000LL) {
                int64_t wait_hns = ts - target_hns;
                if (wait_hns > 300000LL) wait_hns = 300000LL;
                gpu_sleep_hns(htimer, wait_hns);
            }

            IMFMediaBuffer *mb = NULL;
            if (SUCCEEDED(IMFSample_GetBufferByIndex(samp, 0, &mb)) && mb) {
                IMFDXGIBuffer *db = NULL;
                if (SUCCEEDED(IMFMediaBuffer_QueryInterface(mb, &G_IID_IMFDXGIBuffer, (void **)&db)) && db) {
                    ID3D11Texture2D *tex = NULL; UINT sub = 0;
                    if (SUCCEEDED(IMFDXGIBuffer_GetResource(db, &G_IID_ID3D11Texture2D, (void **)&tex)) && tex) {
                        (void)IMFDXGIBuffer_GetSubresourceIndex(db, &sub);
                        D3D11_TEXTURE2D_DESC td; ZeroMemory(&td, sizeof(td));
                        ID3D11Texture2D_GetDesc(tex, &td);
                        coded_w = td.Width; coded_h = td.Height;

                        /* Copy into g_last_nv12 VRAM cache (0% CPU) for instant resize/paint/Alt+Tab restore. */
                        if (!g_last_nv12 || last_cw != coded_w || last_ch != coded_h) {
                            if (g_last_nv12) { ID3D11Texture2D_Release(g_last_nv12); g_last_nv12 = NULL; }
                            D3D11_TEXTURE2D_DESC cd; ZeroMemory(&cd, sizeof(cd));
                            cd.Width = coded_w; cd.Height = coded_h; cd.MipLevels = 1; cd.ArraySize = 1;
                            cd.Format = DXGI_FORMAT_NV12; cd.SampleDesc.Count = 1;
                            cd.Usage = D3D11_USAGE_DEFAULT;
                            cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                            (void)ID3D11Device_CreateTexture2D(dev, &cd, NULL, &g_last_nv12);
                        }
                        if (g_last_nv12) {
                            last_cw = coded_w; last_ch = coded_h; last_dw = disp_w; last_dh = disp_h;
                        }

                        HRESULT hr_p = gp_present_sample(ctx, g_last_nv12, vdev, vctx, mt, sc, &vpe, &vp, &vp_iw, &vp_ih, &vp_ow, &vp_oh,
                            tex, sub, coded_w, coded_h, disp_w, disp_h, sc_w, sc_h,
                            clip.turns, clip.flip_x, clip.cx_m, clip.cy_m, clip.cw_m, clip.ch_m, clip.sizing, live_alpha);
                        if (gp_is_device_lost(hr_p)) {
                            ID3D11Texture2D_Release(tex); IMFDXGIBuffer_Release(db); IMFMediaBuffer_Release(mb); IMFSample_Release(samp);
                            device_lost = 1; break;
                        }
                        if (SUCCEEDED(hr_p)) {
                            if (g_last_nv12) has_last_nv12 = 1;
                            if (!first_present_logged) {
                                first_present_logged = 1;
                                InterlockedExchange(&g_gp_first_presented, 1);
                            }
                            last_ts = ts;
                            fps_count++;
                            int64_t now_q = gpu_qpc_now_hns();
                            if (now_q - fps_win_start >= 5000000LL) {
                                LONG fx10 = (LONG)(((int64_t)fps_count * 100000000LL) / (now_q - fps_win_start));
                                InterlockedExchange(&g_fps_x10_atom, fx10);
                                fps_win_start = now_q; fps_count = 0;
                            }
                        }
                        ID3D11Texture2D_Release(tex);
                    }
                    IMFDXGIBuffer_Release(db);
                }
                IMFMediaBuffer_Release(mb);
            }
            IMFSample_Release(samp);
        }

dev_cleanup:
        if (sr) IMFSourceReader_Release(sr);
        if (g_last_nv12) ID3D11Texture2D_Release(g_last_nv12);
        if (vp) ID3D11VideoProcessor_Release(vp);
        if (vpe) ID3D11VideoProcessorEnumerator_Release(vpe);
        if (sc) IDXGISwapChain1_Release(sc);
        if (fac2) IDXGIFactory2_Release(fac2);
        if (ad) IDXGIAdapter_Release(ad);
        if (dxgi_dev) IDXGIDevice_Release(dxgi_dev);
        if (vctx) ID3D11VideoContext_Release(vctx);
        if (vdev) ID3D11VideoDevice_Release(vdev);
        if (dm) IMFDXGIDeviceManager_Release(dm);
        if (mt) ID3D11Multithread_Release(mt);
        if (ctx) ID3D11DeviceContext_Release(ctx);
        if (dev) ID3D11Device_Release(dev);
        if (!device_lost) break;
        retries++;
        Sleep(150);
    }

    if (htimer) CloseHandle(htimer);
    MFShutdown();
    CoUninitialize();
    InterlockedExchange(&g_gp_active, 0);
    return 0;
}

int32_t bb_ed_gpu_init(uint64_t host_or_hwnd, int32_t x, int32_t y, int32_t w, int32_t h) {
    gp_ensure_init();
    if (InterlockedCompareExchange(&g_gp_failed, 0, 0) != 0) return 0;
    HWND parent = bb_resolve_hwnd_pub(host_or_hwnd);
    if (!parent) return 0;
    if (g_gp_hwnd && IsWindow(g_gp_hwnd)) return 1;

    float sc = bb_win_dpi_scale(host_or_hwnd);
    int px = (int)(x * sc), py = (int)(y * sc), pw = (int)(w * sc), ph = (int)(h * sc);
    if (pw < 16) pw = 16; if (ph < 16) ph = 16;
    g_gp_x = px; g_gp_y = py; g_gp_w = pw; g_gp_h = ph;
    g_gp_visible = 1;
    InterlockedExchange(&g_gp_first_presented, 0);
    /* Create child HWND hidden first; reveal via SWP_SHOWWINDOW only after cleared SwapChain exists! */
    g_gp_hwnd = CreateWindowExW(
        0, GPU_CHILD_CLS, L"", WS_CHILD | WS_CLIPSIBLINGS,
        px, py, pw, ph, parent, NULL, GetModuleHandleW(NULL), NULL
    );
    if (!g_gp_hwnd) { InterlockedExchange(&g_gp_failed, 1); return 0; }
    InterlockedExchange(&g_gp_stop, 0);
    g_gp_thread = CreateThread(NULL, 0, ed_gpu_player_thread, NULL, 0, NULL);
    if (!g_gp_thread) { DestroyWindow(g_gp_hwnd); g_gp_hwnd = NULL; InterlockedExchange(&g_gp_failed, 1); return 0; }
    SetThreadPriority(g_gp_thread, THREAD_PRIORITY_NORMAL);
    g_gp_aud_thread = CreateThread(NULL, 0, ed_audio_player_thread, NULL, 0, NULL);
    if (g_gp_aud_thread) SetThreadPriority(g_gp_aud_thread, THREAD_PRIORITY_ABOVE_NORMAL);
    for (int i = 0; i < 80; i++) {
        if (InterlockedCompareExchange(&g_gp_active, 0, 0) != 0) {
            SetWindowPos(g_gp_hwnd, HWND_TOP, px, py, pw, ph, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            return 1;
        }
        if (InterlockedCompareExchange(&g_gp_failed, 0, 0) != 0) return 0;
        Sleep(10);
    }
    return (InterlockedCompareExchange(&g_gp_active, 0, 0) != 0) ? 1 : 0;
}

int32_t bb_ed_gpu_first_presented(void) {
    return (InterlockedCompareExchange(&g_gp_first_presented, 0, 0) != 0) ? 1 : 0;
}

void bb_ed_gpu_set_rect(uint64_t host_or_hwnd, int32_t x, int32_t y, int32_t w, int32_t h, int32_t visible) {
    if (!g_gp_hwnd || !IsWindow(g_gp_hwnd)) return;
    float sc = bb_win_dpi_scale(host_or_hwnd);
    int px = (int)(x * sc), py = (int)(y * sc), pw = (int)(w * sc), ph = (int)(h * sc);
    if (pw < 16) pw = 16; if (ph < 16) ph = 16;
    int vis = (visible != 0 && w >= 16 && h >= 16);
    if (vis != g_gp_visible) {
        g_gp_visible = vis;
        if (vis) {
            SetWindowPos(g_gp_hwnd, HWND_TOP, px, py, pw, ph, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            InterlockedExchange(&g_gp_force_redraw, 1);
            if (g_wake_ev) SetEvent(g_wake_ev);
        } else {
            ShowWindow(g_gp_hwnd, SW_HIDE);
        }
    }
    if (px != g_gp_x || py != g_gp_y || pw != g_gp_w || ph != g_gp_h) {
        EnterCriticalSection(&g_gp_cs);
        g_gp_x = px; g_gp_y = py; g_gp_w = pw; g_gp_h = ph;
        LeaveCriticalSection(&g_gp_cs);
        SetWindowPos(g_gp_hwnd, HWND_TOP, px, py, pw, ph, SWP_NOACTIVATE | (vis ? SWP_SHOWWINDOW : 0));
        InterlockedExchange(&g_gp_resize_dirty, 1);
        InterlockedExchange(&g_gp_force_redraw, 1);
        if (g_wake_ev) SetEvent(g_wake_ev);
    }
}

void bb_ed_gpu_set_timeline(const uint8_t *spec_utf8, size_t spec_len, int32_t track_audio_muted) {
    gp_ensure_init();
    char *copy = NULL;
    if (spec_utf8 && spec_len > 0) {
        copy = (char *)malloc(spec_len + 1u);
        if (copy) { memcpy(copy, spec_utf8, spec_len); copy[spec_len] = 0; }
    }
    EnterCriticalSection(&g_gp_cs);
    g_gp_clip_count = 0; g_gp_total_ms = 0;
    g_gp_aud_track_muted = track_audio_muted;
    if (copy) {
        char *p = copy; uint64_t acc_ms = 0;
        while (*p && g_gp_clip_count < GPU_MAX_CLIPS) {
            char *nl = strchr(p, '\n'); if (nl) *nl = 0;
            if (*p) {
                char *f[19] = { 0 }; int nf = 0; char *q = p; f[nf++] = q;
                while (*q && nf < 19) { if (*q == '\t') { *q = 0; f[nf++] = q + 1; } q++; }
                if (nf >= 12) {
                    GpuClip *c = &g_gp_clips[g_gp_clip_count];
                    if (gpu_utf8_to_wide((const uint8_t *)f[0], strlen(f[0]), c->path, MAX_PATH) > 0) {
                        c->in_ms = strtoull(f[1], NULL, 10);
                        c->out_ms = strtoull(f[2], NULL, 10);
                        c->speed_pct = (uint32_t)strtoul(f[3], NULL, 10);
                        if (c->speed_pct < 25u) c->speed_pct = 25u;
                        c->vol_pct = (uint32_t)strtoul(f[4], NULL, 10);
                        c->muted = (uint32_t)strtoul(f[5], NULL, 10);
                        c->turns = (uint32_t)strtoul(f[6], NULL, 10);
                        c->flip_x = (uint32_t)strtoul(f[7], NULL, 10);
                        c->cx_m = (uint32_t)strtoul(f[8], NULL, 10);
                        c->cy_m = (uint32_t)strtoul(f[9], NULL, 10);
                        c->cw_m = (uint32_t)strtoul(f[10], NULL, 10);
                        c->ch_m = (uint32_t)strtoul(f[11], NULL, 10);
                        c->is_still    = (nf >= 14) ? (uint32_t)strtoul(f[13], NULL, 10) : 0u;
                        c->fade_in_ms  = (nf >= 15) ? (uint32_t)strtoul(f[14], NULL, 10) : 0u;
                        c->fade_out_ms = (nf >= 16) ? (uint32_t)strtoul(f[15], NULL, 10) : 0u;
                        c->fade_curve  = (nf >= 17) ? (uint32_t)strtoul(f[16], NULL, 10) : 0u;
                        c->track_idx   = (nf >= 18) ? (uint32_t)strtoul(f[17], NULL, 10) : 0u;
                        c->sizing      = (nf >= 19) ? (uint32_t)strtoul(f[18], NULL, 10) : 0u;
                        if (c->sizing > 2u) c->sizing = 0u;
                        uint64_t raw = c->out_ms > c->in_ms ? (c->out_ms - c->in_ms) : 100u;
                        c->tl_dur_ms = c->is_still ? raw : ((raw * 100u + c->speed_pct / 2u) / c->speed_pct);
                        if (nf >= 13) { c->tl_start_ms = strtoull(f[12], NULL, 10); }
                        else { c->tl_start_ms = acc_ms; }
                        if (c->tl_start_ms + c->tl_dur_ms > acc_ms) acc_ms = c->tl_start_ms + c->tl_dur_ms;
                        g_gp_clip_count++;
                    }
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
        g_gp_total_ms = acc_ms;
    }
    InterlockedExchange(&g_gp_force_redraw, 1);
    InterlockedExchange(&g_playing_atom, (LONG)g_gp_playing);
    if (InterlockedCompareExchange(&g_gp_seek_dirty, 0, 0) == 0 &&
        InterlockedCompareExchange(&g_seek_gen, 0, 0) == g_gp_applied_seek_gen) {
        InterlockedExchange64(&g_cur_pos_ms, (LONG64)(g_gp_pos_hns / 10000LL));
    }
    LeaveCriticalSection(&g_gp_cs);
    free(copy);
    if (g_wake_ev) SetEvent(g_wake_ev);
    if (g_gp_aud_ev) SetEvent(g_gp_aud_ev);
}

void bb_ed_gpu_set_extra_audio(const uint8_t *spec_utf8, size_t spec_len) {
    gp_ensure_init();
    char *copy = NULL;
    if (spec_utf8 && spec_len > 0) {
        copy = (char *)malloc(spec_len + 1u);
        if (copy) { memcpy(copy, spec_utf8, spec_len); copy[spec_len] = 0; }
    }
    EnterCriticalSection(&g_gp_cs);
    g_gp_extra_count = 0;
    g_gp_extra_end_ms = 0;
    ZeroMemory(g_gp_extra, sizeof(g_gp_extra));
    if (copy) {
        char *p = copy;
        while (*p && g_gp_extra_count < GPU_MAX_EXTRA_AUDIO) {
            char *nl = strchr(p, '\n'); if (nl) *nl = 0;
            if (*p) {
                char *f[10] = { 0 }; int nf = 0; char *q = p; f[nf++] = q;
                while (*q && nf < 10) { if (*q == '\t') { *q = 0; f[nf++] = q + 1; } q++; }
                if (nf >= 4 && f[0][0] != 0) {
                    GpuExtraAudio *ea = &g_gp_extra[g_gp_extra_count];
                    if (gpu_utf8_to_wide((const uint8_t *)f[0], strlen(f[0]), ea->path, MAX_PATH) > 0) {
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
                        if (ea->out_ms > ea->in_ms) {
                            uint64_t ae = ea->offset_ms + ((ea->out_ms - ea->in_ms) * 100u) / ea->speed_pct;
                            if (ae > g_gp_extra_end_ms) g_gp_extra_end_ms = ae;
                        }
                        g_gp_extra_count++;
                    }
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
    }
    InterlockedIncrement(&g_gp_extra_gen);
    LeaveCriticalSection(&g_gp_cs);
    free(copy);
    if (g_gp_aud_ev) SetEvent(g_gp_aud_ev);
}

void bb_ed_gpu_set_playing(int32_t playing) {
    gp_ensure_init();
    EnterCriticalSection(&g_gp_cs);
    gp_apply_pending_seek_locked();
    int64_t cur = gp_current_pos_hns_locked();
    if (playing && !g_gp_playing) {
        uint64_t eff_tot_ms = g_gp_extra_end_ms > g_gp_total_ms ? g_gp_extra_end_ms : g_gp_total_ms;
        int64_t tot = (int64_t)eff_tot_ms * 10000LL;
        if (tot > 0 && cur >= tot) {
            cur = 0;
            g_gp_pos_hns = 0;
            InterlockedExchange64(&g_seek_target_ms, 0);
            InterlockedExchange(&g_gp_seek_dirty, 1);
            LONG ng = InterlockedIncrement(&g_seek_gen);
            if (InterlockedCompareExchange(&g_seek_gen, 0, 0) == ng) {
                InterlockedExchange64(&g_cur_pos_ms, 0);
                g_gp_applied_seek_gen = ng;
            }
        }
        g_gp_epoch_qpc_hns = gpu_qpc_now_hns();
        g_gp_epoch_pos_hns = cur;
        g_gp_playing = 1;
        InterlockedExchange(&g_playing_atom, 1);
        InterlockedExchange(&g_dropped_atom, 0);
    } else if (!playing && g_gp_playing) {
        g_gp_pos_hns = cur;
        g_gp_playing = 0;
        InterlockedExchange(&g_playing_atom, 0);
    }
    if (InterlockedCompareExchange(&g_gp_seek_dirty, 0, 0) == 0 &&
        InterlockedCompareExchange(&g_seek_gen, 0, 0) == g_gp_applied_seek_gen) {
        InterlockedExchange64(&g_cur_pos_ms, (LONG64)(cur / 10000LL));
    }
    LeaveCriticalSection(&g_gp_cs);
    if (g_wake_ev) SetEvent(g_wake_ev);
    if (g_gp_aud_ev) SetEvent(g_gp_aud_ev);
}

void bb_ed_gpu_seek_ms(uint64_t pos_ms) {
    /* 100% lock-free: never acquires g_gp_cs on the UI thread. */
    InterlockedExchange64(&g_seek_target_ms, (LONG64)pos_ms);
    InterlockedExchange(&g_gp_seek_dirty, 1);
    InterlockedIncrement(&g_seek_gen);
    InterlockedExchange64(&g_cur_pos_ms, (LONG64)pos_ms);
    InterlockedExchange(&g_gp_force_redraw, 1);
    HANDLE ev = g_wake_ev;
    if (ev) SetEvent(ev);
    HANDLE aev = g_gp_aud_ev;
    if (aev) SetEvent(aev);
}

int32_t bb_ed_gpu_get_state(uint64_t *out_pos_ms, int32_t *out_playing, uint32_t *out_fps_x10, uint32_t *out_dropped) {
    /* 100% lock-free: reads volatile atomics without acquiring g_gp_cs. */
    if (InterlockedCompareExchange(&g_gp_active, 0, 0) == 0) {
        if (out_pos_ms) *out_pos_ms = 0;
        if (out_playing) *out_playing = 0;
        if (out_fps_x10) *out_fps_x10 = 0;
        if (out_dropped) *out_dropped = 0;
        return 0;
    }
    LONG64 pos = InterlockedCompareExchange64(&g_cur_pos_ms, 0, 0);
    if (pos < 0) pos = 0;
    if (out_pos_ms) *out_pos_ms = (uint64_t)pos;
    if (out_playing) *out_playing = (int32_t)InterlockedCompareExchange(&g_playing_atom, 0, 0);
    if (out_fps_x10) *out_fps_x10 = (uint32_t)InterlockedCompareExchange(&g_fps_x10_atom, 0, 0);
    if (out_dropped) *out_dropped = (uint32_t)InterlockedCompareExchange(&g_dropped_atom, 0, 0);
    return 1;
}

void bb_ed_gpu_close(void) {
    if (InterlockedCompareExchange(&g_gp_inited, 2, 2) != 2) return;
    InterlockedExchange(&g_gp_stop, 1);
    if (g_wake_ev) SetEvent(g_wake_ev);
    if (g_gp_aud_ev) SetEvent(g_gp_aud_ev);
    if (g_gp_thread) { WaitForSingleObject(g_gp_thread, 2000); CloseHandle(g_gp_thread); g_gp_thread = NULL; }
    if (g_gp_aud_thread) { WaitForSingleObject(g_gp_aud_thread, 1500); CloseHandle(g_gp_aud_thread); g_gp_aud_thread = NULL; }
    if (g_gp_hwnd) { DestroyWindow(g_gp_hwnd); g_gp_hwnd = NULL; }
    if (g_wake_ev) { CloseHandle(g_wake_ev); g_wake_ev = NULL; }
    if (g_gp_aud_ev) { CloseHandle(g_gp_aud_ev); g_gp_aud_ev = NULL; }
    g_gp_clip_count = 0; g_gp_total_ms = 0; g_gp_extra_end_ms = 0; g_gp_playing = 0; g_gp_pos_hns = 0;
    g_gp_applied_seek_gen = 0;
    InterlockedExchange64(&g_seek_target_ms, 0);
    InterlockedExchange(&g_seek_gen, 0);
    InterlockedExchange64(&g_cur_pos_ms, 0);
    InterlockedExchange(&g_playing_atom, 0);
    InterlockedExchange(&g_fps_x10_atom, 0);
    InterlockedExchange(&g_dropped_atom, 0);
    InterlockedExchange(&g_gp_first_presented, 0);
    InterlockedExchange(&g_gp_active, 0);
    InterlockedExchange(&g_gp_failed, 0);
    DeleteCriticalSection(&g_gp_cs);
    InterlockedExchange(&g_gp_inited, 0);
}

/* =========================================================================
   Bulletproof GPU-Accelerated Multi-Clip Export (NVDEC -> VP -> NVENC)
   - Respects BLIPPY_FORCE_CPU_EXPORT=1 for fallback verification.
   - Actually probes FIRST_AUDIO_STREAM before adding AAC stream (fixes 80 B deadlock on no-audio!).
   - Injects exact PCM silence for no-audio / muted / speed!=100 segments.
   - Resamples FPS cleanly when source FPS exceeds target ofps.
   - Fails cleanly if any segment fails to open (never silently drops clips).
   ========================================================================= */

int32_t bb_ed_export_gpu_try(
    const void *segs_void, uint32_t seg_count, size_t seg_stride,
    const wchar_t *dst_w, const wchar_t *tmp_w,
    uint32_t codec_hevc, uint32_t ow, uint32_t oh, uint32_t ofps, uint32_t bitrate_mbps,
    volatile LONG *cancel_flag, volatile LONG *pct_out
) {
    typedef struct {
        wchar_t src[MAX_PATH];
        uint64_t in_ms, out_ms;
        uint32_t speed_pct, vol_pct, muted, turns, flip_x;
        uint32_t cx_m, cy_m, cw_m, ch_m;
        uint64_t start_ms;
        int has_start;
        uint32_t is_still;
        uint32_t fade_in_ms;
        uint32_t fade_out_ms;
        uint32_t fade_curve;
        uint32_t track_idx;
        uint32_t sizing;
    } GSeg;
    if (!segs_void || seg_count == 0 || !dst_w || !tmp_w) return -100;

    {
        wchar_t fenv[16] = { 0 };
        if (GetEnvironmentVariableW(L"BLIPPY_FORCE_CPU_EXPORT", fenv, 16) > 0 && fenv[0] == L'1') {
            return -100;
        }
    }

    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL;
    ID3D11Multithread *mt = NULL;
    IMFDXGIDeviceManager *dm = NULL; UINT dm_tok = 0;
    ID3D11VideoDevice *vdev = NULL; ID3D11VideoContext *vctx = NULL;
    if (gpu_create_d3d11_and_dm(&dev, &ctx, &dm, &dm_tok) != 0) return -100;
    (void)ID3D11Device_QueryInterface(dev, &G_IID_ID3D11Multithread, (void **)&mt);
    if (FAILED(ID3D11Device_QueryInterface(dev, &G_IID_ID3D11VideoDevice, (void **)&vdev)) ||
        FAILED(ID3D11DeviceContext_QueryInterface(ctx, &G_IID_ID3D11VideoContext, (void **)&vctx))) {
        if (vdev) ID3D11VideoDevice_Release(vdev);
        if (mt) ID3D11Multithread_Release(mt);
        IMFDXGIDeviceManager_Release(dm); ID3D11DeviceContext_Release(ctx); ID3D11Device_Release(dev);
        return -100;
    }

    int32_t rc = -100;
    uint32_t bps = (bitrate_mbps ? bitrate_mbps : 30u) * 1000000u;

    /* Probe real audio presence (primary OR extra Audio 2..4) BEFORE adding AAC stream! */
    void *exp_mx = bb_ed_exp_mixer_open();
    int has_any_audio = bb_ed_exp_mixer_has_any(exp_mx);
    if (!has_any_audio) {
        for (uint32_t i = 0; i < seg_count; i++) {
            const GSeg *sg = (const GSeg *)((const uint8_t *)segs_void + (size_t)i * seg_stride);
            if (!sg->muted && sg->speed_pct == 100u && bb_ed_seg_has_audio(sg->src)) {
                has_any_audio = 1; break;
            }
        }
    }

    IMFAttributes *sw_attr = NULL;
    MFCreateAttributes(&sw_attr, 2);
    IMFAttributes_SetUINT32(sw_attr, &G_MF_RW_ENABLE_HW, 1u);
    IMFAttributes_SetUnknown(sw_attr, &G_MF_SR_D3D_MANAGER, (IUnknown *)dm);
    IMFSinkWriter *writer = NULL;
    HRESULT hr = MFCreateSinkWriterFromURL(tmp_w, NULL, sw_attr, &writer);
    IMFAttributes_Release(sw_attr);
    if (FAILED(hr) || !writer) goto gpu_exp_cleanup;

    IMFMediaType *out_v = NULL; MFCreateMediaType(&out_v);
    IMFMediaType_SetGUID(out_v, &G_MF_MT_MAJOR_TYPE, &G_MFMediaType_Video);
    IMFMediaType_SetGUID(out_v, &G_MF_MT_SUBTYPE, codec_hevc ? &G_MFVideoFormat_HEVC : &G_MFVideoFormat_H264);
    IMFMediaType_SetUINT32(out_v, &G_MF_MT_AVG_BITRATE, bps);
    IMFMediaType_SetUINT32(out_v, &G_MF_MT_INTERLACE_MODE, (UINT32)MFVideoInterlace_Progressive);
    IMFMediaType_SetUINT64(out_v, &G_MF_MT_FRAME_SIZE, ((UINT64)ow << 32) | oh);
    IMFMediaType_SetUINT64(out_v, &G_MF_MT_FRAME_RATE, ((UINT64)ofps << 32) | 1u);
    IMFMediaType_SetUINT64(out_v, &G_MF_MT_PIXEL_ASPECT, ((UINT64)1u << 32) | 1u);
    IMFMediaType_SetUINT32(out_v, &G_MF_MT_VIDEO_PRIMARIES, 2u);
    IMFMediaType_SetUINT32(out_v, &G_MF_MT_TRANSFER_FN, 5u);
    IMFMediaType_SetUINT32(out_v, &G_MF_MT_YUV_MATRIX, 1u);
    IMFMediaType_SetUINT32(out_v, &G_MF_MT_NOMINAL_RANGE, 2u);
    DWORD v_idx = 0, a_idx = 0;
    hr = IMFSinkWriter_AddStream(writer, out_v, &v_idx);
    IMFMediaType_Release(out_v);

    IMFMediaType *in_v = NULL; MFCreateMediaType(&in_v);
    IMFMediaType_SetGUID(in_v, &G_MF_MT_MAJOR_TYPE, &G_MFMediaType_Video);
    IMFMediaType_SetGUID(in_v, &G_MF_MT_SUBTYPE, &G_MFVideoFormat_NV12);
    IMFMediaType_SetUINT32(in_v, &G_MF_MT_INTERLACE_MODE, (UINT32)MFVideoInterlace_Progressive);
    IMFMediaType_SetUINT64(in_v, &G_MF_MT_FRAME_SIZE, ((UINT64)ow << 32) | oh);
    IMFMediaType_SetUINT64(in_v, &G_MF_MT_FRAME_RATE, ((UINT64)ofps << 32) | 1u);
    IMFMediaType_SetUINT64(in_v, &G_MF_MT_PIXEL_ASPECT, ((UINT64)1u << 32) | 1u);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_SetInputMediaType(writer, v_idx, in_v, NULL);
    IMFMediaType_Release(in_v);

    if (SUCCEEDED(hr) && has_any_audio) {
        IMFMediaType *out_a = NULL, *in_a = NULL;
        MFCreateMediaType(&out_a);
        IMFMediaType_SetGUID(out_a, &G_MF_MT_MAJOR_TYPE, &G_MFMediaType_Audio);
        IMFMediaType_SetGUID(out_a, &G_MF_MT_SUBTYPE, &G_MFAudioFormat_AAC);
        IMFMediaType_SetUINT32(out_a, &G_MF_MT_AUDIO_NCHAN, 2u);
        IMFMediaType_SetUINT32(out_a, &G_MF_MT_AUDIO_SRATE, 48000u);
        IMFMediaType_SetUINT32(out_a, &G_MF_MT_AUDIO_BPS, 16u);
        IMFMediaType_SetUINT32(out_a, &G_MF_MT_AUDIO_AVG_BPS, 24000u);
        MFCreateMediaType(&in_a);
        IMFMediaType_SetGUID(in_a, &G_MF_MT_MAJOR_TYPE, &G_MFMediaType_Audio);
        IMFMediaType_SetGUID(in_a, &G_MF_MT_SUBTYPE, &G_MFAudioFormat_PCM);
        IMFMediaType_SetUINT32(in_a, &G_MF_MT_AUDIO_NCHAN, 2u);
        IMFMediaType_SetUINT32(in_a, &G_MF_MT_AUDIO_SRATE, 48000u);
        IMFMediaType_SetUINT32(in_a, &G_MF_MT_AUDIO_BPS, 16u);
        IMFMediaType_SetUINT32(in_a, &G_MF_MT_AUDIO_BLOCKALG, 4u);
        IMFMediaType_SetUINT32(in_a, &G_MF_MT_AUDIO_AVG_BPS, 192000u);
        if (FAILED(IMFSinkWriter_AddStream(writer, out_a, &a_idx)) ||
            FAILED(IMFSinkWriter_SetInputMediaType(writer, a_idx, in_a, NULL))) has_any_audio = 0;
        IMFMediaType_Release(out_a); IMFMediaType_Release(in_a);
    }

    if (FAILED(hr) || FAILED(IMFSinkWriter_BeginWriting(writer))) {
        IMFSinkWriter_Release(writer); DeleteFileW(tmp_w); goto gpu_exp_cleanup;
    }
    BBICodecAPI *v_codec_api = NULL;
    (void)IMFSinkWriter_GetServiceForStream(writer, v_idx, &GUID_NULL, &G_IID_ICodecAPI, (void **)&v_codec_api);

    enum { NV12_RING = 4 };
    D3D11_TEXTURE2D_DESC otd; ZeroMemory(&otd, sizeof(otd));
    otd.Width = ow; otd.Height = oh; otd.MipLevels = 1; otd.ArraySize = 1;
    otd.Format = DXGI_FORMAT_NV12; otd.SampleDesc.Count = 1;
    otd.Usage = D3D11_USAGE_DEFAULT;
    otd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
    ID3D11Texture2D *out_nv12[NV12_RING] = { 0 };
    for (int r = 0; r < NV12_RING; r++) {
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &otd, NULL, &out_nv12[r])) || !out_nv12[r]) {
            otd.BindFlags = D3D11_BIND_RENDER_TARGET;
            if (FAILED(ID3D11Device_CreateTexture2D(dev, &otd, NULL, &out_nv12[r])) || !out_nv12[r]) {
                for (int k = 0; k < r; k++) ID3D11Texture2D_Release(out_nv12[k]);
                IMFSinkWriter_Release(writer); DeleteFileW(tmp_w); goto gpu_exp_cleanup;
            }
        }
    }

    /* Detect multi-track or overlapping segments (composite path). */
    int has_composite = 0;
    {
        uint64_t gs[GPU_MAX_CLIPS], ge[GPU_MAX_CLIPS], gcur = 0;
        uint32_t lim = seg_count < GPU_MAX_CLIPS ? seg_count : GPU_MAX_CLIPS;
        for (uint32_t i = 0; i < lim; i++) {
            const GSeg *sg = (const GSeg *)((const uint8_t *)segs_void + (size_t)i * seg_stride);
            if (sg->track_idx > 0u) { has_composite = 1; break; }
            uint64_t raw = (sg->out_ms > sg->in_ms) ? (sg->out_ms - sg->in_ms) : 100u;
            uint32_t sp = sg->speed_pct >= 25u ? sg->speed_pct : 100u;
            uint64_t dur = sg->is_still ? raw : ((raw * 100u) / sp);
            gs[i] = sg->has_start ? sg->start_ms : gcur;
            ge[i] = gs[i] + dur;
            if (ge[i] > gcur) gcur = ge[i];
        }
        if (!has_composite) {
            for (uint32_t i = 0; i < lim && !has_composite; i++) {
                for (uint32_t j = i + 1; j < lim; j++) {
                    if (gs[i] < ge[j] && gs[j] < ge[i]) { has_composite = 1; break; }
                }
            }
        }
        /* Route multi-clip editor exports (all video segments muted, audio in exp_mx)
           through the uniform-cadence composite path so mixed-res/fps cuts switch
           immediately instead of triggering NVENC single-pass P-skip hold until IDR. */
        if (!has_composite && seg_count > 1u && lim == seg_count) {
            int all_v_muted = 1;
            for (uint32_t i = 0; i < lim; i++) {
                const GSeg *sg = (const GSeg *)((const uint8_t *)segs_void + (size_t)i * seg_stride);
                if (!sg->muted && sg->speed_pct == 100u) { all_v_muted = 0; break; }
            }
            if (all_v_muted) has_composite = 1;
        }
    }

    int64_t total_out_hns = 0;
    for (uint32_t i = 0; i < seg_count; i++) {
        const GSeg *sg = (const GSeg *)((const uint8_t *)segs_void + (size_t)i * seg_stride);
        uint64_t raw = (sg->out_ms > sg->in_ms) ? (sg->out_ms - sg->in_ms) : 100u;
        uint32_t sp = sg->speed_pct >= 25u ? sg->speed_pct : 100u;
        int64_t dur_hns = sg->is_still ? (int64_t)raw * 10000LL : (int64_t)((raw * 100u) / sp) * 10000LL;
        int64_t start_hns = sg->has_start ? (int64_t)sg->start_ms * 10000LL : total_out_hns;
        if (start_hns + dur_hns > total_out_hns) total_out_hns = start_hns + dur_hns;
    }
    if (total_out_hns < 1) total_out_hns = 1;

    int64_t timeline_off_hns = 0;
    uint64_t v_written = 0;
    int64_t frame_dur_hns = (int64_t)(10000000ULL / ofps);
    ID3D11VideoProcessorEnumerator *vpe = NULL;
    ID3D11VideoProcessor *vp = NULL;
    uint32_t vp_iw = 0, vp_ih = 0;
    int open_fail = 0;

    if (has_composite) {
        /* Multi-stream D3D11 VideoProcessor composite (crossfades & Video 2..4 over Video 1).
           Falls back cleanly (-100) to win_editor_mf.c CPU composite if driver lacks alpha streams. */
        typedef struct {
            const GSeg *sg;
            uint64_t start_ms, dur_ms, end_ms;
            IMFSourceReader *sr;
            uint32_t disp_w, disp_h, coded_w, coded_h;
            ID3D11Texture2D *last_tex;
            int has_last, eof, failed, open_tried;
            int64_t last_src_hns;
        } GCompSlot;
        GCompSlot *slots = (GCompSlot *)calloc(seg_count < GPU_MAX_CLIPS ? seg_count : GPU_MAX_CLIPS, sizeof(GCompSlot));
        uint32_t nsl = slots ? (seg_count < GPU_MAX_CLIPS ? seg_count : GPU_MAX_CLIPS) : 0u;
        if (!slots) { open_fail = -100; } else {
        uint64_t gcur = 0;
        uint32_t max_in_w = ow, max_in_h = oh;
        for (uint32_t i = 0; i < nsl; i++) {
            const GSeg *sg = (const GSeg *)((const uint8_t *)segs_void + (size_t)i * seg_stride);
            uint64_t raw = (sg->out_ms > sg->in_ms) ? (sg->out_ms - sg->in_ms) : 100u;
            uint32_t sp = sg->speed_pct >= 25u ? sg->speed_pct : 100u;
            uint64_t dur = sg->is_still ? raw : ((raw * 100u) / sp);
            uint64_t st = sg->has_start ? sg->start_ms : gcur;
            slots[i].sg = sg;
            slots[i].start_ms = st;
            slots[i].dur_ms = dur;
            slots[i].end_ms = st + dur;
            if (st + dur > gcur) gcur = st + dur;
        }
        /* Insertion sort by (track_idx asc, start_ms asc). */
        for (uint32_t i = 1; i < nsl; i++) {
            GCompSlot key = slots[i];
            int j = (int)i - 1;
            while (j >= 0 && (slots[j].sg->track_idx > key.sg->track_idx ||
                   (slots[j].sg->track_idx == key.sg->track_idx && slots[j].start_ms > key.start_ms))) {
                slots[j + 1] = slots[j];
                j--;
            }
            slots[j + 1] = key;
        }
        /* Check hardware alpha-stream cap once with a probe enumerator. */
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd0; ZeroMemory(&cd0, sizeof(cd0));
        cd0.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cd0.InputWidth = max_in_w; cd0.InputHeight = max_in_h;
        cd0.OutputWidth = ow; cd0.OutputHeight = oh;
        cd0.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
        D3D11_VIDEO_PROCESSOR_CAPS caps; ZeroMemory(&caps, sizeof(caps));
        if (FAILED(ID3D11VideoDevice_CreateVideoProcessorEnumerator(vdev, &cd0, &vpe)) || !vpe ||
            FAILED(ID3D11VideoProcessorEnumerator_GetVideoProcessorCaps(vpe, &caps)) ||
            caps.MaxInputStreams < 4u || (caps.FeatureCaps & D3D11_VIDEO_PROCESSOR_FEATURE_CAPS_ALPHA_STREAM) == 0u ||
            FAILED(ID3D11VideoDevice_CreateVideoProcessor(vdev, vpe, 0, &vp)) || !vp) {
            open_fail = -100;
        } else {
            vp_iw = max_in_w; vp_ih = max_in_h;
            int64_t t_hns = 0;
            while (t_hns < total_out_hns && (!cancel_flag || InterlockedCompareExchange(cancel_flag, 0, 0) == 0)) {
                uint64_t t_ms = (uint64_t)(t_hns / 10000LL);
                typedef struct {
                    ID3D11Texture2D *tex;
                    const GSeg *sg;
                    uint32_t disp_w, disp_h;
                    float alpha;
                } GCompDraw;
                GCompDraw draws[8];
                UINT nd = 0;
                int need_resize_vp = 0;
                for (uint32_t i = 0; i < nsl; i++) {
                    GCompSlot *cs = &slots[i];
                    if (t_ms < cs->start_ms || t_ms >= cs->end_ms) {
                        if (t_ms >= cs->end_ms && cs->sr) {
                            IMFSourceReader_Release(cs->sr); cs->sr = NULL;
                            if (cs->last_tex) { ID3D11Texture2D_Release(cs->last_tex); cs->last_tex = NULL; }
                            cs->eof = 1;
                        }
                        continue;
                    }
                    if (nd >= 8u || nd >= caps.MaxInputStreams) continue;
                    const GSeg *sg = cs->sg;
                    if (!cs->open_tried) {
                        cs->open_tried = 1;
                        uint32_t sfps = 0; uint64_t sdur = 0;
                        cs->sr = gpu_open_nv12_reader(sg->src, dm, &cs->disp_w, &cs->disp_h, &sfps, &sdur);
                        if (!cs->sr) { cs->failed = 1; continue; }
                        PROPVARIANT pos; PropVariantInit(&pos); pos.vt = VT_I8;
                        pos.hVal.QuadPart = (int64_t)sg->in_ms * 10000LL;
                        (void)IMFSourceReader_SetCurrentPosition(cs->sr, &GUID_NULL, &pos);
                        PropVariantClear(&pos);
                        cs->last_src_hns = -1;
                    }
                    if (cs->failed) continue;
                    uint64_t loc_ms = t_ms - cs->start_ms;
                    uint32_t sp = sg->speed_pct >= 25u ? sg->speed_pct : 100u;
                    int64_t want_src = sg->is_still ? (int64_t)sg->in_ms * 10000LL : (int64_t)(sg->in_ms + (loc_ms * sp) / 100u) * 10000LL;
                    if (!(sg->is_still && cs->has_last) && (!cs->has_last || (!cs->eof && want_src > cs->last_src_hns + 40000LL))) {
                        for (int tr = 0; tr < 180 && !cs->eof; tr++) {
                            DWORD flags = 0; LONGLONG ts = 0; IMFSample *samp = NULL;
                            HRESULT rhr = IMFSourceReader_ReadSample(cs->sr, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &flags, &ts, &samp);
                            if (FAILED(rhr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                                cs->eof = 1; if (samp) IMFSample_Release(samp); break;
                            }
                            if (!samp) continue;
                            if (cs->has_last && !sg->is_still && ts + 40000LL < want_src) { IMFSample_Release(samp); continue; }
                            IMFMediaBuffer *mb = NULL;
                            if (SUCCEEDED(IMFSample_GetBufferByIndex(samp, 0, &mb)) && mb) {
                                IMFDXGIBuffer *db = NULL;
                                if (SUCCEEDED(IMFMediaBuffer_QueryInterface(mb, &G_IID_IMFDXGIBuffer, (void **)&db)) && db) {
                                    ID3D11Texture2D *itex = NULL; UINT isub = 0;
                                    if (SUCCEEDED(IMFDXGIBuffer_GetResource(db, &G_IID_ID3D11Texture2D, (void **)&itex)) && itex) {
                                        (void)IMFDXGIBuffer_GetSubresourceIndex(db, &isub);
                                        D3D11_TEXTURE2D_DESC itd; ZeroMemory(&itd, sizeof(itd));
                                        ID3D11Texture2D_GetDesc(itex, &itd);
                                        if (!cs->last_tex || cs->coded_w != itd.Width || cs->coded_h != itd.Height) {
                                            if (cs->last_tex) { ID3D11Texture2D_Release(cs->last_tex); cs->last_tex = NULL; }
                                            D3D11_TEXTURE2D_DESC cd; ZeroMemory(&cd, sizeof(cd));
                                            cd.Width = itd.Width; cd.Height = itd.Height; cd.MipLevels = 1; cd.ArraySize = 1;
                                            cd.Format = DXGI_FORMAT_NV12; cd.SampleDesc.Count = 1;
                                            cd.Usage = D3D11_USAGE_DEFAULT; cd.BindFlags = D3D11_BIND_DECODER;
                                            if (FAILED(ID3D11Device_CreateTexture2D(dev, &cd, NULL, &cs->last_tex))) {
                                                cd.BindFlags = 0u;
                                                (void)ID3D11Device_CreateTexture2D(dev, &cd, NULL, &cs->last_tex);
                                            }
                                            if (cs->last_tex) { cs->coded_w = itd.Width; cs->coded_h = itd.Height; }
                                        }
                                        if (cs->last_tex) {
                                            ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)cs->last_tex, 0, 0, 0, 0, (ID3D11Resource *)itex, isub, NULL);
                                            cs->has_last = 1; cs->last_src_hns = ts;
                                            if (cs->coded_w > vp_iw) { max_in_w = cs->coded_w; need_resize_vp = 1; }
                                            if (cs->coded_h > vp_ih) { max_in_h = cs->coded_h; need_resize_vp = 1; }
                                        }
                                        ID3D11Texture2D_Release(itex);
                                    }
                                    IMFDXGIBuffer_Release(db);
                                }
                                IMFMediaBuffer_Release(mb);
                            }
                            IMFSample_Release(samp);
                            if (sg->is_still && cs->has_last) break;
                            if (cs->has_last && ts >= want_src - 40000LL) break;
                        }
                    }
                    if (!cs->has_last || !cs->last_tex) continue;
                    float alpha = bb_ed_fade_alpha(loc_ms, cs->dur_ms, sg->fade_in_ms, sg->fade_out_ms, sg->fade_curve);
                    if (alpha <= 0.002f) continue;
                    draws[nd].tex = cs->last_tex;
                    draws[nd].sg = sg;
                    draws[nd].disp_w = cs->disp_w;
                    draws[nd].disp_h = cs->disp_h;
                    draws[nd].alpha = alpha;
                    nd++;
                }
                if (nd > 0u && need_resize_vp) {
                    if (vp) { ID3D11VideoProcessor_Release(vp); vp = NULL; }
                    if (vpe) { ID3D11VideoProcessorEnumerator_Release(vpe); vpe = NULL; }
                    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd; ZeroMemory(&cd, sizeof(cd));
                    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
                    cd.InputWidth = max_in_w; cd.InputHeight = max_in_h;
                    cd.OutputWidth = ow; cd.OutputHeight = oh;
                    cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
                    if (SUCCEEDED(ID3D11VideoDevice_CreateVideoProcessorEnumerator(vdev, &cd, &vpe)) && vpe) {
                        (void)ID3D11VideoDevice_CreateVideoProcessor(vdev, vpe, 0, &vp);
                        vp_iw = max_in_w; vp_ih = max_in_h;
                    }
                }
                if (nd == 0u) {
                    DWORD nv12_sz = (ow * oh * 3u) / 2u;
                    IMFMediaBuffer *gmb = NULL;
                    if (SUCCEEDED(MFCreateMemoryBuffer(nv12_sz, &gmb)) && gmb) {
                        BYTE *gp = NULL;
                        if (SUCCEEDED(IMFMediaBuffer_Lock(gmb, &gp, NULL, NULL)) && gp) {
                            memset(gp, 16, (size_t)ow * oh);
                            memset(gp + (size_t)ow * oh, 128, (size_t)ow * oh / 2u);
                            IMFMediaBuffer_Unlock(gmb);
                            IMFMediaBuffer_SetCurrentLength(gmb, nv12_sz);
                            IMFSample *gs = NULL;
                            if (SUCCEEDED(MFCreateSample(&gs)) && gs) {
                                IMFSample_AddBuffer(gs, gmb);
                                IMFSample_SetSampleTime(gs, t_hns);
                                IMFSample_SetSampleDuration(gs, frame_dur_hns);
                                if (SUCCEEDED(IMFSinkWriter_WriteSample(writer, v_idx, gs))) v_written++;
                                IMFSample_Release(gs);
                            }
                        }
                        IMFMediaBuffer_Release(gmb);
                    }
                } else if (vp && vpe) {
                    /* Allocate a per-frame NV12 texture so async NVENC/MFT never reads an overwritten ring slot! */
                    ID3D11Texture2D *cur_out = NULL;
                    if (FAILED(ID3D11Device_CreateTexture2D(dev, &otd, NULL, &cur_out)) || !cur_out) {
                        cur_out = out_nv12[v_written & (NV12_RING - 1)];
                        ID3D11Texture2D_AddRef(cur_out);
                    }
                    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd; ZeroMemory(&ovd, sizeof(ovd));
                    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                    ID3D11VideoProcessorOutputView *ov = NULL;
                    if (SUCCEEDED(ID3D11VideoDevice_CreateVideoProcessorOutputView(vdev, (ID3D11Resource *)cur_out, vpe, &ovd, &ov)) && ov) {
                        D3D11_VIDEO_PROCESSOR_STREAM sts[8];
                        ID3D11VideoProcessorInputView *ivs[8] = { 0 };
                        ZeroMemory(sts, sizeof(sts));
                        UINT ns = 0;
                        HRESULT blt_hr = E_FAIL;
                        if (mt) ID3D11Multithread_Enter(mt);
                        for (UINT di = 0; di < nd; di++) {
                            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd; ZeroMemory(&ivd, sizeof(ivd));
                            ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                            if (FAILED(ID3D11VideoDevice_CreateVideoProcessorInputView(vdev, (ID3D11Resource *)draws[di].tex, vpe, &ivd, &ivs[ns])) || !ivs[ns]) {
                                continue;
                            }
                            const GSeg *sg = draws[di].sg;
                            ID3D11VideoContext_VideoProcessorSetStreamAutoProcessingMode(vctx, vp, ns, FALSE);
                            uint32_t t = sg->turns & 3u;
                            RECT sr_rc, dr_rc;
                            gp_calc_sizing_rects(draws[di].disp_w, draws[di].disp_h, sg->cx_m, sg->cy_m, sg->cw_m, sg->ch_m, t, ow, oh, sg->sizing, &sr_rc, &dr_rc);
                            D3D11_VIDEO_PROCESSOR_COLOR_SPACE pcs; ZeroMemory(&pcs, sizeof(pcs));
                            pcs.YCbCr_Matrix = 1; pcs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
                            ID3D11VideoContext_VideoProcessorSetStreamColorSpace(vctx, vp, ns, &pcs);
                            ID3D11VideoContext_VideoProcessorSetStreamSourceRect(vctx, vp, ns, TRUE, &sr_rc);
                            ID3D11VideoContext_VideoProcessorSetStreamDestRect(vctx, vp, ns, TRUE, &dr_rc);
                            ID3D11VideoContext_VideoProcessorSetStreamRotation(vctx, vp, ns, t != 0u, (D3D11_VIDEO_PROCESSOR_ROTATION)t);
                            ID3D11VideoContext_VideoProcessorSetStreamFrameFormat(vctx, vp, ns, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
                            ID3D11VideoContext_VideoProcessorSetStreamOutputRate(vctx, vp, ns, D3D11_VIDEO_PROCESSOR_OUTPUT_RATE_NORMAL, FALSE, NULL);
                            ID3D11VideoContext_VideoProcessorSetStreamAlpha(vctx, vp, ns, draws[di].alpha < 0.998f, draws[di].alpha);
                            {
                                ID3D11VideoContext1 *vc1 = NULL;
                                if (SUCCEEDED(ID3D11VideoContext_QueryInterface(vctx, &G_IID_ID3D11VideoContext1, (void **)&vc1)) && vc1) {
                                    ID3D11VideoContext1_VideoProcessorSetStreamMirror(vc1, vp, ns, sg->flip_x != 0u, sg->flip_x != 0u, FALSE);
                                    ID3D11VideoContext1_Release(vc1);
                                }
                            }
                            sts[ns].Enable = TRUE;
                            sts[ns].pInputSurface = ivs[ns];
                            ns++;
                        }
                        if (ns > 0u) {
                            RECT tg_rc = { 0, 0, (LONG)ow, (LONG)oh };
                            D3D11_VIDEO_COLOR bcol; ZeroMemory(&bcol, sizeof(bcol)); bcol.RGBA.A = 1.0f;
                            D3D11_VIDEO_PROCESSOR_COLOR_SPACE ocs; ZeroMemory(&ocs, sizeof(ocs));
                            ocs.YCbCr_Matrix = 1; ocs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
                            ID3D11VideoContext_VideoProcessorSetOutputBackgroundColor(vctx, vp, FALSE, &bcol);
                            ID3D11VideoContext_VideoProcessorSetOutputColorSpace(vctx, vp, &ocs);
                            ID3D11VideoContext_VideoProcessorSetOutputTargetRect(vctx, vp, TRUE, &tg_rc);
                            blt_hr = ID3D11VideoContext_VideoProcessorBlt(vctx, vp, ov, 0, ns, sts);
                        }
                        if (mt) ID3D11Multithread_Leave(mt);
                        for (UINT k = 0; k < ns; k++) if (ivs[k]) ID3D11VideoProcessorInputView_Release(ivs[k]);
                        if (SUCCEEDED(blt_hr)) {
                            IMFMediaBuffer *omb = NULL;
                            if (SUCCEEDED(MFCreateDXGISurfaceBuffer(&G_IID_ID3D11Texture2D, (IUnknown *)cur_out, 0, FALSE, &omb)) && omb) {
                                IMF2DBuffer *b2d = NULL; DWORD clen = 0;
                                if (SUCCEEDED(IMFMediaBuffer_QueryInterface(omb, &G_IID_IMF2DBuffer, (void **)&b2d)) && b2d) {
                                    if (SUCCEEDED(IMF2DBuffer_GetContiguousLength(b2d, &clen)) && clen > 0) (void)IMFMediaBuffer_SetCurrentLength(omb, clen);
                                    IMF2DBuffer_Release(b2d);
                                }
                                IMFSample *os = NULL;
                                if (SUCCEEDED(MFCreateSample(&os)) && os) {
                                    IMFSample_AddBuffer(os, omb);
                                    IMFSample_SetSampleTime(os, t_hns);
                                    IMFSample_SetSampleDuration(os, frame_dur_hns);
                                    if (SUCCEEDED(IMFSinkWriter_WriteSample(writer, v_idx, os))) v_written++;
                                    IMFSample_Release(os);
                                }
                                IMFMediaBuffer_Release(omb);
                            }
                        }
                        ID3D11VideoProcessorOutputView_Release(ov);
                    }
                    ID3D11Texture2D_Release(cur_out);
                }
                if (has_any_audio) bb_ed_write_silence(writer, a_idx, t_hns, t_hns + frame_dur_hns, exp_mx);
                if (pct_out) {
                    LONG p = (LONG)((t_hns * 100LL) / total_out_hns);
                    if (p < 0) p = 0; if (p > 99) p = 99;
                    InterlockedExchange(pct_out, p);
                }
                t_hns += frame_dur_hns;
            }
        }
        for (uint32_t i = 0; i < nsl; i++) {
            if (slots[i].sr) IMFSourceReader_Release(slots[i].sr);
            if (slots[i].last_tex) ID3D11Texture2D_Release(slots[i].last_tex);
        }
        free(slots);
        }
    } else
    for (uint32_t si = 0; si < seg_count && (!cancel_flag || InterlockedCompareExchange(cancel_flag, 0, 0) == 0); si++) {
        const GSeg *sg = (const GSeg *)((const uint8_t *)segs_void + (size_t)si * seg_stride);
        /* Fill exact black NV12 gap frames (+ interleaved Audio 1..4!) before explicit start_ms. */
        if (sg->has_start && (int64_t)sg->start_ms * 10000LL > timeline_off_hns) {
            int64_t gap_end = (int64_t)sg->start_ms * 10000LL;
            DWORD nv12_sz = (ow * oh * 3u) / 2u;
            while (timeline_off_hns < gap_end && (!cancel_flag || InterlockedCompareExchange(cancel_flag, 0, 0) == 0)) {
                IMFMediaBuffer *gmb = NULL;
                if (SUCCEEDED(MFCreateMemoryBuffer(nv12_sz, &gmb)) && gmb) {
                    BYTE *gp = NULL;
                    if (SUCCEEDED(IMFMediaBuffer_Lock(gmb, &gp, NULL, NULL)) && gp) {
                        memset(gp, 16, (size_t)ow * oh);
                        memset(gp + (size_t)ow * oh, 128, (size_t)ow * oh / 2u);
                        IMFMediaBuffer_Unlock(gmb);
                        IMFMediaBuffer_SetCurrentLength(gmb, nv12_sz);
                        IMFSample *gs = NULL;
                        if (SUCCEEDED(MFCreateSample(&gs)) && gs) {
                            IMFSample_AddBuffer(gs, gmb);
                            IMFSample_SetSampleTime(gs, timeline_off_hns);
                            IMFSample_SetSampleDuration(gs, frame_dur_hns);
                            if (SUCCEEDED(IMFSinkWriter_WriteSample(writer, v_idx, gs))) v_written++;
                            IMFSample_Release(gs);
                        }
                    }
                    IMFMediaBuffer_Release(gmb);
                }
                if (has_any_audio) bb_ed_write_silence(writer, a_idx, timeline_off_hns, timeline_off_hns + frame_dur_hns, exp_mx);
                timeline_off_hns += frame_dur_hns;
            }
            timeline_off_hns = gap_end;
        }
        uint32_t disp_w = 0, disp_h = 0, sfps = 0; uint64_t sdur = 0;
        IMFSourceReader *sr = gpu_open_nv12_reader(sg->src, dm, &disp_w, &disp_h, &sfps, &sdur);
        if (!sr) {
            open_fail = (v_written == 0) ? -100 : -9;
            break;
        }
        int seg_audio = has_any_audio && !sg->muted && sg->speed_pct == 100u;
        if (seg_audio) {
            IMFMediaType *ain = NULL; MFCreateMediaType(&ain);
            IMFMediaType_SetGUID(ain, &G_MF_MT_MAJOR_TYPE, &G_MFMediaType_Audio);
            IMFMediaType_SetGUID(ain, &G_MF_MT_SUBTYPE, &G_MFAudioFormat_PCM);
            IMFMediaType_SetUINT32(ain, &G_MF_MT_AUDIO_NCHAN, 2u);
            IMFMediaType_SetUINT32(ain, &G_MF_MT_AUDIO_SRATE, 48000u);
            IMFMediaType_SetUINT32(ain, &G_MF_MT_AUDIO_BPS, 16u);
            IMFMediaType_SetUINT32(ain, &G_MF_MT_AUDIO_BLOCKALG, 4u);
            IMFMediaType_SetUINT32(ain, &G_MF_MT_AUDIO_AVG_BPS, 192000u);
            if (SUCCEEDED(IMFSourceReader_SetCurrentMediaType(sr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, ain))) {
                (void)IMFSourceReader_SetStreamSelection(sr, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
            } else { seg_audio = 0; }
            IMFMediaType_Release(ain);
        }

        uint64_t end_ms = sg->is_still
            ? ((sg->out_ms > sg->in_ms) ? sg->out_ms : (sg->in_ms + 3000u))
            : ((sg->out_ms > sg->in_ms && sg->out_ms <= sdur) ? sg->out_ms : sdur);
        int64_t in_hns = (int64_t)sg->in_ms * 10000LL;
        int64_t out_hns = (int64_t)end_ms * 10000LL;
        uint32_t sp = sg->speed_pct >= 25u ? sg->speed_pct : 100u;
        int64_t seg_out_dur_hns = sg->is_still ? (out_hns - in_hns) : (((out_hns - in_hns) * 100LL) / (int64_t)sp);
        uint64_t seg_dur_ms = (seg_out_dur_hns > 0) ? (uint64_t)(seg_out_dur_hns / 10000LL) : 100u;

        PROPVARIANT pos; PropVariantInit(&pos); pos.vt = VT_I8; pos.hVal.QuadPart = in_hns;
        (void)IMFSourceReader_SetCurrentPosition(sr, &GUID_NULL, &pos);
        PropVariantClear(&pos);

        DWORD src_v_idx = (DWORD)-1, src_a_idx = (DWORD)-1;
        for (DWORD k = 0; k < 8u; k++) {
            IMFMediaType *smt = NULL;
            if (FAILED(IMFSourceReader_GetCurrentMediaType(sr, k, &smt)) || !smt) continue;
            GUID maj; ZeroMemory(&maj, sizeof(maj));
            if (SUCCEEDED(IMFMediaType_GetGUID(smt, &G_MF_MT_MAJOR_TYPE, &maj))) {
                if (src_v_idx == (DWORD)-1 && IsEqualGUID(&maj, &G_MFMediaType_Video)) src_v_idx = k;
                else if (src_a_idx == (DWORD)-1 && IsEqualGUID(&maj, &G_MFMediaType_Audio)) src_a_idx = k;
            }
            IMFMediaType_Release(smt);
        }
        if (src_a_idx == (DWORD)-1 || sg->is_still) seg_audio = 0;

        /* Interleave exact PCM silence (+ Audio 2..4!) with video frames inside the loop. */
        int64_t next_sil_hns = timeline_off_hns;

        if (sg->is_still && src_v_idx != (DWORD)-1) {
            ID3D11Texture2D *still_tex = NULL; uint32_t st_w = 0, st_h = 0;
            for (int tr = 0; tr < 200 && !still_tex && (!cancel_flag || InterlockedCompareExchange(cancel_flag, 0, 0) == 0); tr++) {
                DWORD flags = 0; LONGLONG ts = 0; IMFSample *samp = NULL;
                if (FAILED(IMFSourceReader_ReadSample(sr, src_v_idx, 0, NULL, &flags, &ts, &samp))) break;
                if (flags & MF_SOURCE_READERF_ENDOFSTREAM) { if (samp) IMFSample_Release(samp); break; }
                if (!samp) continue;
                if (ts + frame_dur_hns < in_hns) { IMFSample_Release(samp); continue; }
                IMFMediaBuffer *mb = NULL;
                if (SUCCEEDED(IMFSample_GetBufferByIndex(samp, 0, &mb)) && mb) {
                    IMFDXGIBuffer *db = NULL;
                    if (SUCCEEDED(IMFMediaBuffer_QueryInterface(mb, &G_IID_IMFDXGIBuffer, (void **)&db)) && db) {
                        ID3D11Texture2D *itex = NULL; UINT isub = 0;
                        if (SUCCEEDED(IMFDXGIBuffer_GetResource(db, &G_IID_ID3D11Texture2D, (void **)&itex)) && itex) {
                            (void)IMFDXGIBuffer_GetSubresourceIndex(db, &isub);
                            D3D11_TEXTURE2D_DESC itd; ZeroMemory(&itd, sizeof(itd));
                            ID3D11Texture2D_GetDesc(itex, &itd);
                            D3D11_TEXTURE2D_DESC cd; ZeroMemory(&cd, sizeof(cd));
                            cd.Width = itd.Width; cd.Height = itd.Height; cd.MipLevels = 1; cd.ArraySize = 1;
                            cd.Format = DXGI_FORMAT_NV12; cd.SampleDesc.Count = 1;
                            cd.Usage = D3D11_USAGE_DEFAULT; cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                            if (SUCCEEDED(ID3D11Device_CreateTexture2D(dev, &cd, NULL, &still_tex)) && still_tex) {
                                ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)still_tex, 0, 0, 0, 0, (ID3D11Resource *)itex, isub, NULL);
                                st_w = itd.Width; st_h = itd.Height;
                            }
                            ID3D11Texture2D_Release(itex);
                        }
                        IMFDXGIBuffer_Release(db);
                    }
                    IMFMediaBuffer_Release(mb);
                }
                IMFSample_Release(samp);
            }
            if (still_tex) {
                if (!vp || vp_iw != st_w || vp_ih != st_h) {
                    if (vp) { ID3D11VideoProcessor_Release(vp); vp = NULL; }
                    if (vpe) { ID3D11VideoProcessorEnumerator_Release(vpe); vpe = NULL; }
                    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd; ZeroMemory(&cd, sizeof(cd));
                    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
                    cd.InputWidth = st_w; cd.InputHeight = st_h; cd.OutputWidth = ow; cd.OutputHeight = oh;
                    cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
                    if (SUCCEEDED(ID3D11VideoDevice_CreateVideoProcessorEnumerator(vdev, &cd, &vpe)) && vpe) {
                        (void)ID3D11VideoDevice_CreateVideoProcessor(vdev, vpe, 0, &vp);
                        vp_iw = st_w; vp_ih = st_h;
                    }
                }
                int64_t cur_pts = timeline_off_hns;
                while (vp && vpe && cur_pts < timeline_off_hns + seg_out_dur_hns && (!cancel_flag || InterlockedCompareExchange(cancel_flag, 0, 0) == 0)) {
                    uint64_t loc_ms = (uint64_t)((cur_pts - timeline_off_hns) / 10000LL);
                    float alpha = bb_ed_fade_alpha(loc_ms, seg_dur_ms, sg->fade_in_ms, sg->fade_out_ms, sg->fade_curve);
                    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd; ZeroMemory(&ivd, sizeof(ivd));
                    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd; ZeroMemory(&ovd, sizeof(ovd));
                    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                    ID3D11Texture2D *cur_out = NULL;
                    if (FAILED(ID3D11Device_CreateTexture2D(dev, &otd, NULL, &cur_out)) || !cur_out) {
                        cur_out = out_nv12[v_written & (NV12_RING - 1)];
                        ID3D11Texture2D_AddRef(cur_out);
                    }
                    ID3D11VideoProcessorInputView *iv = NULL; ID3D11VideoProcessorOutputView *ov = NULL;
                    if (SUCCEEDED(ID3D11VideoDevice_CreateVideoProcessorInputView(vdev, (ID3D11Resource *)still_tex, vpe, &ivd, &iv)) &&
                        SUCCEEDED(ID3D11VideoDevice_CreateVideoProcessorOutputView(vdev, (ID3D11Resource *)cur_out, vpe, &ovd, &ov))) {
                        ID3D11VideoContext_VideoProcessorSetStreamAutoProcessingMode(vctx, vp, 0, FALSE);
                        uint32_t t = sg->turns & 3u;
                        RECT sr_rc, dr_rc;
                        gp_calc_sizing_rects(disp_w, disp_h, sg->cx_m, sg->cy_m, sg->cw_m, sg->ch_m, t, ow, oh, sg->sizing, &sr_rc, &dr_rc);
                        RECT tg_rc = { 0, 0, (LONG)ow, (LONG)oh };
                        D3D11_VIDEO_COLOR bcol; ZeroMemory(&bcol, sizeof(bcol)); bcol.RGBA.A = 1.0f;
                        D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs; ZeroMemory(&cs, sizeof(cs));
                        cs.YCbCr_Matrix = 1; cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
                        if (mt) ID3D11Multithread_Enter(mt);
                        ID3D11VideoContext_VideoProcessorSetOutputBackgroundColor(vctx, vp, FALSE, &bcol);
                        ID3D11VideoContext_VideoProcessorSetStreamColorSpace(vctx, vp, 0, &cs);
                        ID3D11VideoContext_VideoProcessorSetOutputColorSpace(vctx, vp, &cs);
                        ID3D11VideoContext_VideoProcessorSetStreamSourceRect(vctx, vp, 0, TRUE, &sr_rc);
                        ID3D11VideoContext_VideoProcessorSetStreamDestRect(vctx, vp, 0, TRUE, &dr_rc);
                        ID3D11VideoContext_VideoProcessorSetOutputTargetRect(vctx, vp, TRUE, &tg_rc);
                        ID3D11VideoContext_VideoProcessorSetStreamRotation(vctx, vp, 0, t != 0u, (D3D11_VIDEO_PROCESSOR_ROTATION)t);
                        ID3D11VideoContext_VideoProcessorSetStreamAlpha(vctx, vp, 0, alpha < 0.998f, alpha);
                        {
                            ID3D11VideoContext1 *vc1 = NULL;
                            if (SUCCEEDED(ID3D11VideoContext_QueryInterface(vctx, &G_IID_ID3D11VideoContext1, (void **)&vc1)) && vc1) {
                                ID3D11VideoContext1_VideoProcessorSetStreamMirror(vc1, vp, 0, sg->flip_x != 0u, sg->flip_x != 0u, FALSE);
                                ID3D11VideoContext1_Release(vc1);
                            }
                        }
                        D3D11_VIDEO_PROCESSOR_STREAM st; ZeroMemory(&st, sizeof(st)); st.Enable = TRUE; st.pInputSurface = iv;
                        HRESULT blt_hr = ID3D11VideoContext_VideoProcessorBlt(vctx, vp, ov, 0, 1, &st);
                        if (mt) ID3D11Multithread_Leave(mt);
                        if (SUCCEEDED(blt_hr)) {
                            IMFMediaBuffer *omb = NULL;
                            if (SUCCEEDED(MFCreateDXGISurfaceBuffer(&G_IID_ID3D11Texture2D, (IUnknown *)cur_out, 0, FALSE, &omb)) && omb) {
                                IMF2DBuffer *b2d = NULL; DWORD clen = 0;
                                if (SUCCEEDED(IMFMediaBuffer_QueryInterface(omb, &G_IID_IMF2DBuffer, (void **)&b2d)) && b2d) {
                                    if (SUCCEEDED(IMF2DBuffer_GetContiguousLength(b2d, &clen)) && clen > 0) (void)IMFMediaBuffer_SetCurrentLength(omb, clen);
                                    IMF2DBuffer_Release(b2d);
                                }
                                IMFSample *os = NULL;
                                if (SUCCEEDED(MFCreateSample(&os)) && os) {
                                    IMFSample_AddBuffer(os, omb);
                                    IMFSample_SetSampleTime(os, cur_pts);
                                    IMFSample_SetSampleDuration(os, frame_dur_hns);
                                    if (SUCCEEDED(IMFSinkWriter_WriteSample(writer, v_idx, os))) v_written++;
                                    IMFSample_Release(os);
                                }
                                IMFMediaBuffer_Release(omb);
                            }
                        }
                    }
                    if (iv) ID3D11VideoProcessorInputView_Release(iv);
                    if (ov) ID3D11VideoProcessorOutputView_Release(ov);
                    ID3D11Texture2D_Release(cur_out);
                    if (has_any_audio) bb_ed_write_silence(writer, a_idx, cur_pts, cur_pts + frame_dur_hns, exp_mx);
                    if (pct_out) {
                        LONG p = (LONG)((cur_pts * 100LL) / total_out_hns);
                        if (p < 0) p = 0; if (p > 99) p = 99;
                        InterlockedExchange(pct_out, p);
                    }
                    cur_pts += frame_dur_hns;
                }
                ID3D11Texture2D_Release(still_tex);
            }
            timeline_off_hns += seg_out_dur_hns;
            IMFSourceReader_Release(sr);
            continue;
        }

        int v_done = (src_v_idx == (DWORD)-1), a_done = !seg_audio;
        int64_t last_out_v = -1;
        int64_t next_v_pts = timeline_off_hns;
        int null_streak = 0;
        while ((!v_done || !a_done) && (!cancel_flag || InterlockedCompareExchange(cancel_flag, 0, 0) == 0)) {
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
                IMFSample_Release(samp); continue;
            }
            int64_t scaled_pts = timeline_off_hns + ((ts - in_hns) * 100LL) / (int64_t)sp;
            if (sidx == src_v_idx) {
                /* Resample cleanly when source FPS > output ofps (prevents overlapping durations!). */
                if (scaled_pts <= last_out_v || scaled_pts + (frame_dur_hns / 4LL) < next_v_pts) {
                    IMFSample_Release(samp); continue;
                }
                IMFMediaBuffer *mb = NULL;
                if (SUCCEEDED(IMFSample_GetBufferByIndex(samp, 0, &mb)) && mb) {
                    IMFDXGIBuffer *db = NULL;
                    if (SUCCEEDED(IMFMediaBuffer_QueryInterface(mb, &G_IID_IMFDXGIBuffer, (void **)&db)) && db) {
                        ID3D11Texture2D *in_tex = NULL; UINT in_sub = 0;
                        if (SUCCEEDED(IMFDXGIBuffer_GetResource(db, &G_IID_ID3D11Texture2D, (void **)&in_tex)) && in_tex) {
                            (void)IMFDXGIBuffer_GetSubresourceIndex(db, &in_sub);
                            D3D11_TEXTURE2D_DESC itd; ZeroMemory(&itd, sizeof(itd));
                            ID3D11Texture2D_GetDesc(in_tex, &itd);
                            if (!vp || vp_iw < itd.Width || vp_ih < itd.Height) {
                                if (vp) { ID3D11VideoProcessor_Release(vp); vp = NULL; }
                                if (vpe) { ID3D11VideoProcessorEnumerator_Release(vpe); vpe = NULL; }
                                uint32_t nw = itd.Width > vp_iw ? itd.Width : vp_iw;
                                uint32_t nh = itd.Height > vp_ih ? itd.Height : vp_ih;
                                D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd; ZeroMemory(&cd, sizeof(cd));
                                cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
                                cd.InputWidth = nw; cd.InputHeight = nh;
                                cd.OutputWidth = ow; cd.OutputHeight = oh;
                                cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
                                if (SUCCEEDED(ID3D11VideoDevice_CreateVideoProcessorEnumerator(vdev, &cd, &vpe)) && vpe) {
                                    (void)ID3D11VideoDevice_CreateVideoProcessor(vdev, vpe, 0, &vp);
                                    vp_iw = nw; vp_ih = nh;
                                }
                            }
                            if (vp && vpe) {
                                D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd; ZeroMemory(&ivd, sizeof(ivd));
                                ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                                ivd.Texture2D.ArraySlice = in_sub;
                                D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd; ZeroMemory(&ovd, sizeof(ovd));
                                ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                                /* Per-frame NV12 texture eliminates async NVENC ring-slot overwrite race! */
                                ID3D11Texture2D *cur_out = NULL;
                                if (FAILED(ID3D11Device_CreateTexture2D(dev, &otd, NULL, &cur_out)) || !cur_out) {
                                    cur_out = out_nv12[v_written & (NV12_RING - 1)];
                                    ID3D11Texture2D_AddRef(cur_out);
                                }
                                ID3D11VideoProcessorInputView *iv = NULL;
                                ID3D11VideoProcessorOutputView *ov = NULL;
                                if (SUCCEEDED(ID3D11VideoDevice_CreateVideoProcessorInputView(vdev, (ID3D11Resource *)in_tex, vpe, &ivd, &iv)) &&
                                    SUCCEEDED(ID3D11VideoDevice_CreateVideoProcessorOutputView(vdev, (ID3D11Resource *)cur_out, vpe, &ovd, &ov))) {
                                    ID3D11VideoContext_VideoProcessorSetStreamAutoProcessingMode(vctx, vp, 0, FALSE);
                                    uint32_t t = sg->turns & 3u;
                                    RECT sr_rc, dr_rc;
                                    gp_calc_sizing_rects(disp_w, disp_h, sg->cx_m, sg->cy_m, sg->cw_m, sg->ch_m, t, ow, oh, sg->sizing, &sr_rc, &dr_rc);
                                    RECT tg_rc = { 0, 0, (LONG)ow, (LONG)oh };
                                    D3D11_VIDEO_COLOR bcol; ZeroMemory(&bcol, sizeof(bcol)); bcol.RGBA.A = 1.0f;
                                    if (mt) ID3D11Multithread_Enter(mt);
                                    ID3D11VideoContext_VideoProcessorSetOutputBackgroundColor(vctx, vp, FALSE, &bcol);
                                    D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs; ZeroMemory(&cs, sizeof(cs));
                                    cs.YCbCr_Matrix = 1; cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
                                    ID3D11VideoContext_VideoProcessorSetStreamColorSpace(vctx, vp, 0, &cs);
                                    ID3D11VideoContext_VideoProcessorSetOutputColorSpace(vctx, vp, &cs);
                                    ID3D11VideoContext_VideoProcessorSetStreamSourceRect(vctx, vp, 0, TRUE, &sr_rc);
                                    ID3D11VideoContext_VideoProcessorSetStreamDestRect(vctx, vp, 0, TRUE, &dr_rc);
                                    ID3D11VideoContext_VideoProcessorSetOutputTargetRect(vctx, vp, TRUE, &tg_rc);
                                    ID3D11VideoContext_VideoProcessorSetStreamRotation(vctx, vp, 0, t != 0u, (D3D11_VIDEO_PROCESSOR_ROTATION)t);
                                    ID3D11VideoContext_VideoProcessorSetStreamFrameFormat(vctx, vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
                                    ID3D11VideoContext_VideoProcessorSetStreamOutputRate(vctx, vp, 0, D3D11_VIDEO_PROCESSOR_OUTPUT_RATE_NORMAL, FALSE, NULL);
                                    {
                                        uint64_t loc_ms = (scaled_pts > timeline_off_hns) ? (uint64_t)((scaled_pts - timeline_off_hns) / 10000LL) : 0u;
                                        float alpha = bb_ed_fade_alpha(loc_ms, seg_dur_ms, sg->fade_in_ms, sg->fade_out_ms, sg->fade_curve);
                                        ID3D11VideoContext_VideoProcessorSetStreamAlpha(vctx, vp, 0, alpha < 0.998f, alpha);
                                    }
                                    {
                                        ID3D11VideoContext1 *vc1 = NULL;
                                        if (SUCCEEDED(ID3D11VideoContext_QueryInterface(vctx, &G_IID_ID3D11VideoContext1, (void **)&vc1)) && vc1) {
                                            ID3D11VideoContext1_VideoProcessorSetStreamMirror(vc1, vp, 0, sg->flip_x != 0u, sg->flip_x != 0u, FALSE);
                                            ID3D11VideoContext1_Release(vc1);
                                        }
                                    }
                                    D3D11_VIDEO_PROCESSOR_STREAM st; ZeroMemory(&st, sizeof(st)); st.Enable = TRUE; st.pInputSurface = iv;
                                    HRESULT blt_hr = ID3D11VideoContext_VideoProcessorBlt(vctx, vp, ov, 0, 1, &st);
                                    if (SUCCEEDED(blt_hr) && si > 0u && last_out_v < 0) {
                                        ID3D11DeviceContext_Flush(ctx);
                                    }
                                    if (mt) ID3D11Multithread_Leave(mt);
                                    if (SUCCEEDED(blt_hr)) {
                                        /* Force NVENC to emit a clean IDR keyframe on every clip cut (si > 0). */
                                        if (si > 0u && last_out_v < 0) {
                                            if (v_codec_api) {
                                                VARIANT vk; VariantInit(&vk); vk.vt = VT_UI4; vk.ulVal = 1u;
                                                (void)v_codec_api->lpVtbl->SetValue(v_codec_api, &G_CODECAPI_ForceKeyFrame, &vk);
                                            }
                                        }
                                        IMFMediaBuffer *omb = NULL;
                                        if (SUCCEEDED(MFCreateDXGISurfaceBuffer(&G_IID_ID3D11Texture2D, (IUnknown *)cur_out, 0, FALSE, &omb)) && omb) {
                                            IMF2DBuffer *b2d = NULL; DWORD clen = 0;
                                            if (SUCCEEDED(IMFMediaBuffer_QueryInterface(omb, &G_IID_IMF2DBuffer, (void **)&b2d)) && b2d) {
                                                if (SUCCEEDED(IMF2DBuffer_GetContiguousLength(b2d, &clen)) && clen > 0) (void)IMFMediaBuffer_SetCurrentLength(omb, clen);
                                                IMF2DBuffer_Release(b2d);
                                            }
                                            IMFSample *os = NULL;
                                            if (SUCCEEDED(MFCreateSample(&os)) && os) {
                                                IMFSample_AddBuffer(os, omb);
                                                IMFSample_SetSampleTime(os, scaled_pts);
                                                IMFSample_SetSampleDuration(os, frame_dur_hns);
                                                if (si > 0u && last_out_v < 0) {
                                                    (void)IMFSample_SetUINT32(os, &G_MFSampleExt_Discont, 1u);
                                                }
                                                if (SUCCEEDED(IMFSinkWriter_WriteSample(writer, v_idx, os))) {
                                                    v_written++; last_out_v = scaled_pts;
                                                    next_v_pts = scaled_pts + frame_dur_hns;
                                                }
                                                IMFSample_Release(os);
                                            }
                                            IMFMediaBuffer_Release(omb);
                                        }
                                    }
                                }
                                if (iv) ID3D11VideoProcessorInputView_Release(iv);
                                if (ov) ID3D11VideoProcessorOutputView_Release(ov);
                                ID3D11Texture2D_Release(cur_out);
                            }
                            ID3D11Texture2D_Release(in_tex);
                        }
                        IMFDXGIBuffer_Release(db);
                    }
                    IMFMediaBuffer_Release(mb);
                }
                if (pct_out) {
                    LONG p = (LONG)((scaled_pts * 100LL) / total_out_hns);
                    if (p < 0) p = 0; if (p > 99) p = 99;
                    InterlockedExchange(pct_out, p);
                }
                if (has_any_audio && !seg_audio && scaled_pts + frame_dur_hns > next_sil_hns) {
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
        if (has_any_audio && !seg_audio && timeline_off_hns + seg_out_dur_hns > next_sil_hns && (!cancel_flag || InterlockedCompareExchange(cancel_flag, 0, 0) == 0)) {
            bb_ed_write_silence(writer, a_idx, next_sil_hns, timeline_off_hns + seg_out_dur_hns, exp_mx);
        }
        timeline_off_hns += seg_out_dur_hns;
        IMFSourceReader_Release(sr);
    }

    if (v_codec_api) { v_codec_api->lpVtbl->Release(v_codec_api); v_codec_api = NULL; }
    if (vp) ID3D11VideoProcessor_Release(vp);
    if (vpe) ID3D11VideoProcessorEnumerator_Release(vpe);
    for (int r = 0; r < NV12_RING; r++) ID3D11Texture2D_Release(out_nv12[r]);

    if (cancel_flag && InterlockedCompareExchange(cancel_flag, 0, 0) != 0) {
        IMFSinkWriter_Release(writer); DeleteFileW(tmp_w); rc = 1;
    } else if (open_fail != 0) {
        IMFSinkWriter_Release(writer); DeleteFileW(tmp_w); rc = open_fail;
    } else if (v_written == 0) {
        IMFSinkWriter_Release(writer); DeleteFileW(tmp_w); rc = -100;
    } else {
        hr = IMFSinkWriter_Finalize(writer);
        IMFSinkWriter_Release(writer);
        if (SUCCEEDED(hr) && MoveFileExW(tmp_w, dst_w, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            rc = 0;
            if (pct_out) InterlockedExchange(pct_out, 100);
        } else {
            DeleteFileW(tmp_w); rc = -8;
        }
    }
gpu_exp_cleanup:
    bb_ed_exp_mixer_close(exp_mx);
    if (vctx) ID3D11VideoContext_Release(vctx);
    if (vdev) ID3D11VideoDevice_Release(vdev);
    if (dm) IMFDXGIDeviceManager_Release(dm);
    if (mt) ID3D11Multithread_Release(mt);
    if (ctx) ID3D11DeviceContext_Release(ctx);
    if (dev) ID3D11Device_Release(dev);
    return rc;
}
