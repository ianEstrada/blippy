#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Single-thread WASAPI capture hub (system loopback + optional default mic).
// Fixed power-of-2 ring (zero heap growth after startup) mirroring MAX_POOL=6 philosophy.
// Lock order: g_ctrl_lock (start/stop) | g_ch_lock (slot lifecycle only).
// Ring hot path is lock-free SPSC:
//   Producer (read_ch on wasapi_thread): sole writer of head, last_data_tick, last_qpc_hns.
//   Consumer (win_wasapi_drain_at):      sole writer of tail.

#define MAX_RENDER_CH 4
#define MIC_CH        4
#define MAX_CH        5          // Slots 0..3 = active eRender loopback endpoints; slot 4 = mic
#define RING_FRAMES 65536u       // Power-of-2 (~1.36 s @ 48 kHz) to eliminate wrap discontinuity
#define RING_MASK   (RING_FRAMES - 1u)
#define STALL_FRAMES 4800u       // 100 ms fallback threshold before letting a dry channel yield
#define STALL_MS     100ULL      // Exclude a channel with no frames delivered for > 100 ms

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif

typedef struct {
    // Exclusively owned by wasapi_thread (open/read/close).
    IMMDevice *dev;
    IAudioClient *client;
    IAudioCaptureClient *cap;
    HANDLE ev;
    uint16_t channels;
    // Shared with win_wasapi_drain_at() / win_wasapi_last_qpc_hns() under g_ch_lock (slot lifecycle).
    volatile LONG active;
    int16_t *ring;
    volatile LONG head;
    volatile LONG tail;
    volatile LONG64 last_data_tick;
    volatile LONG64 last_qpc_hns;
    // Lock-free seqlock pair published only when to_write > 0:
    // (last_qpc_hns, last_qpc_head) gives the exact QPC timestamp at ring index last_qpc_head.
    volatile LONG qpc_seq;
    volatile LONG last_qpc_head;
} WasapiCh;

static WasapiCh g_ch[MAX_CH];
static SRWLOCK g_ctrl_lock = SRWLOCK_INIT;
static SRWLOCK g_ch_lock = SRWLOCK_INIT;
static HANDLE g_thread = NULL;
static HANDLE g_stop_ev = NULL;
static volatile LONG g_running = 0;
static volatile LONG g_want_mic = 0;
static volatile LONG g_enable_desk = 1;
static volatile LONG g_desk_vol = 100;
static volatile LONG g_mic_vol = 100;
static wchar_t g_mic_device_id[256];

void win_wasapi_set_mic_device(const uint8_t *id_utf8, size_t len) {
    wchar_t wide[256];
    wide[0] = L'\0';
    if (id_utf8 && len > 0 && len < 1024) {
        int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)id_utf8, (int)len, wide, 255);
        if (n > 0 && n < 256) {
            wide[n] = L'\0';
        } else {
            wide[0] = L'\0';
        }
    }
    AcquireSRWLockExclusive(&g_ctrl_lock);
    lstrcpynW(g_mic_device_id, wide, 256);
    ReleaseSRWLockExclusive(&g_ctrl_lock);
}

void win_wasapi_set_audio_opts(int32_t enable_desk, uint32_t desk_vol, uint32_t mic_vol) {
    if (desk_vol > 200u) desk_vol = 200u;
    if (mic_vol > 200u) mic_vol = 200u;
    InterlockedExchange(&g_enable_desk, enable_desk ? 1 : 0);
    InterlockedExchange(&g_desk_vol, (LONG)desk_vol);
    InterlockedExchange(&g_mic_vol, (LONG)mic_vol);
}

static const GUID kCLSID_MMDeviceEnumerator   = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E } };
static const GUID kIID_IMMDeviceEnumerator    = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6 } };
static const GUID kIID_IMMDeviceCollection    = { 0x0BD7A1BE, 0x7A1A, 0x44DB, { 0x83,0x97,0xCC,0x53,0x92,0x38,0x7B,0x5E } };
static const GUID kIID_IAudioClient           = { 0x1CB9AD4C, 0xDBFA, 0x4c32, { 0xB1,0x78,0xC2,0xF5,0x68,0xA7,0x03,0xB2 } };
static const GUID kIID_IAudioCaptureClient    = { 0xC8ADBD64, 0xE71E, 0x48a0, { 0xA4,0xDE,0x18,0x5C,0x39,0x5C,0xD3,0x17 } };
static const GUID kSubTypeFloat               = { 0x00000003, 0x0000, 0x0010, { 0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71 } };

static wchar_t g_render_ids[MAX_RENDER_CH][256];

