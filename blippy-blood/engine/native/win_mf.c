#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <windows.h>
#include <objbase.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Stateful single-thread Media Foundation encoder wrappers:
//   - AAC audio encoder (PCM 16-bit -> raw AAC, payload type 0)
//   - H.264 video encoder fallback (NV12 D3D11 texture -> Annex-B H.264, HW with SW fallback)
// Call open/push|encode/finish|read_seq_header/copy_*/close from the same owner thread.

#define MAX_STREAM_CHANGES 4
#define MAX_NOTACCEPTING_RETRIES 4
#define DEFAULT_OUT_BUF_SIZE 8192u
#define H264_ENC_BASE_CAP (256u * 1024u)
#define H264_ENC_SHRINK_THRESHOLD (512u * 1024u)
#define H264_ASYNC_TIMEOUT_MS 500ULL

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800u
#endif

typedef HRESULT (STDAPICALLTYPE *PFN_MFStartup)(ULONG version, DWORD flags);
typedef HRESULT (STDAPICALLTYPE *PFN_MFShutdown)(void);
typedef HRESULT (STDAPICALLTYPE *PFN_MFTEnumEx)(
    GUID category, UINT32 flags,
    const MFT_REGISTER_TYPE_INFO *input_type,
    const MFT_REGISTER_TYPE_INFO *output_type,
    IMFActivate ***ppp_activate, UINT32 *pc_activate);
typedef HRESULT (STDAPICALLTYPE *PFN_MFCreateMediaType)(IMFMediaType **pp_type);
typedef HRESULT (STDAPICALLTYPE *PFN_MFCreateSample)(IMFSample **pp_sample);
typedef HRESULT (STDAPICALLTYPE *PFN_MFCreateMemoryBuffer)(DWORD max_len, IMFMediaBuffer **pp_buf);
typedef HRESULT (STDAPICALLTYPE *PFN_MFCreateAlignedMemoryBuffer)(
    DWORD max_len, DWORD alignment, IMFMediaBuffer **pp_buf);
typedef HRESULT (STDAPICALLTYPE *PFN_MFCreateDXGIDeviceManager)(
    UINT *reset_token, IMFDXGIDeviceManager **pp_device_mgr);
typedef HRESULT (STDAPICALLTYPE *PFN_MFCreateDXGISurfaceBuffer)(
    REFIID riid, IUnknown *punk_surface, UINT subresource_index,
    BOOL bottom_up_when_linear, IMFMediaBuffer **pp_buf);

typedef struct {
    PFN_MFStartup MFStartup;
    PFN_MFShutdown MFShutdown;
    PFN_MFTEnumEx MFTEnumEx;
    PFN_MFCreateMediaType MFCreateMediaType;
    PFN_MFCreateSample MFCreateSample;
    PFN_MFCreateMemoryBuffer MFCreateMemoryBuffer;
    PFN_MFCreateAlignedMemoryBuffer MFCreateAlignedMemoryBuffer;
    PFN_MFCreateDXGIDeviceManager MFCreateDXGIDeviceManager;
    PFN_MFCreateDXGISurfaceBuffer MFCreateDXGISurfaceBuffer;
} MfPlatApi;

static SRWLOCK g_mf_lock = SRWLOCK_INIT;
static HMODULE g_mfplat = NULL;
static uint32_t g_mf_refs = 0;
static MfPlatApi g_mf_api;

static int load_proc(HMODULE mod, const char *name, void *out_fn) {
    FARPROC p = GetProcAddress(mod, name);
    if (!p) {
        return -1;
    }
    memcpy(out_fn, &p, sizeof(p));
    return 0;
}

static int acquire_mfplat(MfPlatApi *out_api) {
    if (!out_api) {
        return -1;
    }
    AcquireSRWLockExclusive(&g_mf_lock);
    if (g_mf_refs > 0) {
        if (g_mf_refs == UINT32_MAX) {
            ReleaseSRWLockExclusive(&g_mf_lock);
            return -1;
        }
        g_mf_refs++;
        *out_api = g_mf_api;
        ReleaseSRWLockExclusive(&g_mf_lock);
        return 0;
    }

    HMODULE mod = LoadLibraryExW(L"mfplat.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) {
        ReleaseSRWLockExclusive(&g_mf_lock);
        return -1;
    }

    MfPlatApi api;
    ZeroMemory(&api, sizeof(api));
    if (load_proc(mod, "MFStartup", &api.MFStartup) != 0 ||
        load_proc(mod, "MFShutdown", &api.MFShutdown) != 0 ||
        load_proc(mod, "MFTEnumEx", &api.MFTEnumEx) != 0 ||
        load_proc(mod, "MFCreateMediaType", &api.MFCreateMediaType) != 0 ||
        load_proc(mod, "MFCreateSample", &api.MFCreateSample) != 0 ||
        load_proc(mod, "MFCreateMemoryBuffer", &api.MFCreateMemoryBuffer) != 0 ||
        load_proc(mod, "MFCreateAlignedMemoryBuffer", &api.MFCreateAlignedMemoryBuffer) != 0) {
        ReleaseSRWLockExclusive(&g_mf_lock);
        FreeLibrary(mod);
        return -1;
    }
    // Optional DXGI helpers for HW H.264 MFT (absent on older systems -> SW fallback).
    (void)load_proc(mod, "MFCreateDXGIDeviceManager", &api.MFCreateDXGIDeviceManager);
    (void)load_proc(mod, "MFCreateDXGISurfaceBuffer", &api.MFCreateDXGISurfaceBuffer);

    g_mfplat = mod;
    g_mf_api = api;
    g_mf_refs = 1u;
    *out_api = api;
    ReleaseSRWLockExclusive(&g_mf_lock);
    return 0;
}

static void release_mfplat(void) {
    HMODULE mod_to_free = NULL;
    AcquireSRWLockExclusive(&g_mf_lock);
    if (g_mf_refs > 0) {
        g_mf_refs--;
        if (g_mf_refs == 0) {
            mod_to_free = g_mfplat;
            g_mfplat = NULL;
            ZeroMemory(&g_mf_api, sizeof(g_mf_api));
        }
    }
    ReleaseSRWLockExclusive(&g_mf_lock);
    if (mod_to_free) {
        FreeLibrary(mod_to_free);
    }
}

typedef struct {
    MfPlatApi mf;
    IMFTransform *mft;
    MFT_OUTPUT_STREAM_INFO out_info;
    DWORD in_id;
    DWORD out_id;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t out_avg_bytes;
    int com_init;
    int mf_loaded;
    int mf_started;
    int finished;

    // Reusable input/output buffers & samples (open uses MFT_ENUM_FLAG_SYNCMFT).
    IMFMediaBuffer *in_buf;
    IMFSample *in_sample;
    DWORD in_buf_cap;
    IMFMediaBuffer *out_buf;
    IMFSample *out_sample;
    DWORD out_buf_cap;
    DWORD out_buf_align;

    uint8_t *data;
    size_t data_len;
    size_t data_cap;

    uint64_t *offsets;
    uint64_t *lengths;
    size_t count;
    size_t meta_cap;
} MfAacSession;

static int reserve_bytes(MfAacSession *s, size_t add) {
    if (add == 0) {
        return 0;
    }
    if (add > SIZE_MAX - s->data_len) {
        return -1;
    }
    size_t need = s->data_len + add;
    if (need <= s->data_cap) {
        return 0;
    }
    size_t cap = s->data_cap > 0 ? s->data_cap : 4096u;
    while (cap < need) {
        if (cap > SIZE_MAX / 2u) {
            cap = need;
            break;
        }
        cap *= 2u;
    }
    uint8_t *p = (uint8_t *)realloc(s->data, cap);
    if (!p) {
        return -1;
    }
    s->data = p;
    s->data_cap = cap;
    return 0;
}

static int reserve_meta(MfAacSession *s, size_t add) {
    if (add == 0) {
        return 0;
    }
    if (add > SIZE_MAX - s->count) {
        return -1;
    }
    size_t need = s->count + add;
    if (need <= s->meta_cap) {
        return 0;
    }
    size_t cap = s->meta_cap > 0 ? s->meta_cap : 64u;
    while (cap < need) {
        if (cap > SIZE_MAX / 2u) {
            cap = need;
            break;
        }
        cap *= 2u;
    }
    if (cap > SIZE_MAX / sizeof(uint64_t)) {
        return -1;
    }
    uint64_t *offs = (uint64_t *)realloc(s->offsets, cap * sizeof(uint64_t));
    if (!offs) {
        return -1;
    }
    s->offsets = offs;
    uint64_t *lens = (uint64_t *)realloc(s->lengths, cap * sizeof(uint64_t));
    if (!lens) {
        return -1;
    }
    s->lengths = lens;
    s->meta_cap = cap;
    return 0;
}

static int append_frame(MfAacSession *s, const uint8_t *ptr, size_t len) {
    if (len == 0) {
        return 0;
    }
    if (!ptr) {
        return -1;
    }
    if (reserve_bytes(s, len) != 0) {
        return -1;
    }
    if (reserve_meta(s, 1u) != 0) {
        return -1;
    }
    uint64_t off = (uint64_t)s->data_len;
    memcpy(s->data + s->data_len, ptr, len);
    s->data_len += len;
    s->offsets[s->count] = off;
    s->lengths[s->count] = (uint64_t)len;
    s->count += 1u;
    return 0;
}