static int is_render_id_open(const wchar_t *id, const int ok_render[MAX_RENDER_CH]) {
    if (!id || id[0] == L'\0') return 0;
    for (int i = 0; i < MAX_RENDER_CH; i++) {
        if (ok_render[i] == 0 && g_render_ids[i][0] != L'\0' && wcscmp(g_render_ids[i], id) == 0) {
            return 1;
        }
    }
    return 0;
}

static int open_ch_dev(WasapiCh *c, int is_mic, IMMDevice *pre_dev, const wchar_t *dev_id);

static void open_missing_render_devices(int ok_render[MAX_RENDER_CH]) {
    int free_slot = -1;
    for (int i = 0; i < MAX_RENDER_CH; i++) {
        if (ok_render[i] != 0) { free_slot = i; break; }
    }
    if (free_slot < 0) return;

    IMMDeviceEnumerator *en = NULL;
    if (FAILED(CoCreateInstance(&kCLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &kIID_IMMDeviceEnumerator, (void **)&en)) || !en) {
        return;
    }
    IMMDeviceCollection *col = NULL;
    if (SUCCEEDED(IMMDeviceEnumerator_EnumAudioEndpoints(en, eRender, DEVICE_STATE_ACTIVE, &col)) && col) {
        UINT count = 0u;
        if (SUCCEEDED(IMMDeviceCollection_GetCount(col, &count))) {
            for (UINT i = 0u; i < count; i++) {
                int slot = -1;
                for (int s = 0; s < MAX_RENDER_CH; s++) {
                    if (ok_render[s] != 0) { slot = s; break; }
                }
                if (slot < 0) break;

                IMMDevice *d = NULL;
                if (FAILED(IMMDeviceCollection_Item(col, i, &d)) || !d) continue;
                LPWSTR wid = NULL;
                wchar_t cur_id[256] = { 0 };
                if (SUCCEEDED(IMMDevice_GetId(d, &wid)) && wid) {
                    lstrcpynW(cur_id, wid, 256);
                    CoTaskMemFree(wid);
                }
                if (is_render_id_open(cur_id, ok_render)) {
                    IMMDevice_Release(d);
                    continue;
                }
                if (open_ch_dev(&g_ch[slot], 0, d, cur_id) == 0) {
                    ok_render[slot] = 0;
                    lstrcpynW(g_render_ids[slot], cur_id, 256);
                }
            }
        }
        IMMDeviceCollection_Release(col);
    }
    IMMDeviceEnumerator_Release(en);
}

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

static DWORD channel_mask_for(uint16_t ch) {
    switch (ch) {
    case 1: return 0x4u;    // KSAUDIO_SPEAKER_MONO
    case 2: return 0x3u;    // KSAUDIO_SPEAKER_STEREO
    case 3: return 0x7u;
    case 4: return 0x33u;   // QUAD
    case 5: return 0x37u;
    case 6: return 0x3Fu;   // 5.1
    case 7: return 0x13Fu;
    case 8: return 0x63Fu;  // 7.1
    default: return 0u;
    }
}

static inline float sanitize_unit(float v) {
    if (!(v >= -1.0f && v <= 1.0f)) {
        if (v > 1.0f) return 1.0f;
        if (v < -1.0f) return -1.0f;
        return 0.0f; // NaN -> silence (avoids UB on float->int16_t cast)
    }
    return v;
}

static void release_ch_resources(
    IMMDevice *dev, IAudioClient *client, IAudioCaptureClient *cap,
    HANDLE ev, int16_t *ring) {
    if (client) { IAudioClient_Stop(client); }
    if (cap)    { IAudioCaptureClient_Release(cap); }
    if (client) { IAudioClient_Release(client); }
    if (dev)    { IMMDevice_Release(dev); }
    if (ev)     { CloseHandle(ev); }
    if (ring)   { free(ring); }
}

static int open_ch_dev(WasapiCh *c, int is_mic, IMMDevice *pre_dev, const wchar_t *dev_id) {
    IMMDevice *dev = pre_dev;
    IAudioClient *client = NULL;
    IAudioCaptureClient *cap = NULL;
    HANDLE ev = NULL;
    int16_t *ring = NULL;
    uint16_t ch = 2;
    int rc = -1;

    if (!dev) {
        IMMDeviceEnumerator *en = NULL;
        if (FAILED(CoCreateInstance(&kCLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &kIID_IMMDeviceEnumerator, (void **)&en)) || !en) {
            goto fail;
        }
        if (is_mic) {
            wchar_t mic_id[256];
            AcquireSRWLockShared(&g_ctrl_lock);
            lstrcpynW(mic_id, g_mic_device_id, 256);
            ReleaseSRWLockShared(&g_ctrl_lock);
            if (mic_id[0] != L'\0') {
                IMMDevice *chosen = NULL;
                if (SUCCEEDED(IMMDeviceEnumerator_GetDevice(en, mic_id, &chosen)) && chosen) {
                    DWORD st = 0;
                    if (SUCCEEDED(IMMDevice_GetState(chosen, &st)) && st == DEVICE_STATE_ACTIVE) {
                        dev = chosen;
                    } else {
                        IMMDevice_Release(chosen);
                    }
                }
            }
        }
        HRESULT hr = S_OK;
        if (!dev) {
            hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(
                en, is_mic ? eCapture : eRender, eConsole, &dev);
        }
        IMMDeviceEnumerator_Release(en);
        if (FAILED(hr) || !dev) { rc = -2; goto fail; }
    }

    if (FAILED(IMMDevice_Activate(dev, &kIID_IAudioClient, CLSCTX_ALL, NULL, (void **)&client)) || !client) {
        rc = -3;
        goto fail;
    }
    WAVEFORMATEX *mix = NULL;
    if (SUCCEEDED(IAudioClient_GetMixFormat(client, &mix)) && mix) {
        ch = (mix->nChannels > 0) ? mix->nChannels : 2;
        CoTaskMemFree(mix);
    }
    if (ch == 0 || ch > 8) {
        ch = 2; // Let AUTOCONVERTPCM fold unusual >8ch endpoints down to stereo
    }
    DWORD mask = channel_mask_for(ch);
    if (mask == 0) { rc = -4; goto fail; }

    WAVEFORMATEXTENSIBLE fmt;
    ZeroMemory(&fmt, sizeof(fmt));
    fmt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    fmt.Format.nChannels = ch;
    fmt.Format.nSamplesPerSec = 48000;
    fmt.Format.nBlockAlign = (WORD)(ch * 4);
    fmt.Format.nAvgBytesPerSec = 48000u * (uint32_t)ch * 4u;
    fmt.Format.wBitsPerSample = 32;
    fmt.Format.cbSize = 22;
    fmt.Samples.wValidBitsPerSample = 32;
    fmt.dwChannelMask = mask;
    fmt.SubFormat = kSubTypeFloat;

    DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                  AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                  AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    if (!is_mic) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;

    ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!ev) { rc = -5; goto fail; }
    if (FAILED(IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED, flags, 1000000, 0, &fmt.Format, NULL))) {
        rc = -6;
        goto fail;
    }
    if (FAILED(IAudioClient_SetEventHandle(client, ev))) { rc = -7; goto fail; }
    if (FAILED(IAudioClient_GetService(client, &kIID_IAudioCaptureClient, (void **)&cap)) || !cap) {
        rc = -8;
        goto fail;
    }
    ring = (int16_t *)calloc((size_t)RING_FRAMES * 2u, sizeof(int16_t));
    if (!ring) { rc = -9; goto fail; }
    if (FAILED(IAudioClient_Start(client))) { rc = -10; goto fail; }

    AcquireSRWLockExclusive(&g_ch_lock);
    c->dev = dev;
    c->client = client;
    c->cap = cap;
    c->ev = ev;
    c->channels = ch;
    c->ring = ring;
    InterlockedExchange(&c->head, 0);
    InterlockedExchange(&c->tail, 0);
    InterlockedExchange64(&c->last_data_tick, (LONG64)GetTickCount64());
    InterlockedExchange64(&c->last_qpc_hns, 0);
    InterlockedExchange(&c->qpc_seq, 0);
    InterlockedExchange(&c->last_qpc_head, 0);
    InterlockedExchange(&c->active, 1);
    ReleaseSRWLockExclusive(&g_ch_lock);
    (void)dev_id;
    return 0;

fail:
    release_ch_resources(dev, client, cap, ev, ring);
    return rc;
}

static int open_ch(WasapiCh *c, int is_mic) {
    return open_ch_dev(c, is_mic, NULL, NULL);
}

static void close_ch(WasapiCh *c) {
    AcquireSRWLockExclusive(&g_ch_lock);
    InterlockedExchange(&c->active, 0);
    IMMDevice *dev = c->dev;             c->dev = NULL;
    IAudioClient *client = c->client;    c->client = NULL;
    IAudioCaptureClient *cap = c->cap;   c->cap = NULL;
    HANDLE ev = c->ev;                   c->ev = NULL;
    int16_t *ring = c->ring;             c->ring = NULL;
    InterlockedExchange(&c->head, 0);
    InterlockedExchange(&c->tail, 0);
    InterlockedExchange64(&c->last_data_tick, 0);
    InterlockedExchange64(&c->last_qpc_hns, 0);
    InterlockedExchange(&c->qpc_seq, 0);
    InterlockedExchange(&c->last_qpc_head, 0);
    c->channels = 0;
    ReleaseSRWLockExclusive(&g_ch_lock);

    release_ch_resources(dev, client, cap, ev, ring);
}