static int configure_mft(
    const MfPlatApi *mf,
    IMFTransform *mft, uint32_t sample_rate, uint32_t channels, uint32_t out_avg_bytes,
    DWORD *out_in_id, DWORD *out_out_id, MFT_OUTPUT_STREAM_INFO *out_info) {
    DWORD in_id = 0;
    DWORD out_id = 0;
    HRESULT hr = IMFTransform_GetStreamIDs(mft, 1, &in_id, 1, &out_id);
    if (FAILED(hr) && hr != E_NOTIMPL) {
        return -1;
    }

    uint32_t block_align = channels * 2u;
    uint32_t in_avg_bytes = sample_rate * block_align;

    IMFMediaType *in_type = NULL;
    IMFMediaType *out_type = NULL;
    int ok = 0;

    if (FAILED(mf->MFCreateMediaType(&in_type)) || !in_type) {
        goto done;
    }
    if (FAILED(IMFMediaType_SetGUID(in_type, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio)) ||
        FAILED(IMFMediaType_SetGUID(in_type, &MF_MT_SUBTYPE, &MFAudioFormat_PCM)) ||
        FAILED(IMFMediaType_SetUINT32(in_type, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16u)) ||
        FAILED(IMFMediaType_SetUINT32(in_type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, sample_rate)) ||
        FAILED(IMFMediaType_SetUINT32(in_type, &MF_MT_AUDIO_NUM_CHANNELS, channels)) ||
        FAILED(IMFMediaType_SetUINT32(in_type, &MF_MT_AUDIO_BLOCK_ALIGNMENT, block_align)) ||
        FAILED(IMFMediaType_SetUINT32(in_type, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, in_avg_bytes)) ||
        FAILED(IMFMediaType_SetUINT32(in_type, &MF_MT_ALL_SAMPLES_INDEPENDENT, 1u))) {
        goto done;
    }
    if (FAILED(IMFTransform_SetInputType(mft, in_id, in_type, 0))) {
        goto done;
    }

    if (FAILED(mf->MFCreateMediaType(&out_type)) || !out_type) {
        goto done;
    }
    if (FAILED(IMFMediaType_SetGUID(out_type, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio)) ||
        FAILED(IMFMediaType_SetGUID(out_type, &MF_MT_SUBTYPE, &MFAudioFormat_AAC)) ||
        FAILED(IMFMediaType_SetUINT32(out_type, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16u)) ||
        FAILED(IMFMediaType_SetUINT32(out_type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, sample_rate)) ||
        FAILED(IMFMediaType_SetUINT32(out_type, &MF_MT_AUDIO_NUM_CHANNELS, channels)) ||
        FAILED(IMFMediaType_SetUINT32(out_type, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, out_avg_bytes)) ||
        FAILED(IMFMediaType_SetUINT32(out_type, &MF_MT_AAC_PAYLOAD_TYPE, 0u))) {
        goto done;
    }
    if (FAILED(IMFTransform_SetOutputType(mft, out_id, out_type, 0))) {
        goto done;
    }

    ZeroMemory(out_info, sizeof(*out_info));
    if (FAILED(IMFTransform_GetOutputStreamInfo(mft, out_id, out_info))) {
        goto done;
    }
    if (FAILED(IMFTransform_ProcessMessage(mft, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0))) {
        goto done;
    }
    if (FAILED(IMFTransform_ProcessMessage(mft, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0))) {
        goto done;
    }

    *out_in_id = in_id;
    *out_out_id = out_id;
    ok = 1;

done:
    if (out_type) IMFMediaType_Release(out_type);
    if (in_type) IMFMediaType_Release(in_type);
    return ok ? 0 : -1;
}