static inline int16_t f32_to_i16_scaled(float v, float scale) {
    float s = sanitize_unit(v) * scale;
    if (s > 32767.0f) return 32767;
    if (s < -32768.0f) return -32768;
    return (int16_t)s;
}

static void convert_to_stereo_i16(const float *src, uint16_t ch, uint32_t frames, uint32_t vol, int16_t *dst) {
    if (vol == 0u) {
        memset(dst, 0, (size_t)frames * 2u * sizeof(int16_t));
        return;
    }
    const float scale = (vol == 100u) ? 32767.0f : (32767.0f * (float)vol * 0.01f);
    if (ch == 2) {
        for (uint32_t i = 0; i < frames; i++) {
            dst[(size_t)i * 2u]      = f32_to_i16_scaled(src[(size_t)i * 2u], scale);
            dst[(size_t)i * 2u + 1u] = f32_to_i16_scaled(src[(size_t)i * 2u + 1u], scale);
        }
        return;
    }
    if (ch == 1) {
        for (uint32_t i = 0; i < frames; i++) {
            int16_t s = f32_to_i16_scaled(src[i], scale);
            dst[(size_t)i * 2u]      = s;
            dst[(size_t)i * 2u + 1u] = s;
        }
        return;
    }
    for (uint32_t i = 0; i < frames; i++) {
        const float *f = src + (size_t)i * ch;
        float l = f[0];
        float r = f[1];
        if (ch == 4) {
            // Quad (0x33): FL, FR, BL, BR (no center channel).
            l += f[2] * 0.5f;
            r += f[3] * 0.5f;
        } else if (ch >= 3) {
            // Fold center (index 2) and surround/back pairs (skip LFE index 3).
            float center = f[2] * 0.70710678f;
            l += center;
            r += center;
            if (ch >= 6) {
                l += f[4] * 0.5f;
                r += f[5] * 0.5f;
            }
            if (ch == 7) {
                // 6.1 (0x13F): back center at index 6.
                float bc = f[6] * 0.5f;
                l += bc;
                r += bc;
            } else if (ch >= 8) {
                l += f[6] * 0.5f;
                r += f[7] * 0.5f;
            } else if (ch == 5) {
                l += f[3] * 0.5f;
                r += f[4] * 0.5f;
            }
        }
        dst[(size_t)i * 2u]      = f32_to_i16_scaled(l, scale);
        dst[(size_t)i * 2u + 1u] = f32_to_i16_scaled(r, scale);
    }
}

// Returns 0 on success, -1 if device was lost/invalidated and channel must be closed.
static int read_ch(WasapiCh *c, int is_mic) {
    if (!c->cap || !c->ring) return -1;
    UINT32 pkt = 0;
    int zero_iters = 0;
    for (;;) {
        HRESULT hr = IAudioCaptureClient_GetNextPacketSize(c->cap, &pkt);
        if (FAILED(hr)) return -1;
        if (pkt == 0) return 0;

        BYTE *data = NULL;
        UINT32 frames = 0;
        DWORD flags = 0;
        UINT64 qpc_pos = 0;
        hr = IAudioCaptureClient_GetBuffer(c->cap, &data, &frames, &flags, NULL, &qpc_pos);
        if (hr == AUDCLNT_S_BUFFER_EMPTY) return 0;
        if (FAILED(hr)) return -1;
        if (frames == 0) {
            hr = IAudioCaptureClient_ReleaseBuffer(c->cap, 0);
            if (FAILED(hr)) return -1;
            if (++zero_iters >= 64) return 0;
            continue;
        }
        zero_iters = 0;

        int32_t en_desk = (InterlockedCompareExchange(&g_enable_desk, 0, 0) != 0);
        uint32_t vol = (uint32_t)InterlockedCompareExchange(is_mic ? &g_mic_vol : &g_desk_vol, 0, 0);
        if (vol > 200u) vol = 200u;
        int silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data || (!is_mic && !en_desk) || (vol == 0u);
        uint16_t ch = c->channels;

        // Lock-free SPSC producer: drop newest frames beyond available space (never write c->tail).
        uint32_t head = (uint32_t)InterlockedCompareExchange(&c->head, 0, 0);
        uint32_t tail = (uint32_t)InterlockedCompareExchange(&c->tail, 0, 0);
        uint32_t used = head - tail;
        uint32_t space = (used < RING_FRAMES) ? (RING_FRAMES - used) : 0u;
        uint32_t to_write = (frames < space) ? frames : space;

        if (to_write > 0u) {
            uint32_t in_idx = 0u;
            uint32_t rem = to_write;
            uint32_t pos = head & RING_MASK;
            while (rem > 0u) {
                uint32_t chunk = RING_FRAMES - pos;
                if (chunk > rem) chunk = rem;
                int16_t *dst = c->ring + (size_t)pos * 2u;
                if (silent) {
                    memset(dst, 0, (size_t)chunk * 2u * sizeof(int16_t));
                } else {
                    convert_to_stereo_i16((const float *)data + (size_t)in_idx * ch, ch, chunk, vol, dst);
                }
                in_idx += chunk;
                rem -= chunk;
                pos = 0u;
            }
            // Publish updated head strictly after writing ring samples.
            uint32_t new_head = head + to_write;
            InterlockedExchange(&c->head, (LONG)new_head);
            if (qpc_pos != 0u && (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) == 0u) {
                // qpc_pos is the capture timestamp of the FIRST frame in this packet (at `head`).
                // Compute end timestamp corresponding to `new_head` and publish via lock-free seqlock.
                uint64_t qpc_end = qpc_pos + ((uint64_t)to_write * 10000000ULL) / 48000ULL;
                LONG seq = c->qpc_seq;
                InterlockedExchange(&c->qpc_seq, seq + 1);
                InterlockedExchange64(&c->last_qpc_hns, (LONG64)qpc_end);
                InterlockedExchange(&c->last_qpc_head, (LONG)new_head);
                InterlockedExchange(&c->qpc_seq, seq + 2);
            }
        } else if (qpc_pos != 0u && (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) == 0u) {
            // Ring full (dropped newest): preserve last_qpc_head consistency, do not advance pair.
        }
        ULONGLONG tick_now = GetTickCount64();
        InterlockedExchange64(&c->last_data_tick, (LONG64)tick_now);

        hr = IAudioCaptureClient_ReleaseBuffer(c->cap, frames);
        if (FAILED(hr)) return -1;
    }
}

typedef HANDLE (WINAPI *pfn_AvSetMmThreadCharacteristicsW)(LPCWSTR, LPDWORD);
typedef BOOL (WINAPI *pfn_AvRevertMmThreadCharacteristics)(HANDLE);

static DWORD WINAPI wasapi_thread(LPVOID param) {
    (void)param;
    HRESULT co_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);

    HMODULE avrt_dll = LoadLibraryExW(L"avrt.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    pfn_AvSetMmThreadCharacteristicsW fn_set_mm = NULL;
    pfn_AvRevertMmThreadCharacteristics fn_revert_mm = NULL;
    HANDLE mmcss_handle = NULL;
    if (avrt_dll) {
        fn_set_mm = (pfn_AvSetMmThreadCharacteristicsW)GetProcAddress(avrt_dll, "AvSetMmThreadCharacteristicsW");
        fn_revert_mm = (pfn_AvRevertMmThreadCharacteristics)GetProcAddress(avrt_dll, "AvRevertMmThreadCharacteristics");
        if (fn_set_mm && fn_revert_mm) {
            DWORD task_idx = 0;
            mmcss_handle = fn_set_mm(L"Pro Audio", &task_idx);
        }
    }
    if (!mmcss_handle) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    }

    int ok_render[MAX_RENDER_CH];
    for (int i = 0; i < MAX_RENDER_CH; i++) {
        ok_render[i] = -1;
        g_render_ids[i][0] = L'\0';
    }
    open_missing_render_devices(ok_render);
    int want_mic = (InterlockedCompareExchange(&g_want_mic, 0, 0) != 0);
    int ok_mic = want_mic ? open_ch(&g_ch[MIC_CH], 1) : -1;
    ULONGLONG next_render_scan = GetTickCount64() + 2000ULL;
    ULONGLONG retry_mic_tick = (!want_mic || ok_mic == 0) ? 0ULL : (GetTickCount64() + 1000ULL);

    while (InterlockedCompareExchange(&g_running, 0, 0) != 0) {
        HANDLE hs[1 + MAX_CH];
        DWORD nh = 0;
        hs[nh++] = g_stop_ev;
        for (int i = 0; i < MAX_RENDER_CH; i++) {
            if (ok_render[i] == 0 && g_ch[i].ev) hs[nh++] = g_ch[i].ev;
        }
        if (ok_mic == 0 && g_ch[MIC_CH].ev) hs[nh++] = g_ch[MIC_CH].ev;

        DWORD wait_ms = (nh > 1) ? 100u : 500u;
        WaitForMultipleObjects(nh, hs, FALSE, wait_ms);

        if (InterlockedCompareExchange(&g_running, 0, 0) == 0) break;
        for (int i = 0; i < MAX_RENDER_CH; i++) {
            if (ok_render[i] == 0 && read_ch(&g_ch[i], 0) != 0) {
                close_ch(&g_ch[i]);
                ok_render[i] = -1;
                g_render_ids[i][0] = L'\0';
            }
        }
        if (ok_mic == 0 && read_ch(&g_ch[MIC_CH], 1) != 0) {
            close_ch(&g_ch[MIC_CH]);
            ok_mic = -1;
            retry_mic_tick = GetTickCount64() + 1000ULL;
        }

        ULONGLONG now = GetTickCount64();
        if (now >= next_render_scan) {
            open_missing_render_devices(ok_render);
            next_render_scan = now + 2000ULL;
        }
        if (want_mic && ok_mic != 0 && now >= retry_mic_tick) {
            ok_mic = open_ch(&g_ch[MIC_CH], 1);
            retry_mic_tick = (ok_mic == 0) ? 0ULL : (GetTickCount64() + 1000ULL);
        }
    }

    for (int i = 0; i < MAX_RENDER_CH; i++) {
        if (ok_render[i] == 0) {
            close_ch(&g_ch[i]);
            g_render_ids[i][0] = L'\0';
        }
    }
    if (ok_mic == 0) close_ch(&g_ch[MIC_CH]);
    if (mmcss_handle && fn_revert_mm) {
        fn_revert_mm(mmcss_handle);
    }
    if (avrt_dll) {
        FreeLibrary(avrt_dll);
    }
    if (SUCCEEDED(co_hr)) CoUninitialize();
    return 0;
}