static int try_renegotiate_output(MfAacSession *s) {
    IMFMediaType *chosen = NULL;
    IMFMediaType *fallback = NULL;
    for (DWORD i = 0; ; i++) {
        IMFMediaType *cand = NULL;
        HRESULT hr = IMFTransform_GetOutputAvailableType(s->mft, s->out_id, i, &cand);
        if (hr == MF_E_NO_MORE_TYPES || FAILED(hr) || !cand) {
            break;
        }
        GUID subtype;
        ZeroMemory(&subtype, sizeof(subtype));
        UINT32 sr = 0, ch = 0, payload = 0xFFFFFFFFu;
        if (SUCCEEDED(IMFMediaType_GetGUID(cand, &MF_MT_SUBTYPE, &subtype)) &&
            IsEqualGUID(&subtype, &MFAudioFormat_AAC)) {
            HRESULT hr_sr = IMFMediaType_GetUINT32(cand, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
            HRESULT hr_ch = IMFMediaType_GetUINT32(cand, &MF_MT_AUDIO_NUM_CHANNELS, &ch);
            HRESULT hr_pl = IMFMediaType_GetUINT32(cand, &MF_MT_AAC_PAYLOAD_TYPE, &payload);
            int rate_ch_ok = SUCCEEDED(hr_sr) && SUCCEEDED(hr_ch) &&
                             sr == s->sample_rate && ch == s->channels;
            int payload_ok = (SUCCEEDED(hr_pl) && payload == 0u) || (hr_pl == MF_E_ATTRIBUTENOTFOUND);
            if (rate_ch_ok && payload_ok) {
                chosen = cand;
                cand = NULL;
                break;
            }
            if (rate_ch_ok && !fallback) {
                fallback = cand;
                cand = NULL;
            }
        }
        if (cand) {
            IMFMediaType_Release(cand);
        }
    }

    IMFMediaType *use_type = chosen ? chosen : fallback;
    if (!use_type) {
        return -1;
    }
    int rc = -1;
    if (FAILED(IMFMediaType_SetUINT32(use_type, &MF_MT_AAC_PAYLOAD_TYPE, 0u))) {
        goto done;
    }
    if (FAILED(IMFMediaType_SetUINT32(use_type, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, s->out_avg_bytes))) {
        goto done;
    }
    if (FAILED(IMFTransform_SetOutputType(s->mft, s->out_id, use_type, 0))) {
        goto done;
    }
    ZeroMemory(&s->out_info, sizeof(s->out_info));
    if (FAILED(IMFTransform_GetOutputStreamInfo(s->mft, s->out_id, &s->out_info))) {
        goto done;
    }
    rc = 0;

done:
    if (chosen) IMFMediaType_Release(chosen);
    if (fallback) IMFMediaType_Release(fallback);
    return rc;
}

static int aac_ensure_out_sample(MfAacSession *s) {
    if ((s->out_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0u) {
        return 0;
    }
    DWORD need = (s->out_info.cbSize > 0u) ? s->out_info.cbSize : DEFAULT_OUT_BUF_SIZE;
    DWORD align = s->out_info.cbAlignment;
    if (s->out_sample && s->out_buf && need <= s->out_buf_cap && align == s->out_buf_align) {
        if (FAILED(IMFMediaBuffer_SetCurrentLength(s->out_buf, 0u))) {
            return -1;
        }
        return 0;
    }
    if (s->out_sample) { IMFSample_Release(s->out_sample); s->out_sample = NULL; }
    if (s->out_buf)    { IMFMediaBuffer_Release(s->out_buf); s->out_buf = NULL; }
    s->out_buf_cap = 0;
    s->out_buf_align = 0;

    IMFMediaBuffer *buf = NULL;
    HRESULT hr;
    if (align > 1u && (align & (align - 1u)) == 0u) {
        hr = s->mf.MFCreateAlignedMemoryBuffer(need, align - 1u, &buf);
    } else {
        hr = s->mf.MFCreateMemoryBuffer(need, &buf);
    }
    if (FAILED(hr) || !buf) {
        return -1;
    }
    IMFSample *sample = NULL;
    hr = s->mf.MFCreateSample(&sample);
    if (FAILED(hr) || !sample) {
        IMFMediaBuffer_Release(buf);
        return -1;
    }
    hr = IMFSample_AddBuffer(sample, buf);
    if (FAILED(hr)) {
        IMFMediaBuffer_Release(buf);
        IMFSample_Release(sample);
        return -1;
    }
    s->out_buf = buf;
    s->out_sample = sample;
    s->out_buf_cap = need;
    s->out_buf_align = align;
    return 0;
}

static int32_t drain_output(MfAacSession *s) {
    int stream_changes = 0;
    int empty_incomplete = 0;
    for (;;) {
        int mft_provides = (s->out_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0u;
        IMFSample *caller_sample = NULL;
        if (!mft_provides) {
            if (aac_ensure_out_sample(s) != 0) {
                return -12;
            }
            caller_sample = s->out_sample;
        }

        MFT_OUTPUT_DATA_BUFFER out_buf;
        ZeroMemory(&out_buf, sizeof(out_buf));
        out_buf.dwStreamID = s->out_id;
        out_buf.pSample = caller_sample;

        DWORD status = 0;
        HRESULT hr = IMFTransform_ProcessOutput(s->mft, 0, 1, &out_buf, &status);

        if (out_buf.pEvents) {
            IMFCollection_Release(out_buf.pEvents);
            out_buf.pEvents = NULL;
        }

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (out_buf.pSample && out_buf.pSample != caller_sample) {
                IMFSample_Release(out_buf.pSample);
            }
            return 0;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (out_buf.pSample && out_buf.pSample != caller_sample) {
                IMFSample_Release(out_buf.pSample);
            }
            if (++stream_changes > MAX_STREAM_CHANGES) {
                return -11;
            }
            if (try_renegotiate_output(s) != 0) {
                return -11;
            }
            continue;
        }
        if (FAILED(hr)) {
            if (out_buf.pSample && out_buf.pSample != caller_sample) {
                IMFSample_Release(out_buf.pSample);
            }
            return -10;
        }

        if (!out_buf.pSample) {
            if ((status & MFT_OUTPUT_DATA_BUFFER_INCOMPLETE) == 0u) {
                return 0;
            }
            if (++empty_incomplete > 64) {
                return -10;
            }
            continue;
        }
        empty_incomplete = 0;

        IMFMediaBuffer *contig = NULL;
        hr = IMFSample_ConvertToContiguousBuffer(out_buf.pSample, &contig);
        if (FAILED(hr) || !contig) {
            if (out_buf.pSample != caller_sample) {
                IMFSample_Release(out_buf.pSample);
            }
            return -10;
        }

        BYTE *ptr = NULL;
        DWORD cur_len = 0;
        hr = IMFMediaBuffer_Lock(contig, &ptr, NULL, &cur_len);
        int append_rc = 0;
        if (SUCCEEDED(hr)) {
            if (cur_len > 0) {
                append_rc = append_frame(s, (const uint8_t *)ptr, (size_t)cur_len);
            }
            IMFMediaBuffer_Unlock(contig);
        }
        IMFMediaBuffer_Release(contig);
        if (out_buf.pSample != caller_sample) {
            IMFSample_Release(out_buf.pSample);
        }

        if (FAILED(hr)) {
            return -10;
        }
        if (append_rc != 0) {
            return -12;
        }
        if (cur_len == 0 && (status & MFT_OUTPUT_DATA_BUFFER_INCOMPLETE) == 0u) {
            return 0;
        }
    }
}

void win_mf_aac_close(uint64_t handle) {
    if (handle == 0) {
        return;
    }
    MfAacSession *s = (MfAacSession *)(uintptr_t)handle;
    if (s->mft) {
        IMFTransform_Release(s->mft);
        s->mft = NULL;
    }
    if (s->out_sample) {
        IMFSample_Release(s->out_sample);
        s->out_sample = NULL;
    }
    if (s->out_buf) {
        IMFMediaBuffer_Release(s->out_buf);
        s->out_buf = NULL;
    }
    s->out_buf_cap = 0;
    s->out_buf_align = 0;
    if (s->in_sample) {
        IMFSample_Release(s->in_sample);
        s->in_sample = NULL;
    }
    if (s->in_buf) {
        IMFMediaBuffer_Release(s->in_buf);
        s->in_buf = NULL;
    }
    s->in_buf_cap = 0;
    free(s->data);
    free(s->offsets);
    free(s->lengths);
    if (s->mf_started) {
        s->mf.MFShutdown();
        s->mf_started = 0;
    }
    if (s->com_init) {
        CoUninitialize();
        s->com_init = 0;
    }
    if (s->mf_loaded) {
        s->mf_loaded = 0;
        release_mfplat();
    }
    free(s);
}

int32_t win_mf_aac_open(uint32_t sample_rate, uint32_t channels, uint32_t bitrate_bps, uint64_t *out_handle) {
    if (!out_handle) {
        return -1;
    }
    *out_handle = 0;
    if (sample_rate == 0 || channels == 0 || channels > 8u) {
        return -1;
    }
    if ((uint64_t)sample_rate * (uint64_t)channels * 2ULL > (uint64_t)UINT32_MAX) {
        return -1;
    }
    if (bitrate_bps == 0) {
        bitrate_bps = 192000u;
    }
    uint32_t out_avg_bytes = bitrate_bps / 8u;
    if (out_avg_bytes == 0) {
        return -1;
    }

    MfAacSession *s = (MfAacSession *)calloc(1u, sizeof(*s));
    if (!s) {
        return -12;
    }
    s->sample_rate = sample_rate;
    s->channels = channels;
    s->out_avg_bytes = out_avg_bytes;

    HRESULT co_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (SUCCEEDED(co_hr)) {
        s->com_init = 1;
    }
    if (acquire_mfplat(&s->mf) != 0) {
        win_mf_aac_close((uint64_t)(uintptr_t)s);
        return -2;
    }
    s->mf_loaded = 1;
    if (FAILED(s->mf.MFStartup(MF_VERSION, MFSTARTUP_FULL))) {
        win_mf_aac_close((uint64_t)(uintptr_t)s);
        return -2;
    }
    s->mf_started = 1;

    MFT_REGISTER_TYPE_INFO in_reg;
    ZeroMemory(&in_reg, sizeof(in_reg));
    in_reg.guidMajorType = MFMediaType_Audio;
    in_reg.guidSubtype = MFAudioFormat_PCM;

    MFT_REGISTER_TYPE_INFO out_reg;
    ZeroMemory(&out_reg, sizeof(out_reg));
    out_reg.guidMajorType = MFMediaType_Audio;
    out_reg.guidSubtype = MFAudioFormat_AAC;

    IMFActivate **acts = NULL;
    UINT32 act_count = 0;
    HRESULT hr = s->mf.MFTEnumEx(
        MFT_CATEGORY_AUDIO_ENCODER,
        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
        &in_reg,
        &out_reg,
        &acts,
        &act_count);
    if (FAILED(hr) || !acts || act_count == 0) {
        if (acts) {
            for (UINT32 i = 0; i < act_count; i++) {
                if (acts[i]) IMFActivate_Release(acts[i]);
            }
            CoTaskMemFree(acts);
        }
        win_mf_aac_close((uint64_t)(uintptr_t)s);
        return -3;
    }

    IMFTransform *mft = NULL;
    DWORD in_id = 0;
    DWORD out_id = 0;
    MFT_OUTPUT_STREAM_INFO info;
    ZeroMemory(&info, sizeof(info));

    for (UINT32 i = 0; i < act_count; i++) {
        if (!acts[i]) {
            continue;
        }
        IMFTransform *cand = NULL;
        hr = IMFActivate_ActivateObject(acts[i], &IID_IMFTransform, (void **)&cand);
        if (SUCCEEDED(hr) && cand) {
            if (configure_mft(&s->mf, cand, sample_rate, channels, out_avg_bytes, &in_id, &out_id, &info) == 0) {
                mft = cand;
                break;
            }
            IMFTransform_Release(cand);
        }
    }

    for (UINT32 i = 0; i < act_count; i++) {
        if (acts[i]) IMFActivate_Release(acts[i]);
    }
    CoTaskMemFree(acts);

    if (!mft) {
        win_mf_aac_close((uint64_t)(uintptr_t)s);
        return -4;
    }

    s->mft = mft;
    s->in_id = in_id;
    s->out_id = out_id;
    s->out_info = info;
    *out_handle = (uint64_t)(uintptr_t)s;
    return 0;
}

int32_t win_mf_aac_push(uint64_t handle, const int16_t *pcm, size_t pcm_elems, int64_t pts_100ns);

int32_t win_mf_aac_push_bytes(uint64_t handle, const uint8_t *pcm_bytes, size_t byte_len, int64_t pts_100ns) {
    if ((byte_len & 1u) != 0u) {
        return -1;
    }
    return win_mf_aac_push(handle, (const int16_t *)pcm_bytes, byte_len / 2u, pts_100ns);
}

int32_t win_mf_aac_push(uint64_t handle, const int16_t *pcm, size_t pcm_elems, int64_t pts_100ns) {
    if (handle == 0) {
        return -1;
    }
    MfAacSession *s = (MfAacSession *)(uintptr_t)handle;
    if (!s->mft || s->finished) {
        return -1;
    }
    if (pcm_elems == 0) {
        return 0;
    }
    if (!pcm || (pcm_elems % (size_t)s->channels) != 0) {
        return -1;
    }
    if (pcm_elems > (size_t)UINT32_MAX / sizeof(int16_t)) {
        return -1;
    }
    if (pts_100ns < 0) {
        return -1;
    }

    DWORD byte_len = (DWORD)(pcm_elems * sizeof(int16_t));
    if (!s->in_buf || !s->in_sample || byte_len > s->in_buf_cap) {
        if (s->in_sample) { IMFSample_Release(s->in_sample); s->in_sample = NULL; }
        if (s->in_buf)    { IMFMediaBuffer_Release(s->in_buf); s->in_buf = NULL; }
        s->in_buf_cap = 0;

        IMFMediaBuffer *buf = NULL;
        if (FAILED(s->mf.MFCreateMemoryBuffer(byte_len, &buf)) || !buf) {
            return -12;
        }
        IMFSample *sample = NULL;
        if (FAILED(s->mf.MFCreateSample(&sample)) || !sample) {
            IMFMediaBuffer_Release(buf);
            return -12;
        }
        if (FAILED(IMFSample_AddBuffer(sample, buf))) {
            IMFMediaBuffer_Release(buf);
            IMFSample_Release(sample);
            return -10;
        }
        s->in_buf = buf;
        s->in_sample = sample;
        s->in_buf_cap = byte_len;
    }

    BYTE *dst = NULL;
    DWORD max_len = 0;
    HRESULT hr = IMFMediaBuffer_Lock(s->in_buf, &dst, &max_len, NULL);
    if (FAILED(hr) || !dst || max_len < byte_len) {
        if (SUCCEEDED(hr)) {
            IMFMediaBuffer_Unlock(s->in_buf);
        }
        return -10;
    }
    memcpy(dst, pcm, (size_t)byte_len);
    IMFMediaBuffer_Unlock(s->in_buf);
    hr = IMFMediaBuffer_SetCurrentLength(s->in_buf, byte_len);
    if (FAILED(hr)) {
        return -10;
    }

    uint64_t frames = (uint64_t)(pcm_elems / (size_t)s->channels);
    int64_t dur_100ns = (int64_t)((frames * 10000000ULL) / (uint64_t)s->sample_rate);
    (void)IMFSample_SetSampleTime(s->in_sample, pts_100ns);
    (void)IMFSample_SetSampleDuration(s->in_sample, dur_100ns);

    int32_t rc = 0;
    for (int retry = 0; retry <= MAX_NOTACCEPTING_RETRIES; retry++) {
        hr = IMFTransform_ProcessInput(s->mft, s->in_id, s->in_sample, 0);
        if (SUCCEEDED(hr)) {
            rc = drain_output(s);
            break;
        }
        if (hr == MF_E_NOTACCEPTING && retry < MAX_NOTACCEPTING_RETRIES) {
            rc = drain_output(s);
            if (rc != 0) {
                break;
            }
            continue;
        }
        rc = -10;
        break;
    }

    return rc;
}

int32_t win_mf_aac_finish(uint64_t handle) {
    if (handle == 0) {
        return -1;
    }
    MfAacSession *s = (MfAacSession *)(uintptr_t)handle;
    if (!s->mft) {
        return -1;
    }
    if (s->finished) {
        return 0;
    }
    s->finished = 1;

    HRESULT hr1 = IMFTransform_ProcessMessage(s->mft, MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    HRESULT hr2 = IMFTransform_ProcessMessage(s->mft, MFT_MESSAGE_COMMAND_DRAIN, 0);
    if ((FAILED(hr1) && hr1 != E_NOTIMPL) || FAILED(hr2)) {
        return -10;
    }
    return drain_output(s);
}

uint64_t win_mf_aac_data_len(uint64_t handle) {
    if (handle == 0) {
        return 0;
    }
    MfAacSession *s = (MfAacSession *)(uintptr_t)handle;
    return (uint64_t)s->data_len;
}

uint64_t win_mf_aac_count(uint64_t handle) {
    if (handle == 0) {
        return 0;
    }
    MfAacSession *s = (MfAacSession *)(uintptr_t)handle;
    return (uint64_t)s->count;
}

int32_t win_mf_aac_copy_data(uint64_t handle, uint8_t *dst, size_t dst_cap) {
    if (handle == 0) {
        return -1;
    }
    MfAacSession *s = (MfAacSession *)(uintptr_t)handle;
    if (s->data_len == 0) {
        return 0;
    }
    if (!dst || dst_cap < s->data_len) {
        return -2;
    }
    memcpy(dst, s->data, s->data_len);
    return 0;
}

int32_t win_mf_aac_copy_meta(
    uint64_t handle, uint64_t *dst_offsets, size_t off_cap, uint64_t *dst_lengths, size_t len_cap) {
    if (handle == 0) {
        return -1;
    }
    MfAacSession *s = (MfAacSession *)(uintptr_t)handle;
    if (s->count == 0) {
        return 0;
    }
    if (!dst_offsets || !dst_lengths || off_cap < s->count || len_cap < s->count) {
        return -2;
    }
    memcpy(dst_offsets, s->offsets, s->count * sizeof(uint64_t));
    memcpy(dst_lengths, s->lengths, s->count * sizeof(uint64_t));
    return 0;
}

/* ============================================================================
 * Media Foundation H.264 encoder fallback (HW D3D11 MFT with SW NV12 fallback)
 * ============================================================================ */

// Local GUID definitions avoid requiring strmiids.lib in engine/package.blood.
static const GUID kIID_ICodecAPI = {
    0x901db4c7, 0x31ce, 0x41a2, { 0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda }
};
static const GUID kCodecApiRateControlMode = {
    0x1c0608e9, 0x370c, 0x4710, { 0x8a, 0x58, 0xcb, 0x61, 0x81, 0xc4, 0x24, 0x23 }
};
static const GUID kCodecApiMeanBitRate = {
    0xf7222374, 0x2144, 0x4815, { 0xb5, 0x50, 0xa3, 0x7f, 0x8e, 0x12, 0xee, 0x52 }
};
static const GUID kCodecApiMpvGopSize = {
    0x95f31b26, 0x95a4, 0x41aa, { 0x93, 0x03, 0x24, 0x6a, 0x7f, 0xc6, 0xee, 0xf1 }
};
static const GUID kCodecApiLowLatency = {
    0x9d3ecd55, 0x89e8, 0x490a, { 0x97, 0x0a, 0x0c, 0x95, 0x48, 0xd5, 0xa5, 0x6e }
};
static const GUID kCodecApiForceKeyFrame = {
    0x398c1b98, 0x8353, 0x475a, { 0x9e, 0xf2, 0x8f, 0x26, 0x5d, 0x26, 0x03, 0x45 }
};

typedef struct {
    MfPlatApi mf;
    IMFTransform *mft;
    IMFMediaEventGenerator *ev_gen;
    IMFDXGIDeviceManager *dxgi_mgr;
    UINT dxgi_reset_token;
    ID3D11Device *d3d_dev;
    ID3D11DeviceContext *d3d_ctx;
    ICodecAPI *codec_api;
    MFT_OUTPUT_STREAM_INFO out_info;
    DWORD in_id;
    DWORD out_id;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t bitrate_bps;
    uint32_t nv12_bytes;
    int codec_hevc;
    int is_hw;
    int is_async;
    int pending_need_input;
    int async_timeouts;
    HANDLE wait_timer;
    ID3D11Texture2D *hw_pool[3];
    int hw_pool_idx;
    int com_init;
    int mf_loaded;
    int mf_started;

    // Single cached staging texture + reusable buffers (zero per-frame allocs on SW/fallback path).
    ID3D11Texture2D *staging_tex;
    IMFMediaBuffer *in_buf;
    IMFSample *in_sample;
    IMFMediaBuffer *out_buf;
    IMFSample *out_sample;
    DWORD out_buf_cap;

    // Reusable growable encoded Annex-B buffer (shrinks back to 256 KB after spikes).
    uint8_t *enc_buf;
    uint32_t enc_len;
    uint32_t enc_cap;
} MfH264Session;

static inline UINT64 pack_u32_pair(uint32_t hi, uint32_t lo) {
    return ((UINT64)hi << 32) | (UINT64)lo;
}

static void h264_set_codec_u32(ICodecAPI *api, const GUID *key, uint32_t val) {
    if (!api) return;
    VARIANT v;
    ZeroMemory(&v, sizeof(v));
    v.vt = VT_UI4;
    v.ulVal = (ULONG)val;
    (void)ICodecAPI_SetValue(api, key, &v);
}

static void h264_set_codec_bool(ICodecAPI *api, const GUID *key, int flag) {
    if (!api) return;
    VARIANT v;
    ZeroMemory(&v, sizeof(v));
    v.vt = VT_BOOL;
    v.boolVal = flag ? VARIANT_TRUE : VARIANT_FALSE;
    (void)ICodecAPI_SetValue(api, key, &v);
}

static void h264_set_bt709_attrs(IMFMediaType *mt) {
    if (!mt) return;
    (void)IMFMediaType_SetUINT32(mt, &MF_MT_VIDEO_PRIMARIES, (UINT32)MFVideoPrimaries_BT709);
    (void)IMFMediaType_SetUINT32(mt, &MF_MT_TRANSFER_FUNCTION, (UINT32)MFVideoTransFunc_709);
    (void)IMFMediaType_SetUINT32(mt, &MF_MT_YUV_MATRIX, (UINT32)MFVideoTransferMatrix_BT709);
    (void)IMFMediaType_SetUINT32(mt, &MF_MT_VIDEO_NOMINAL_RANGE, (UINT32)MFNominalRange_16_235);
}

static void h264_clear_bt709_attrs(IMFMediaType *mt) {
    if (!mt) return;
    (void)IMFMediaType_DeleteItem(mt, &MF_MT_VIDEO_PRIMARIES);
    (void)IMFMediaType_DeleteItem(mt, &MF_MT_TRANSFER_FUNCTION);
    (void)IMFMediaType_DeleteItem(mt, &MF_MT_YUV_MATRIX);
    (void)IMFMediaType_DeleteItem(mt, &MF_MT_VIDEO_NOMINAL_RANGE);
}

static int h264_reserve_enc(MfH264Session *s, size_t add) {
    if (add == 0u) return 0;
    if (add > (size_t)UINT32_MAX - (size_t)s->enc_len) return -1;
    uint32_t need = s->enc_len + (uint32_t)add;
    if (need <= s->enc_cap) return 0;
    uint32_t cap = (s->enc_cap > 0u) ? s->enc_cap : H264_ENC_BASE_CAP;
    while (cap < need) {
        if (cap > UINT32_MAX / 2u) {
            cap = need;
            break;
        }
        cap *= 2u;
    }
    uint8_t *p = (uint8_t *)realloc(s->enc_buf, (size_t)cap);
    if (!p) return -1;
    s->enc_buf = p;
    s->enc_cap = cap;
    return 0;
}

static int h264_append_enc(MfH264Session *s, const uint8_t *ptr, size_t len) {
    if (len == 0u) return 0;
    if (!ptr) return -1;
    if (h264_reserve_enc(s, len) != 0) return -1;
    memcpy(s->enc_buf + s->enc_len, ptr, len);
    s->enc_len += (uint32_t)len;
    return 0;
}

static void h264_release_mft_state(MfH264Session *s) {
    if (s->out_sample) { IMFSample_Release(s->out_sample); s->out_sample = NULL; }
    if (s->out_buf)    { IMFMediaBuffer_Release(s->out_buf); s->out_buf = NULL; }
    s->out_buf_cap = 0;
    if (s->in_sample)  { IMFSample_Release(s->in_sample); s->in_sample = NULL; }
    if (s->in_buf)     { IMFMediaBuffer_Release(s->in_buf); s->in_buf = NULL; }
    if (s->ev_gen)     { IMFMediaEventGenerator_Release(s->ev_gen); s->ev_gen = NULL; }
    if (s->codec_api)  { ICodecAPI_Release(s->codec_api); s->codec_api = NULL; }
    if (s->mft)        { IMFTransform_Release(s->mft); s->mft = NULL; }
    if (s->dxgi_mgr)   { IMFDXGIDeviceManager_Release(s->dxgi_mgr); s->dxgi_mgr = NULL; }
    s->dxgi_reset_token = 0;
    s->is_hw = 0;
    s->is_async = 0;
    s->pending_need_input = 0;
    ZeroMemory(&s->out_info, sizeof(s->out_info));
}

static int h264_configure_mft(MfH264Session *s, IMFTransform *mft, int is_hw) {
    DWORD in_id = 0;
    DWORD out_id = 0;
    int is_async = 0;
    IMFMediaEventGenerator *ev_gen = NULL;
    ICodecAPI *codec_api = NULL;
    IMFMediaType *out_type = NULL;
    IMFMediaType *in_type = NULL;
    IMFAttributes *attrs = NULL;
    int ok = 0;
    HRESULT hr = S_OK;

    // Unlock async MFTs BEFORE calling GetStreamIDs / ProcessMessage / SetOutputType
    // (otherwise async HW MFTs return MF_E_TRANSFORM_ASYNC_LOCKED = 0xC00D6D77).
    if (SUCCEEDED(IMFTransform_GetAttributes(mft, &attrs)) && attrs) {
        UINT32 async_flag = 0;
        if (SUCCEEDED(IMFAttributes_GetUINT32(attrs, &MF_TRANSFORM_ASYNC, &async_flag)) && async_flag != 0u) {
            if (!is_hw) {
                IMFAttributes_Release(attrs);
                return -1;
            }
            if (FAILED(IMFAttributes_SetUINT32(attrs, &MF_TRANSFORM_ASYNC_UNLOCK, 1u))) {
                IMFAttributes_Release(attrs);
                return -1;
            }
            is_async = 1;
        }
        if (is_hw) {
            UINT32 d3d_aware = 0;
            if (SUCCEEDED(IMFAttributes_GetUINT32(attrs, &MF_SA_D3D11_AWARE, &d3d_aware)) && d3d_aware == 0u) {
                IMFAttributes_Release(attrs);
                return -1;
            }
        }
        (void)IMFAttributes_SetUINT32(attrs, &MF_LOW_LATENCY, 1u);
        IMFAttributes_Release(attrs);
        attrs = NULL;
    }

    hr = IMFTransform_GetStreamIDs(mft, 1, &in_id, 1, &out_id);
    if (FAILED(hr) && hr != E_NOTIMPL) {
        return -1;
    }

    if (is_async) {
        if (FAILED(IMFTransform_QueryInterface(mft, &IID_IMFMediaEventGenerator, (void **)&ev_gen)) || !ev_gen) {
            goto done;
        }
    }

    if (is_hw) {
        if (!s->dxgi_mgr) {
            goto done;
        }
        hr = IMFTransform_ProcessMessage(mft, MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)s->dxgi_mgr);
        if (FAILED(hr)) {
            goto done;
        }
    }

    // Set H.264 output type first (required by Windows MF video encoders).
    if (FAILED(s->mf.MFCreateMediaType(&out_type)) || !out_type) {
        goto done;
    }
    const GUID *sub_guid = s->codec_hevc ? &MFVideoFormat_HEVC : &MFVideoFormat_H264;
    if (FAILED(IMFMediaType_SetGUID(out_type, &MF_MT_MAJOR_TYPE, &MFMediaType_Video)) ||
        FAILED(IMFMediaType_SetGUID(out_type, &MF_MT_SUBTYPE, sub_guid)) ||
        FAILED(IMFMediaType_SetUINT32(out_type, &MF_MT_AVG_BITRATE, s->bitrate_bps)) ||
        FAILED(IMFMediaType_SetUINT32(out_type, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive)) ||
        FAILED(IMFMediaType_SetUINT64(out_type, &MF_MT_FRAME_SIZE, pack_u32_pair(s->width, s->height))) ||
        FAILED(IMFMediaType_SetUINT64(out_type, &MF_MT_FRAME_RATE, pack_u32_pair(s->fps, 1u))) ||
        FAILED(IMFMediaType_SetUINT64(out_type, &MF_MT_PIXEL_ASPECT_RATIO, pack_u32_pair(1u, 1u)))) {
        goto done;
    }
    if (!s->codec_hevc) {
        (void)IMFMediaType_SetUINT32(out_type, &MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
    }
    h264_set_bt709_attrs(out_type);
    hr = IMFTransform_SetOutputType(mft, out_id, out_type, 0);
    if (FAILED(hr)) {
        h264_clear_bt709_attrs(out_type);
        hr = IMFTransform_SetOutputType(mft, out_id, out_type, 0);
        if (FAILED(hr)) {
            (void)IMFMediaType_DeleteItem(out_type, &MF_MT_MPEG2_PROFILE);
            h264_set_bt709_attrs(out_type);
            hr = IMFTransform_SetOutputType(mft, out_id, out_type, 0);
            if (FAILED(hr)) {
                h264_clear_bt709_attrs(out_type);
                hr = IMFTransform_SetOutputType(mft, out_id, out_type, 0);
                if (FAILED(hr)) {
                    goto done;
                }
            }
        }
    }

    // Best-effort ICodecAPI rate control & low-latency configuration.
    if (SUCCEEDED(IMFTransform_QueryInterface(mft, &kIID_ICodecAPI, (void **)&codec_api)) && codec_api) {
        h264_set_codec_u32(codec_api, &kCodecApiRateControlMode,
                           eAVEncCommonRateControlMode_UnconstrainedVBR);
        h264_set_codec_u32(codec_api, &kCodecApiMeanBitRate, s->bitrate_bps);
        h264_set_codec_u32(codec_api, &kCodecApiMpvGopSize, s->fps * 2u);
        h264_set_codec_bool(codec_api, &kCodecApiLowLatency, 1);
    }

    // Set NV12 input type second.
    if (FAILED(s->mf.MFCreateMediaType(&in_type)) || !in_type) {
        goto done;
    }
    if (FAILED(IMFMediaType_SetGUID(in_type, &MF_MT_MAJOR_TYPE, &MFMediaType_Video)) ||
        FAILED(IMFMediaType_SetGUID(in_type, &MF_MT_SUBTYPE, &MFVideoFormat_NV12)) ||
        FAILED(IMFMediaType_SetUINT32(in_type, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive)) ||
        FAILED(IMFMediaType_SetUINT64(in_type, &MF_MT_FRAME_SIZE, pack_u32_pair(s->width, s->height))) ||
        FAILED(IMFMediaType_SetUINT64(in_type, &MF_MT_FRAME_RATE, pack_u32_pair(s->fps, 1u))) ||
        FAILED(IMFMediaType_SetUINT64(in_type, &MF_MT_PIXEL_ASPECT_RATIO, pack_u32_pair(1u, 1u))) ||
        FAILED(IMFMediaType_SetUINT32(in_type, &MF_MT_SAMPLE_SIZE, s->nv12_bytes))) {
        goto done;
    }
    h264_set_bt709_attrs(in_type);
    hr = IMFTransform_SetInputType(mft, in_id, in_type, 0);
    if (FAILED(hr)) {
        h264_clear_bt709_attrs(in_type);
        hr = IMFTransform_SetInputType(mft, in_id, in_type, 0);
    }
    if (FAILED(hr)) {
        IMFMediaType_Release(in_type);
        in_type = NULL;
        int matched = 0;
        for (DWORD i = 0; ; i++) {
            IMFMediaType *cand = NULL;
            HRESULT chr = IMFTransform_GetInputAvailableType(mft, in_id, i, &cand);
            if (chr == MF_E_NO_MORE_TYPES || FAILED(chr) || !cand) break;
            GUID sub;
            ZeroMemory(&sub, sizeof(sub));
            if (SUCCEEDED(IMFMediaType_GetGUID(cand, &MF_MT_SUBTYPE, &sub)) &&
                IsEqualGUID(&sub, &MFVideoFormat_NV12)) {
                (void)IMFMediaType_SetUINT32(cand, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                (void)IMFMediaType_SetUINT64(cand, &MF_MT_FRAME_SIZE, pack_u32_pair(s->width, s->height));
                (void)IMFMediaType_SetUINT64(cand, &MF_MT_FRAME_RATE, pack_u32_pair(s->fps, 1u));
                (void)IMFMediaType_SetUINT64(cand, &MF_MT_PIXEL_ASPECT_RATIO, pack_u32_pair(1u, 1u));
                h264_set_bt709_attrs(cand);
                if (SUCCEEDED(IMFTransform_SetInputType(mft, in_id, cand, 0))) {
                    IMFMediaType_Release(cand);
                    matched = 1;
                    break;
                }
                h264_clear_bt709_attrs(cand);
                if (SUCCEEDED(IMFTransform_SetInputType(mft, in_id, cand, 0))) {
                    IMFMediaType_Release(cand);
                    matched = 1;
                    break;
                }
            }
            IMFMediaType_Release(cand);
        }
        if (!matched) {
            goto done;
        }
    }

    MFT_OUTPUT_STREAM_INFO info;
    ZeroMemory(&info, sizeof(info));
    if (FAILED(IMFTransform_GetOutputStreamInfo(mft, out_id, &info))) {
        goto done;
    }
    hr = IMFTransform_ProcessMessage(mft, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (FAILED(hr) && hr != E_NOTIMPL) {
        goto done;
    }
    hr = IMFTransform_ProcessMessage(mft, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (FAILED(hr) && hr != E_NOTIMPL) {
        goto done;
    }

    s->in_id = in_id;
    s->out_id = out_id;
    s->out_info = info;
    s->is_hw = is_hw;
    s->is_async = is_async;
    s->ev_gen = ev_gen;
    ev_gen = NULL;
    s->codec_api = codec_api;
    codec_api = NULL;
    ok = 1;

done:
    if (in_type) IMFMediaType_Release(in_type);
    if (out_type) IMFMediaType_Release(out_type);
    if (codec_api) ICodecAPI_Release(codec_api);
    if (ev_gen) IMFMediaEventGenerator_Release(ev_gen);
    return ok ? 0 : -1;
}

static int h264_try_open_mode(MfH264Session *s, int is_hw) {
    if (is_hw) {
        if (!s->d3d_dev || !s->mf.MFCreateDXGIDeviceManager || !s->mf.MFCreateDXGISurfaceBuffer) {
            return -1;
        }
        ID3D11Multithread *mt = NULL;
        if (SUCCEEDED(ID3D11Device_QueryInterface(s->d3d_dev, &IID_ID3D11Multithread, (void **)&mt)) && mt) {
            (void)ID3D11Multithread_SetMultithreadProtected(mt, TRUE);
            ID3D11Multithread_Release(mt);
        }
        UINT token = 0;
        IMFDXGIDeviceManager *mgr = NULL;
        if (FAILED(s->mf.MFCreateDXGIDeviceManager(&token, &mgr)) || !mgr) {
            return -1;
        }
        if (FAILED(IMFDXGIDeviceManager_ResetDevice(mgr, (IUnknown *)s->d3d_dev, token))) {
            IMFDXGIDeviceManager_Release(mgr);
            return -1;
        }
        s->dxgi_mgr = mgr;
        s->dxgi_reset_token = token;
    }

    MFT_REGISTER_TYPE_INFO out_reg;
    ZeroMemory(&out_reg, sizeof(out_reg));
    out_reg.guidMajorType = MFMediaType_Video;
    out_reg.guidSubtype = s->codec_hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264;

    UINT32 flags = is_hw
        ? (MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER)
        : (MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER);

    IMFActivate **acts = NULL;
    UINT32 act_count = 0;
    HRESULT hr = s->mf.MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, NULL, &out_reg, &acts, &act_count);
    if (FAILED(hr) || !acts || act_count == 0) {
        if (acts) {
            for (UINT32 i = 0; i < act_count; i++) {
                if (acts[i]) IMFActivate_Release(acts[i]);
            }
            CoTaskMemFree(acts);
        }
        h264_release_mft_state(s);
        return -1;
    }

    IMFTransform *chosen = NULL;
    for (UINT32 i = 0; i < act_count; i++) {
        if (!acts[i]) continue;
        IMFTransform *cand = NULL;
        if (SUCCEEDED(IMFActivate_ActivateObject(acts[i], &IID_IMFTransform, (void **)&cand)) && cand) {
            if (h264_configure_mft(s, cand, is_hw) == 0) {
                chosen = cand;
                break;
            }
            IMFTransform_Release(cand);
        }
    }

    for (UINT32 i = 0; i < act_count; i++) {
        if (acts[i]) IMFActivate_Release(acts[i]);
    }
    CoTaskMemFree(acts);

    if (!chosen) {
        h264_release_mft_state(s);
        return -1;
    }
    s->mft = chosen;
    return 0;
}

static int h264_ensure_out_sample(MfH264Session *s) {
    if ((s->out_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0u) {
        return 0;
    }
    DWORD want_cb = s->out_info.cbSize;
    if (want_cb < H264_ENC_BASE_CAP) {
        want_cb = H264_ENC_BASE_CAP;
    }
    if (s->out_sample && s->out_buf && s->out_buf_cap >= want_cb) {
        (void)IMFMediaBuffer_SetCurrentLength(s->out_buf, 0u);
        return 0;
    }
    if (s->out_sample) { IMFSample_Release(s->out_sample); s->out_sample = NULL; }
    if (s->out_buf)    { IMFMediaBuffer_Release(s->out_buf); s->out_buf = NULL; }
    s->out_buf_cap = 0;

    IMFMediaBuffer *buf = NULL;
    HRESULT hr;
    if (s->out_info.cbAlignment > 1u &&
        (s->out_info.cbAlignment & (s->out_info.cbAlignment - 1u)) == 0u) {
        hr = s->mf.MFCreateAlignedMemoryBuffer(want_cb, s->out_info.cbAlignment - 1u, &buf);
    } else {
        hr = s->mf.MFCreateMemoryBuffer(want_cb, &buf);
    }
    if (FAILED(hr) || !buf) return -1;

    IMFSample *sample = NULL;
    if (FAILED(s->mf.MFCreateSample(&sample)) || !sample) {
        IMFMediaBuffer_Release(buf);
        return -1;
    }
    if (FAILED(IMFSample_AddBuffer(sample, buf))) {
        IMFMediaBuffer_Release(buf);
        IMFSample_Release(sample);
        return -1;
    }
    s->out_buf = buf;
    s->out_sample = sample;
    s->out_buf_cap = want_cb;
    return 0;
}

static int h264_renegotiate_output(MfH264Session *s) {
    IMFMediaType *cand = NULL;
    int ok = 0;
    for (DWORD i = 0; ; i++) {
        HRESULT hr = IMFTransform_GetOutputAvailableType(s->mft, s->out_id, i, &cand);
        if (hr == MF_E_NO_MORE_TYPES || FAILED(hr) || !cand) break;
        GUID sub;
        ZeroMemory(&sub, sizeof(sub));
        const GUID *want_sub = s->codec_hevc ? &MFVideoFormat_HEVC : &MFVideoFormat_H264;
        if (SUCCEEDED(IMFMediaType_GetGUID(cand, &MF_MT_SUBTYPE, &sub)) &&
            IsEqualGUID(&sub, want_sub)) {
            h264_set_bt709_attrs(cand);
            hr = IMFTransform_SetOutputType(s->mft, s->out_id, cand, 0);
            if (FAILED(hr)) {
                h264_clear_bt709_attrs(cand);
                hr = IMFTransform_SetOutputType(s->mft, s->out_id, cand, 0);
            }
            if (SUCCEEDED(hr)) {
                ZeroMemory(&s->out_info, sizeof(s->out_info));
                if (SUCCEEDED(IMFTransform_GetOutputStreamInfo(s->mft, s->out_id, &s->out_info))) {
                    ok = 1;
                }
                IMFMediaType_Release(cand);
                cand = NULL;
                break;
            }
        }
        IMFMediaType_Release(cand);
        cand = NULL;
    }
    if (cand) IMFMediaType_Release(cand);
    return ok ? 0 : -1;
}

static int32_t h264_pull_one_output(
    MfH264Session *s, int64_t fallback_pts, int64_t *out_pts, int32_t *out_is_idr, int *out_got_data) {
    *out_got_data = 0;
    int stream_changes = 0;
    int empty_incomplete = 0;
    for (;;) {
        int mft_provides = (s->out_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0u;
        if (!mft_provides && h264_ensure_out_sample(s) != 0) {
            return -12;
        }
        IMFSample *caller_sample = mft_provides ? NULL : s->out_sample;
        MFT_OUTPUT_DATA_BUFFER ob;
        ZeroMemory(&ob, sizeof(ob));
        ob.dwStreamID = s->out_id;
        ob.pSample = caller_sample;

        DWORD status = 0;
        HRESULT hr = IMFTransform_ProcessOutput(s->mft, 0, 1, &ob, &status);
        if (ob.pEvents) {
            IMFCollection_Release(ob.pEvents);
            ob.pEvents = NULL;
        }

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (ob.pSample && ob.pSample != caller_sample) IMFSample_Release(ob.pSample);
            return 0;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (ob.pSample && ob.pSample != caller_sample) IMFSample_Release(ob.pSample);
            if (++stream_changes > MAX_STREAM_CHANGES) return -11;
            if (h264_renegotiate_output(s) != 0) return -11;
            continue;
        }
        if (FAILED(hr)) {
            if (ob.pSample && ob.pSample != caller_sample) IMFSample_Release(ob.pSample);
            return -10;
        }
        if (!ob.pSample) {
            if ((status & MFT_OUTPUT_DATA_BUFFER_INCOMPLETE) == 0u) return 0;
            if (++empty_incomplete > 64) return -10;
            continue;
        }

        UINT32 clean = 0;
        if (SUCCEEDED(IMFSample_GetUINT32(ob.pSample, &MFSampleExtension_CleanPoint, &clean)) && clean != 0u) {
            *out_is_idr = 1;
        }
        LONGLONG sample_t = 0;
        if (SUCCEEDED(IMFSample_GetSampleTime(ob.pSample, &sample_t))) {
            *out_pts = (int64_t)sample_t;
        } else if (*out_pts == 0) {
            *out_pts = fallback_pts;
        }

        IMFMediaBuffer *contig = NULL;
        hr = IMFSample_ConvertToContiguousBuffer(ob.pSample, &contig);
        int append_rc = 0;
        DWORD cur_len = 0;
        if (SUCCEEDED(hr) && contig) {
            BYTE *ptr = NULL;
            hr = IMFMediaBuffer_Lock(contig, &ptr, NULL, &cur_len);
            if (SUCCEEDED(hr)) {
                if (cur_len > 0u) {
                    append_rc = h264_append_enc(s, (const uint8_t *)ptr, (size_t)cur_len);
                }
                IMFMediaBuffer_Unlock(contig);
            }
            IMFMediaBuffer_Release(contig);
        }
        if (ob.pSample != caller_sample) {
            IMFSample_Release(ob.pSample);
        }
        if (FAILED(hr)) return -10;
        if (append_rc != 0) return -12;
        if (cur_len > 0u) {
            *out_got_data = 1;
        }
        return 1;
    }
}

static void h264_async_sleep_1ms(MfH264Session *s) {
    // Cross-thread BeginGetEvent callback deferred until testable on AMD/Intel async MFT hardware.
    if (!s->wait_timer) {
        s->wait_timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002u, TIMER_MODIFY_STATE | SYNCHRONIZE);
    }
    if (s->wait_timer) {
        LARGE_INTEGER due;
        due.QuadPart = -10000LL; // 1 ms relative
        if (SetWaitableTimer(s->wait_timer, &due, 0, NULL, NULL, FALSE)) {
            WaitForSingleObject(s->wait_timer, 5u);
            return;
        }
    }
    Sleep(1);
}

static int h264_prepare_input_staging(MfH264Session *s, ID3D11Texture2D *src_tex, IMFSample **out_sample, int *out_owned) {
    // Staging ring deferred until async MFT software-fallback throughput can be tested on target HW.
    *out_sample = NULL;
    *out_owned = 0;
    if (!s->d3d_dev || !s->d3d_ctx) {
        if (s->d3d_ctx) { ID3D11DeviceContext_Release(s->d3d_ctx); s->d3d_ctx = NULL; }
        if (s->d3d_dev) { ID3D11Device_Release(s->d3d_dev); s->d3d_dev = NULL; }
        ID3D11Texture2D_GetDevice(src_tex, &s->d3d_dev);
        if (!s->d3d_dev) return -1;
        ID3D11Device_GetImmediateContext(s->d3d_dev, &s->d3d_ctx);
        if (!s->d3d_ctx) return -1;
    }

    if (!s->staging_tex) {
        D3D11_TEXTURE2D_DESC td;
        ZeroMemory(&td, sizeof(td));
        td.Width = s->width;
        td.Height = s->height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s->d3d_dev, &td, NULL, &s->staging_tex)) || !s->staging_tex) {
            return -1;
        }
    }

    IMFMediaBuffer *buf = NULL;
    IMFSample *samp = NULL;
    int own = 0;
    if (s->is_async) {
        // Fresh sample + buffer per async submission so pipelined in-flight frames are never mutated.
        if (FAILED(s->mf.MFCreateMemoryBuffer((DWORD)s->nv12_bytes, &buf)) || !buf) return -1;
        if (FAILED(s->mf.MFCreateSample(&samp)) || !samp) {
            IMFMediaBuffer_Release(buf);
            return -1;
        }
        if (FAILED(IMFSample_AddBuffer(samp, buf))) {
            IMFSample_Release(samp);
            IMFMediaBuffer_Release(buf);
            return -1;
        }
        own = 1;
    } else {
        if (!s->in_buf) {
            if (FAILED(s->mf.MFCreateMemoryBuffer((DWORD)s->nv12_bytes, &s->in_buf)) || !s->in_buf) {
                return -1;
            }
        }
        if (!s->in_sample) {
            if (FAILED(s->mf.MFCreateSample(&s->in_sample)) || !s->in_sample) {
                return -1;
            }
        }
        (void)IMFSample_RemoveAllBuffers(s->in_sample);
        if (FAILED(IMFSample_AddBuffer(s->in_sample, s->in_buf))) {
            return -1;
        }
        buf = s->in_buf;
        samp = s->in_sample;
    }

    ID3D11DeviceContext_CopyResource(s->d3d_ctx, (ID3D11Resource *)s->staging_tex, (ID3D11Resource *)src_tex);

    D3D11_MAPPED_SUBRESOURCE mapped;
    ZeroMemory(&mapped, sizeof(mapped));
    if (FAILED(ID3D11DeviceContext_Map(s->d3d_ctx, (ID3D11Resource *)s->staging_tex, 0, D3D11_MAP_READ, 0, &mapped)) ||
        !mapped.pData || mapped.RowPitch < s->width) {
        if (mapped.pData) {
            ID3D11DeviceContext_Unmap(s->d3d_ctx, (ID3D11Resource *)s->staging_tex, 0);
        }
        if (own) { IMFSample_Release(samp); IMFMediaBuffer_Release(buf); }
        return -1;
    }

    BYTE *dst = NULL;
    DWORD max_len = 0;
    HRESULT hr = IMFMediaBuffer_Lock(buf, &dst, &max_len, NULL);
    if (FAILED(hr) || !dst || max_len < s->nv12_bytes) {
        if (SUCCEEDED(hr)) IMFMediaBuffer_Unlock(buf);
        ID3D11DeviceContext_Unmap(s->d3d_ctx, (ID3D11Resource *)s->staging_tex, 0);
        if (own) { IMFSample_Release(samp); IMFMediaBuffer_Release(buf); }
        return -1;
    }

    const uint8_t *src_y = (const uint8_t *)mapped.pData;
    uint8_t *dst_y = (uint8_t *)dst;
    for (uint32_t row = 0; row < s->height; row++) {
        memcpy(dst_y + (size_t)row * s->width, src_y + (size_t)row * mapped.RowPitch, s->width);
    }
    uint32_t uv_rows = s->height >> 1;
    const uint8_t *src_uv = src_y + (size_t)s->height * mapped.RowPitch;
    uint8_t *dst_uv = dst_y + (size_t)s->height * s->width;
    for (uint32_t row = 0; row < uv_rows; row++) {
        memcpy(dst_uv + (size_t)row * s->width, src_uv + (size_t)row * mapped.RowPitch, s->width);
    }

    IMFMediaBuffer_Unlock(buf);
    ID3D11DeviceContext_Unmap(s->d3d_ctx, (ID3D11Resource *)s->staging_tex, 0);
    if (FAILED(IMFMediaBuffer_SetCurrentLength(buf, (DWORD)s->nv12_bytes))) {
        if (own) { IMFSample_Release(samp); IMFMediaBuffer_Release(buf); }
        return -1;
    }
    if (own) {
        IMFMediaBuffer_Release(buf); // IMFSample retains its own ref.
    }
    *out_sample = samp;
    *out_owned = own;
    return 0;
}

static int h264_prepare_input_hw(MfH264Session *s, ID3D11Texture2D *src_tex, IMFSample **out_sample, int *out_owned) {
    *out_sample = NULL;
    *out_owned = 0;
    if (!s->mf.MFCreateDXGISurfaceBuffer) return -1;

    ID3D11Texture2D *wrap_tex = src_tex;
    if (s->is_async && s->d3d_dev && s->d3d_ctx) {
        // Rotate a 3-slot NV12 GPU pool so pipelined async MFT reads never collide with g_dxgi.nv12_tex.
        int slot = s->hw_pool_idx;
        if (!s->hw_pool[slot]) {
            D3D11_TEXTURE2D_DESC td;
            ZeroMemory(&td, sizeof(td));
            td.Width = s->width;
            td.Height = s->height;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_NV12;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
            if (FAILED(ID3D11Device_CreateTexture2D(s->d3d_dev, &td, NULL, &s->hw_pool[slot]))) {
                td.BindFlags = D3D11_BIND_RENDER_TARGET;
                if (FAILED(ID3D11Device_CreateTexture2D(s->d3d_dev, &td, NULL, &s->hw_pool[slot]))) {
                    return -1;
                }
            }
        }
        ID3D11DeviceContext_CopyResource(s->d3d_ctx, (ID3D11Resource *)s->hw_pool[slot], (ID3D11Resource *)src_tex);
        wrap_tex = s->hw_pool[slot];
        s->hw_pool_idx = (slot + 1) % 3;
    }

    IMFMediaBuffer *dxgi_buf = NULL;
    HRESULT hr = s->mf.MFCreateDXGISurfaceBuffer(
        &IID_ID3D11Texture2D, (IUnknown *)wrap_tex, 0u, FALSE, &dxgi_buf);
    if (FAILED(hr) || !dxgi_buf) {
        return -1;
    }
    IMF2DBuffer *b2d = NULL;
    DWORD len = (DWORD)s->nv12_bytes;
    if (SUCCEEDED(IMFMediaBuffer_QueryInterface(dxgi_buf, &IID_IMF2DBuffer, (void **)&b2d)) && b2d) {
        DWORD clen = 0;
        if (SUCCEEDED(IMF2DBuffer_GetContiguousLength(b2d, &clen)) && clen > 0u) {
            len = clen;
        }
        IMF2DBuffer_Release(b2d);
    }
    (void)IMFMediaBuffer_SetCurrentLength(dxgi_buf, len);

    IMFSample *samp = NULL;
    if (FAILED(s->mf.MFCreateSample(&samp)) || !samp) {
        IMFMediaBuffer_Release(dxgi_buf);
        return -1;
    }
    hr = IMFSample_AddBuffer(samp, dxgi_buf);
    IMFMediaBuffer_Release(dxgi_buf);
    if (FAILED(hr)) {
        IMFSample_Release(samp);
        return -1;
    }
    *out_sample = samp;
    *out_owned = 1;
    return 0;
}

void win_mf_h264_close(uint64_t handle) {
    if (handle == 0) return;
    MfH264Session *s = (MfH264Session *)(uintptr_t)handle;
    h264_release_mft_state(s);
    for (int i = 0; i < 3; i++) {
        if (s->hw_pool[i]) { ID3D11Texture2D_Release(s->hw_pool[i]); s->hw_pool[i] = NULL; }
    }
    if (s->wait_timer)  { CloseHandle(s->wait_timer); s->wait_timer = NULL; }
    if (s->staging_tex) { ID3D11Texture2D_Release(s->staging_tex); s->staging_tex = NULL; }
    if (s->d3d_ctx)     { ID3D11DeviceContext_Release(s->d3d_ctx); s->d3d_ctx = NULL; }
    if (s->d3d_dev)     { ID3D11Device_Release(s->d3d_dev); s->d3d_dev = NULL; }
    free(s->enc_buf);
    s->enc_buf = NULL;
    s->enc_len = 0;
    s->enc_cap = 0;
    if (s->mf_started) {
        s->mf.MFShutdown();
        s->mf_started = 0;
    }
    if (s->com_init) {
        CoUninitialize();
        s->com_init = 0;
    }
    if (s->mf_loaded) {
        s->mf_loaded = 0;
        release_mfplat();
    }
    free(s);
}

int32_t win_mf_is_hevc(uint64_t handle) {
    if (handle == 0) return 0;
    MfH264Session *s = (MfH264Session *)(uintptr_t)handle;
    return s->codec_hevc ? 1 : 0;
}

int32_t win_mf_video_open(
    uint64_t d3d11_dev_ptr, uint32_t width, uint32_t height,
    uint32_t fps, uint32_t bitrate_bps, int32_t codec_hevc,
    uint64_t *out_handle, int32_t *out_is_hw) {
    if (out_handle) *out_handle = 0;
    if (out_is_hw) *out_is_hw = 0;
    if (!out_handle || !out_is_hw) return -1;
    if (width < 2u || height < 2u || (width & 1u) != 0u || (height & 1u) != 0u) return -1;
    if (fps == 0u || fps > UINT32_MAX / 2u || bitrate_bps < 1000u) return -1;
    uint64_t nv12_64 = (uint64_t)width * (uint64_t)height * 3ULL / 2ULL;
    if (nv12_64 == 0ULL || nv12_64 > (uint64_t)UINT32_MAX) return -1;

    MfH264Session *s = (MfH264Session *)calloc(1u, sizeof(*s));
    if (!s) return -12;
    s->width = width;
    s->height = height;
    s->fps = fps;
    s->bitrate_bps = bitrate_bps;
    s->nv12_bytes = (uint32_t)nv12_64;
    s->codec_hevc = codec_hevc ? 1 : 0;

    if (d3d11_dev_ptr != 0) {
        s->d3d_dev = (ID3D11Device *)(uintptr_t)d3d11_dev_ptr;
        ID3D11Device_AddRef(s->d3d_dev);
        ID3D11Device_GetImmediateContext(s->d3d_dev, &s->d3d_ctx);
        if (!s->d3d_ctx) {
            win_mf_h264_close((uint64_t)(uintptr_t)s);
            return -2;
        }
    }

    HRESULT co_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (SUCCEEDED(co_hr)) {
        s->com_init = 1;
    }
    if (acquire_mfplat(&s->mf) != 0) {
        win_mf_h264_close((uint64_t)(uintptr_t)s);
        return -2;
    }
    s->mf_loaded = 1;
    if (FAILED(s->mf.MFStartup(MF_VERSION, MFSTARTUP_FULL))) {
        win_mf_h264_close((uint64_t)(uintptr_t)s);
        return -2;
    }
    s->mf_started = 1;

    if (s->d3d_dev && h264_try_open_mode(s, 1) == 0) {
        *out_handle = (uint64_t)(uintptr_t)s;
        *out_is_hw = 1;
        return 0;
    }
    if (h264_try_open_mode(s, 0) == 0) {
        *out_handle = (uint64_t)(uintptr_t)s;
        *out_is_hw = 0;
        return 0;
    }
    /* Graceful fallback from HEVC to H.264 if no HEVC encoder is installed. */
    if (s->codec_hevc) {
        s->codec_hevc = 0;
        if (s->d3d_dev && h264_try_open_mode(s, 1) == 0) {
            *out_handle = (uint64_t)(uintptr_t)s;
            *out_is_hw = 1;
            return 0;
        }
        if (h264_try_open_mode(s, 0) == 0) {
            *out_handle = (uint64_t)(uintptr_t)s;
            *out_is_hw = 0;
            return 0;
        }
    }

    win_mf_h264_close((uint64_t)(uintptr_t)s);
    return -4;
}

int32_t win_mf_h264_open(
    uint64_t d3d11_dev_ptr, uint32_t width, uint32_t height,
    uint32_t fps, uint32_t bitrate_bps, uint64_t *out_handle, int32_t *out_is_hw) {
    return win_mf_video_open(d3d11_dev_ptr, width, height, fps, bitrate_bps, 0, out_handle, out_is_hw);
}

int32_t win_mf_h264_encode(
    uint64_t handle, uint64_t d3d11_nv12_tex_ptr, int64_t pts_100ns, int32_t force_idr,
    uint64_t *out_data, uint32_t *out_len, int64_t *out_pts, int32_t *out_is_idr) {
    if (out_data) *out_data = 0;
    if (out_len) *out_len = 0;
    if (out_pts) *out_pts = 0;
    if (out_is_idr) *out_is_idr = 0;
    if (handle == 0 || d3d11_nv12_tex_ptr == 0 ||
        !out_data || !out_len || !out_pts || !out_is_idr) {
        return -1;
    }

    MfH264Session *s = (MfH264Session *)(uintptr_t)handle;
    if (!s->mft) return -1;

    ID3D11Texture2D *src_tex = (ID3D11Texture2D *)(uintptr_t)d3d11_nv12_tex_ptr;
    D3D11_TEXTURE2D_DESC sd;
    ID3D11Texture2D_GetDesc(src_tex, &sd);
    if (sd.Format != DXGI_FORMAT_NV12 || sd.Width != s->width || sd.Height != s->height) {
        return -3;
    }

    if (force_idr != 0 && s->codec_api) {
        h264_set_codec_u32(s->codec_api, &kCodecApiForceKeyFrame, 1u);
    }

    IMFSample *in_samp = NULL;
    int in_owned = 0;
    int prep_rc = -1;
    if (s->is_hw) {
        prep_rc = h264_prepare_input_hw(s, src_tex, &in_samp, &in_owned);
        if (prep_rc != 0) {
            prep_rc = h264_prepare_input_staging(s, src_tex, &in_samp, &in_owned);
        }
    } else {
        prep_rc = h264_prepare_input_staging(s, src_tex, &in_samp, &in_owned);
    }
    if (prep_rc != 0 || !in_samp) {
        return -5;
    }

    int64_t dur_100ns = 10000000LL / (int64_t)s->fps;
    (void)IMFSample_SetSampleTime(in_samp, pts_100ns);
    (void)IMFSample_SetSampleDuration(in_samp, dur_100ns);

    s->enc_len = 0u;
    int64_t pkt_pts = pts_100ns;
    int32_t pkt_idr = 0;
    int32_t final_rc = 0;

    if (s->is_async && s->ev_gen) {
        int submitted = 0;
        if (s->pending_need_input > 0) {
            HRESULT hr = IMFTransform_ProcessInput(s->mft, s->in_id, in_samp, 0);
            if (SUCCEEDED(hr)) {
                s->pending_need_input--;
                submitted = 1;
            } else if (hr != MF_E_NOTACCEPTING) {
                final_rc = -10;
                goto enc_done;
            } else {
                s->pending_need_input = 0;
            }
        }

        ULONGLONG deadline = GetTickCount64() + H264_ASYNC_TIMEOUT_MS;
        for (;;) {
            IMFMediaEvent *ev = NULL;
            HRESULT hr = IMFMediaEventGenerator_GetEvent(s->ev_gen, MF_EVENT_FLAG_NO_WAIT, &ev);
            if (hr == MF_E_NO_EVENTS_AVAILABLE) {
                if (GetTickCount64() >= deadline) {
                    if (!submitted || ++s->async_timeouts >= 3) {
                        final_rc = -11;
                    }
                    goto enc_done;
                }
                h264_async_sleep_1ms(s);
                continue;
            }
            if (FAILED(hr) || !ev) {
                final_rc = -10;
                goto enc_done;
            }
            MediaEventType met = MEUnknown;
            hr = IMFMediaEvent_GetType(ev, &met);
            IMFMediaEvent_Release(ev);
            if (FAILED(hr) || met == MEError) {
                final_rc = -10;
                goto enc_done;
            }
            if (met == METransformNeedInput) {
                if (!submitted) {
                    hr = IMFTransform_ProcessInput(s->mft, s->in_id, in_samp, 0);
                    if (FAILED(hr)) { final_rc = -10; goto enc_done; }
                    submitted = 1;
                } else {
                    s->pending_need_input++;
                    break; // Encoder wants next input frame before outputting more.
                }
            } else if (met == METransformHaveOutput) {
                int got_data = 0;
                int32_t prc = h264_pull_one_output(s, pts_100ns, &pkt_pts, &pkt_idr, &got_data);
                if (prc < 0) { final_rc = prc; goto enc_done; }
                if (got_data) {
                    s->async_timeouts = 0;
                    if (submitted) break;
                }
            }
        }
    } else {
        int32_t rc = 0;
        for (int retry = 0; retry <= MAX_NOTACCEPTING_RETRIES; retry++) {
            HRESULT hr = IMFTransform_ProcessInput(s->mft, s->in_id, in_samp, 0);
            if (SUCCEEDED(hr)) {
                break;
            }
            if (hr == MF_E_NOTACCEPTING && retry < MAX_NOTACCEPTING_RETRIES) {
                int got_data = 0;
                int32_t prc = h264_pull_one_output(s, pts_100ns, &pkt_pts, &pkt_idr, &got_data);
                if (prc < 0) { final_rc = prc; goto enc_done; }
                continue;
            }
            rc = -10;
            break;
        }
        if (rc != 0) { final_rc = rc; goto enc_done; }

        for (;;) {
            int got_data = 0;
            int32_t prc = h264_pull_one_output(s, pts_100ns, &pkt_pts, &pkt_idr, &got_data);
            if (prc < 0) { final_rc = prc; goto enc_done; }
            if (prc == 0 || got_data) break;
        }
    }

enc_done:
    if (in_owned && in_samp) {
        IMFSample_Release(in_samp);
    }
    if (final_rc != 0) {
        return final_rc;
    }

    if (s->enc_buf && s->enc_cap > H264_ENC_SHRINK_THRESHOLD && s->enc_len <= H264_ENC_BASE_CAP) {
        uint8_t *shrunk = (uint8_t *)realloc(s->enc_buf, H264_ENC_BASE_CAP);
        if (shrunk) {
            s->enc_buf = shrunk;
            s->enc_cap = H264_ENC_BASE_CAP;
        }
    }

    if (s->enc_len > 0u && s->enc_buf) {
        *out_data = (uint64_t)(uintptr_t)s->enc_buf;
        *out_len = s->enc_len;
        *out_pts = pkt_pts;
        *out_is_idr = pkt_idr;
    }
    return 0;
}

int32_t win_mf_h264_read_seq_header(
    uint64_t handle, uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    if (!out_len) return -1;
    *out_len = 0;
    if (handle == 0) return -1;
    MfH264Session *s = (MfH264Session *)(uintptr_t)handle;
    if (!s->mft) return -1;

    DWORD cap = (dst_cap > (size_t)UINT32_MAX) ? UINT32_MAX : (DWORD)dst_cap;
    IMFMediaType *cur = NULL;
    if (FAILED(IMFTransform_GetOutputCurrentType(s->mft, s->out_id, &cur)) || !cur) {
        return 0;
    }
    UINT32 blob_len = 0;
    HRESULT hr = IMFMediaType_GetBlobSize(cur, &MF_MT_MPEG_SEQUENCE_HEADER, &blob_len);
    if (hr == MF_E_ATTRIBUTENOTFOUND || FAILED(hr) || blob_len == 0u) {
        IMFMediaType_Release(cur);
        *out_len = 0;
        return 0;
    }
    if (!dst || blob_len > cap) {
        IMFMediaType_Release(cur);
        return -2;
    }
    UINT32 got = 0;
    hr = IMFMediaType_GetBlob(cur, &MF_MT_MPEG_SEQUENCE_HEADER, dst, cap, &got);
    IMFMediaType_Release(cur);
    if (FAILED(hr)) {
        *out_len = 0;
        return -1;
    }
    *out_len = got;
    return 0;
}