int32_t win_wasapi_start(int32_t enable_mic) {
    AcquireSRWLockExclusive(&g_ctrl_lock);
    if (InterlockedCompareExchange(&g_running, 0, 0) != 0) {
        ReleaseSRWLockExclusive(&g_ctrl_lock);
        return 0;
    }
    InterlockedExchange(&g_want_mic, enable_mic ? 1 : 0);
    g_stop_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_stop_ev) {
        ReleaseSRWLockExclusive(&g_ctrl_lock);
        return -1;
    }
    InterlockedExchange(&g_running, 1);
    g_thread = CreateThread(NULL, 0, wasapi_thread, NULL, 0, NULL);
    if (!g_thread) {
        InterlockedExchange(&g_running, 0);
        CloseHandle(g_stop_ev);
        g_stop_ev = NULL;
        ReleaseSRWLockExclusive(&g_ctrl_lock);
        return -2;
    }
    ReleaseSRWLockExclusive(&g_ctrl_lock);
    return 0;
}

void win_wasapi_stop(void) {
    AcquireSRWLockExclusive(&g_ctrl_lock);
    if (InterlockedExchange(&g_running, 0) == 0 && !g_thread && !g_stop_ev) {
        ReleaseSRWLockExclusive(&g_ctrl_lock);
        return;
    }
    if (g_stop_ev) SetEvent(g_stop_ev);
    if (g_thread) {
        // Always wait for full exit before closing shared handles or allowing restart.
        WaitForSingleObject(g_thread, INFINITE);
        CloseHandle(g_thread);
        g_thread = NULL;
    }
    if (g_stop_ev) {
        CloseHandle(g_stop_ev);
        g_stop_ev = NULL;
    }
    ReleaseSRWLockExclusive(&g_ctrl_lock);
}

int64_t win_wasapi_last_qpc_hns(int32_t ch) {
    int64_t qpc = 0;
    AcquireSRWLockShared(&g_ch_lock);
    if (ch == 0) {
        // Return the newest non-zero QPC timestamp among active render loopback endpoints.
        for (int i = 0; i < MAX_RENDER_CH; i++) {
            if (InterlockedCompareExchange(&g_ch[i].active, 0, 0) != 0) {
                int64_t v = (int64_t)InterlockedCompareExchange64(&g_ch[i].last_qpc_hns, 0, 0);
                if (v > qpc) qpc = v;
            }
        }
    } else if (ch == 1) {
        if (InterlockedCompareExchange(&g_ch[MIC_CH].active, 0, 0) != 0) {
            qpc = (int64_t)InterlockedCompareExchange64(&g_ch[MIC_CH].last_qpc_hns, 0, 0);
        }
    }
    ReleaseSRWLockShared(&g_ch_lock);
    return qpc;
}

static int read_ch_qpc_pair(const WasapiCh *c, int64_t *out_qpc, int32_t *out_dist) {
    for (int tries = 0; tries < 4; tries++) {
        LONG s1 = InterlockedCompareExchange((LONG *)&c->qpc_seq, 0, 0);
        if ((s1 & 1) != 0) continue;
        int64_t qpc = (int64_t)InterlockedCompareExchange64((LONG64 *)&c->last_qpc_hns, 0, 0);
        uint32_t qh = (uint32_t)InterlockedCompareExchange((LONG *)&c->last_qpc_head, 0, 0);
        uint32_t tl = (uint32_t)InterlockedCompareExchange((LONG *)&c->tail, 0, 0);
        LONG s2 = InterlockedCompareExchange((LONG *)&c->qpc_seq, 0, 0);
        if (s1 == s2 && qpc > 0) {
            *out_qpc = qpc;
            *out_dist = (int32_t)(qh - tl);
            return 1;
        }
    }
    return 0;
}

// Returns 1 if a valid (qpc_end_hns, dist_frames_from_tail) pair was obtained (0 otherwise).
// Consumer computes tail timestamp as: qpc_end_hns - (dist_frames * 10_000_000) / 48_000.
int32_t win_wasapi_last_qpc_pending(int32_t ch, int64_t *out_qpc_hns, int32_t *out_dist_frames) {
    if (!out_qpc_hns || !out_dist_frames) return 0;
    *out_qpc_hns = 0;
    *out_dist_frames = 0;
    int32_t found = 0;
    int64_t best_qpc = 0;
    int32_t best_dist = 0;
    AcquireSRWLockShared(&g_ch_lock);
    if (ch == 0) {
        for (int i = 0; i < MAX_RENDER_CH; i++) {
            if (InterlockedCompareExchange(&g_ch[i].active, 0, 0) != 0) {
                int64_t q = 0;
                int32_t d = 0;
                if (read_ch_qpc_pair(&g_ch[i], &q, &d) && q > best_qpc) {
                    best_qpc = q;
                    best_dist = d;
                    found = 1;
                }
            }
        }
    } else if (ch == 1) {
        if (InterlockedCompareExchange(&g_ch[MIC_CH].active, 0, 0) != 0) {
            if (read_ch_qpc_pair(&g_ch[MIC_CH], &best_qpc, &best_dist)) {
                found = 1;
            }
        }
    }
    ReleaseSRWLockShared(&g_ch_lock);
    if (found) {
        *out_qpc_hns = best_qpc;
        *out_dist_frames = best_dist;
    }
    return found;
}

// Mixes up to max_frames stereo i16 from active WASAPI channels into out_pcm + dst_offset_elems.
// out_cap is the element count (int16_t) of out_pcm.
uint32_t win_wasapi_drain_at(int16_t *out_pcm, size_t out_cap, uint32_t dst_offset_elems, uint32_t max_frames) {
    if (!out_pcm || (size_t)dst_offset_elems > out_cap || max_frames == 0) return 0;
    size_t rem_elems = out_cap - (size_t)dst_offset_elems;
    if (rem_elems < 2u) return 0;
    size_t cap_frames = rem_elems / 2u;
    if ((size_t)max_frames > cap_frames) max_frames = (uint32_t)cap_frames;
    int16_t *dst = out_pcm + (size_t)dst_offset_elems;

    AcquireSRWLockShared(&g_ch_lock);
    int active[MAX_CH] = { 0 };
    int stalled[MAX_CH] = { 0 };
    uint32_t avail_ch[MAX_CH] = { 0 };
    uint32_t tail_ch[MAX_CH] = { 0 };
    int active_count = 0;
    int healthy_count = 0;
    uint32_t max_avail = 0;
    uint32_t min_healthy_avail = max_frames;
    uint32_t min_nonzero_avail = max_frames;
    int any_nonzero = 0;

    // Lock-free SPSC consumer: snapshot head (acquire) and tail (single writer).
    // Producer only writes into [head, head + space) and never modifies [tail, head).
    for (int i = 0; i < MAX_CH; i++) {
        if (InterlockedCompareExchange(&g_ch[i].active, 0, 0) == 0 || !g_ch[i].ring) continue;
        active[i] = 1;
        uint32_t head = (uint32_t)InterlockedCompareExchange(&g_ch[i].head, 0, 0);
        uint32_t tail = (uint32_t)InterlockedCompareExchange(&g_ch[i].tail, 0, 0);
        uint32_t n = head - tail;
        avail_ch[i] = n;
        tail_ch[i] = tail;
        active_count++;
        if (n > max_avail) max_avail = n;
        if (n > 0) {
            any_nonzero = 1;
            if (n < min_nonzero_avail) min_nonzero_avail = n;
        }
    }

    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < MAX_CH; i++) {
        if (!active[i]) continue;
        ULONGLONG last_tick = (ULONGLONG)InterlockedCompareExchange64(&g_ch[i].last_data_tick, 0, 0);
        if (avail_ch[i] == 0 && now > last_tick &&
            (now - last_tick) > STALL_MS) {
            // Exclude a channel that delivered no frames for > 100 ms so the healthy channel stays drainable.
            stalled[i] = 1;
            continue;
        }
        healthy_count++;
        if (avail_ch[i] < min_healthy_avail) min_healthy_avail = avail_ch[i];
    }

    uint32_t drain = 0;
    int allow_partial = 0;
    if (active_count > 0 && any_nonzero) {
        if (healthy_count > 0 && min_healthy_avail > 0) {
            drain = min_healthy_avail;
            allow_partial = (healthy_count < active_count);
        } else if (max_avail >= STALL_FRAMES) {
            // Fallback safety valve if a dry channel stalls near the boundary while the other backs up.
            drain = min_nonzero_avail;
            allow_partial = 1;
        }
    }

    if (drain > 0) {
        int wrote_first = 0;
        for (int i = 0; i < MAX_CH; i++) {
            if (!active[i] || stalled[i]) continue;
            if (allow_partial && avail_ch[i] < drain) continue;
            uint32_t tail = tail_ch[i];
            uint32_t pos = tail & RING_MASK;
            uint32_t seg1 = RING_FRAMES - pos;
            if (seg1 > drain) seg1 = drain;
            uint32_t seg2 = drain - seg1;
            const int16_t *ring = g_ch[i].ring;
            const int16_t *src1 = ring + (size_t)pos * 2u;
            size_t n1 = (size_t)seg1 * 2u;
            size_t n2 = (size_t)seg2 * 2u;
            if (!wrote_first) {
                memcpy(dst, src1, n1 * sizeof(int16_t));
                if (n2 > 0) {
                    memcpy(dst + n1, ring, n2 * sizeof(int16_t));
                }
                wrote_first = 1;
            } else {
                for (size_t k = 0; k < n1; k++) {
                    int32_t v = (int32_t)dst[k] + (int32_t)src1[k];
                    if (v > 32767) v = 32767;
                    else if (v < -32768) v = -32768;
                    dst[k] = (int16_t)v;
                }
                if (n2 > 0) {
                    int16_t *dst2 = dst + n1;
                    for (size_t k = 0; k < n2; k++) {
                        int32_t v = (int32_t)dst2[k] + (int32_t)ring[k];
                        if (v > 32767) v = 32767;
                        else if (v < -32768) v = -32768;
                        dst2[k] = (int16_t)v;
                    }
                }
            }
            // Publish updated tail strictly after reading ring samples.
            InterlockedExchange(&g_ch[i].tail, (LONG)(tail + drain));
        }
    }

    ReleaseSRWLockShared(&g_ch_lock);
    return drain;
}

// Direct raw-byte stereo i16 drain at byte offset + fast 64-bit exact digital-zero check (zero mic gating).
uint32_t win_wasapi_drain_bytes_at(
    uint8_t *dst_bytes, size_t dst_cap, size_t dst_off_bytes, uint32_t max_frames, int32_t *out_all_zero) {
    if (out_all_zero) *out_all_zero = 1;
    if (!dst_bytes || (dst_off_bytes & 3u) != 0u || dst_cap < 4u || dst_off_bytes > dst_cap - 4u || max_frames == 0u) return 0u;
    uint32_t drain = win_wasapi_drain_at((int16_t *)dst_bytes, dst_cap / 2u, (uint32_t)(dst_off_bytes / 2u), max_frames);
    if (drain == 0u || !out_all_zero) return drain;
    const uint8_t *p = dst_bytes + dst_off_bytes;
    size_t nbytes = (size_t)drain * 4u;
    size_t nq = nbytes / 8u;
    uint64_t acc = 0u;
    for (size_t i = 0; i < nq; i++) {
        uint64_t w = 0u;
        memcpy(&w, p + i * 8u, 8u);
        acc |= w;
    }
    for (size_t i = nq * 8u; i < nbytes; i++) {
        acc |= p[i];
    }
    *out_all_zero = (acc == 0u) ? 1 : 0;
    return drain;
}
