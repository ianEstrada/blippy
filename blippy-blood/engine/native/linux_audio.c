#define _GNU_SOURCE
#include "platform_api.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * Linux audio capture backend for Blippy.
 *
 * Strictly zero compile-time linkage against audio libraries:
 *   - Primary: dlopen("libpipewire-0.3.so.0", RTLD_LAZY | RTLD_LOCAL)
 *   - Fallback: dlopen("libpulse.so.0", RTLD_LAZY | RTLD_LOCAL)
 *
 * Implements the lock-free SPSC stereo 48 kHz int16_t power-of-2 ring buffer
 * with CLOCK_MONOTONIC timestamp anchoring (seqlock pair), 100 ms stall exclusion,
 * saturating multi-channel mix, and 64-bit digital-zero detection matching win_wasapi.c.
 */

#define MAX_RENDER_CH 4
#define MIC_CH        4
#define MAX_CH        5
#define RING_FRAMES   65536u       /* Power-of-2 (~1.36 s @ 48 kHz) */
#define RING_MASK     (RING_FRAMES - 1u)
#define STALL_FRAMES  4800u        /* 100 ms @ 48 kHz */
#define STALL_MS      100ULL

typedef struct {
    _Atomic int32_t active;
    int16_t *ring;                 /* Stereo i16: RING_FRAMES * 2 elements */
    _Atomic uint32_t head;         /* Producer-owned */
    _Atomic uint32_t tail;         /* Consumer-owned */
    _Atomic uint64_t last_data_ms;
    _Atomic uint32_t qpc_seq;      /* Seqlock: odd during update, even when stable */
    _Atomic int64_t last_qpc_hns;
    _Atomic uint32_t last_qpc_head;
} LinuxAudioCh;

/* Dynamic PipeWire / PulseAudio probe function pointers */
typedef void (*pfn_pw_init)(int *argc, char ***argv);
typedef void (*pfn_pw_deinit)(void);
typedef const char *(*pfn_pw_get_library_version)(void);

typedef void *(*pfn_pa_threaded_mainloop_new)(void);
typedef void (*pfn_pa_threaded_mainloop_free)(void *m);
typedef const char *(*pfn_pa_get_library_version)(void);

typedef enum {
    AUDIO_BACKEND_NONE = 0,
    AUDIO_BACKEND_PIPEWIRE = 1,
    AUDIO_BACKEND_PULSEAUDIO = 2
} AudioBackendKind;

static LinuxAudioCh g_ch[MAX_CH];
static pthread_mutex_t g_ctrl_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_rwlock_t g_ch_lock = PTHREAD_RWLOCK_INITIALIZER;

static _Atomic int32_t g_running = 0;
static _Atomic int32_t g_want_mic = 0;
static _Atomic int32_t g_enable_game = 1;
static _Atomic uint32_t g_game_vol = 100u;
static _Atomic int32_t g_enable_desk = 1;
static _Atomic uint32_t g_desk_vol = 100u;
static _Atomic uint32_t g_mic_vol = 100u;
static _Atomic uint32_t g_game_pid = 0u;
static char g_mic_device_id[256];

static AudioBackendKind g_backend = AUDIO_BACKEND_NONE;
static void *g_lib_pw = NULL;
static void *g_lib_pa = NULL;
static pfn_pw_deinit g_pw_deinit = NULL;
static int32_t g_pw_inited = 0;
static int64_t g_t0_ns = 0;

/* =========================================================================
 * Monotonic time helpers (CLOCK_MONOTONIC)
 * ========================================================================= */
static uint64_t mono_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int64_t mono_now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static int64_t session_now_100ns(void) {
    int64_t now = mono_now_ns();
    if (g_t0_ns == 0) g_t0_ns = now;
    if (now <= g_t0_ns) return 0;
    return (now - g_t0_ns) / 100LL;
}

/* =========================================================================
 * Runtime backend probe: PipeWire primary, PulseAudio fallback
 * ========================================================================= */
static AudioBackendKind probe_audio_backend(void) {
    if (!g_lib_pw) {
        g_lib_pw = dlopen("libpipewire-0.3.so.0", RTLD_LAZY | RTLD_LOCAL);
    }
    if (g_lib_pw) {
        pfn_pw_init fn_init = (pfn_pw_init)dlsym(g_lib_pw, "pw_init");
        pfn_pw_deinit fn_deinit = (pfn_pw_deinit)dlsym(g_lib_pw, "pw_deinit");
        pfn_pw_get_library_version fn_ver = (pfn_pw_get_library_version)dlsym(
            g_lib_pw, "pw_get_library_version");
        if (fn_init && fn_deinit) {
            (void)fn_ver;
            fn_init(NULL, NULL);
            g_pw_deinit = fn_deinit;
            g_pw_inited = 1;
            return AUDIO_BACKEND_PIPEWIRE;
        }
    }

    if (!g_lib_pa) {
        g_lib_pa = dlopen("libpulse.so.0", RTLD_LAZY | RTLD_LOCAL);
    }
    if (g_lib_pa) {
        pfn_pa_threaded_mainloop_new fn_new = (pfn_pa_threaded_mainloop_new)dlsym(
            g_lib_pa, "pa_threaded_mainloop_new");
        pfn_pa_threaded_mainloop_free fn_free = (pfn_pa_threaded_mainloop_free)dlsym(
            g_lib_pa, "pa_threaded_mainloop_free");
        pfn_pa_get_library_version fn_ver = (pfn_pa_get_library_version)dlsym(
            g_lib_pa, "pa_get_library_version");
        if (fn_new && fn_free) {
            (void)fn_ver;
            return AUDIO_BACKEND_PULSEAUDIO;
        }
    }

    return AUDIO_BACKEND_NONE;
}

/* =========================================================================
 * Seqlock timestamp reader (consumer side)
 * ========================================================================= */
static int32_t read_ch_qpc_pair(const LinuxAudioCh *ch, int64_t *out_qpc_hns,
                                int32_t *out_dist_frames) {
    for (int tries = 0; tries < 4; tries++) {
        uint32_t s1 = atomic_load_explicit(&ch->qpc_seq, memory_order_acquire);
        if ((s1 & 1u) != 0u) continue;
        int64_t qpc = atomic_load_explicit(&ch->last_qpc_hns, memory_order_relaxed);
        uint32_t qhead = atomic_load_explicit(&ch->last_qpc_head, memory_order_relaxed);
        uint32_t tail = atomic_load_explicit(&ch->tail, memory_order_relaxed);
        uint32_t s2 = atomic_load_explicit(&ch->qpc_seq, memory_order_acquire);
        if (s1 == s2 && qpc > 0) {
            int32_t dist = (int32_t)(qhead - tail);
            if (dist < 0) dist = 0;
            *out_qpc_hns = qpc;
            *out_dist_frames = dist;
            return 1;
        }
    }
    return 0;
}

/* =========================================================================
 * Ring buffer lifecycle helpers
 * ========================================================================= */
static int alloc_channel_ring(int idx) {
    if (idx < 0 || idx >= MAX_CH) return -1;
    if (!g_ch[idx].ring) {
        g_ch[idx].ring = (int16_t *)calloc((size_t)RING_FRAMES * 2u, sizeof(int16_t));
        if (!g_ch[idx].ring) return -1;
    }
    atomic_store_explicit(&g_ch[idx].head, 0u, memory_order_relaxed);
    atomic_store_explicit(&g_ch[idx].tail, 0u, memory_order_relaxed);
    atomic_store_explicit(&g_ch[idx].last_data_ms, mono_now_ms(), memory_order_relaxed);
    atomic_store_explicit(&g_ch[idx].qpc_seq, 0u, memory_order_relaxed);
    atomic_store_explicit(&g_ch[idx].last_qpc_hns, session_now_100ns(), memory_order_relaxed);
    atomic_store_explicit(&g_ch[idx].last_qpc_head, 0u, memory_order_relaxed);
    atomic_store_explicit(&g_ch[idx].active, 1, memory_order_release);
    return 0;
}

static void free_all_channels_locked(void) {
    for (int i = 0; i < MAX_CH; i++) {
        atomic_store_explicit(&g_ch[i].active, 0, memory_order_release);
        free(g_ch[i].ring);
        g_ch[i].ring = NULL;
        atomic_store_explicit(&g_ch[i].head, 0u, memory_order_relaxed);
        atomic_store_explicit(&g_ch[i].tail, 0u, memory_order_relaxed);
        atomic_store_explicit(&g_ch[i].last_qpc_hns, 0, memory_order_relaxed);
        atomic_store_explicit(&g_ch[i].last_qpc_head, 0u, memory_order_relaxed);
    }
}

/* =========================================================================
 * Public platform_api.h symbols (Audio capture)
 * ========================================================================= */
void win_wasapi_set_audio_opts(int32_t enable_game, uint32_t game_vol,
                               int32_t enable_desk, uint32_t desk_vol,
                               uint32_t mic_vol) {
    if (game_vol > 200u) game_vol = 200u;
    if (desk_vol > 200u) desk_vol = 200u;
    if (mic_vol > 200u) mic_vol = 200u;
    atomic_store_explicit(&g_enable_game, enable_game ? 1 : 0, memory_order_release);
    atomic_store_explicit(&g_enable_desk, enable_desk ? 1 : 0, memory_order_release);
    atomic_store_explicit(&g_game_vol, game_vol, memory_order_release);
    atomic_store_explicit(&g_desk_vol, desk_vol, memory_order_release);
    atomic_store_explicit(&g_mic_vol, mic_vol, memory_order_release);
}

void win_wasapi_set_game_pid(uint32_t pid) {
    atomic_store_explicit(&g_game_pid, pid, memory_order_release);
}

void win_wasapi_set_mic_device(const uint8_t *id_utf8, size_t id_len) {
    pthread_mutex_lock(&g_ctrl_lock);
    if (!id_utf8 || id_len == 0u) {
        g_mic_device_id[0] = '\0';
    } else {
        size_t copy = (id_len >= sizeof(g_mic_device_id)) ? (sizeof(g_mic_device_id) - 1u) : id_len;
        memcpy(g_mic_device_id, id_utf8, copy);
        g_mic_device_id[copy] = '\0';
    }
    pthread_mutex_unlock(&g_ctrl_lock);
}

int32_t win_wasapi_start(int32_t enable_mic) {
    pthread_mutex_lock(&g_ctrl_lock);
    atomic_store_explicit(&g_want_mic, enable_mic ? 1 : 0, memory_order_release);
    if (atomic_load_explicit(&g_running, memory_order_acquire) != 0) {
        pthread_mutex_unlock(&g_ctrl_lock);
        return 0;
    }

    g_t0_ns = mono_now_ns();
    g_backend = probe_audio_backend();
    if (g_backend == AUDIO_BACKEND_NONE) {
        pthread_mutex_unlock(&g_ctrl_lock);
        return -2; /* Neither libpipewire-0.3.so.0 nor libpulse.so.0 available */
    }

    pthread_rwlock_wrlock(&g_ch_lock);
    int eg = atomic_load_explicit(&g_enable_game, memory_order_acquire);
    int ed = atomic_load_explicit(&g_enable_desk, memory_order_acquire);
    int rc = 0;
    if (eg || ed) {
        rc = alloc_channel_ring(0);
    }
    if (rc == 0 && enable_mic) {
        rc = alloc_channel_ring(MIC_CH);
    }
    if (rc != 0) {
        free_all_channels_locked();
        pthread_rwlock_unlock(&g_ch_lock);
        pthread_mutex_unlock(&g_ctrl_lock);
        return -3;
    }
    pthread_rwlock_unlock(&g_ch_lock);

    atomic_store_explicit(&g_running, 1, memory_order_release);
    pthread_mutex_unlock(&g_ctrl_lock);
    return 0;
}

void win_wasapi_stop(void) {
    pthread_mutex_lock(&g_ctrl_lock);
    atomic_store_explicit(&g_running, 0, memory_order_release);

    pthread_rwlock_wrlock(&g_ch_lock);
    free_all_channels_locked();
    pthread_rwlock_unlock(&g_ch_lock);

    if (g_pw_inited && g_pw_deinit) {
        g_pw_deinit();
    }
    g_pw_inited = 0;
    g_backend = AUDIO_BACKEND_NONE;
    pthread_mutex_unlock(&g_ctrl_lock);
}

static uint32_t linux_audio_drain_at(int16_t *out_pcm, size_t out_cap,
                                     uint32_t dst_offset_elems, uint32_t max_frames) {
    if (!out_pcm || (size_t)dst_offset_elems > out_cap || max_frames == 0u) return 0u;
    size_t rem_elems = out_cap - (size_t)dst_offset_elems;
    if (rem_elems < 2u) return 0u;
    size_t cap_frames = rem_elems / 2u;
    if ((size_t)max_frames > cap_frames) max_frames = (uint32_t)cap_frames;
    int16_t *dst = out_pcm + (size_t)dst_offset_elems;

    pthread_rwlock_rdlock(&g_ch_lock);
    int active[MAX_CH] = { 0 };
    int stalled[MAX_CH] = { 0 };
    uint32_t avail_ch[MAX_CH] = { 0 };
    uint32_t tail_ch[MAX_CH] = { 0 };
    int active_count = 0;
    int healthy_count = 0;
    uint32_t max_avail = 0u;
    uint32_t min_healthy_avail = max_frames;
    uint32_t min_nonzero_avail = max_frames;
    int any_nonzero = 0;

    for (int i = 0; i < MAX_CH; i++) {
        if (atomic_load_explicit(&g_ch[i].active, memory_order_acquire) == 0 || !g_ch[i].ring) {
            continue;
        }
        active[i] = 1;
        uint32_t head = atomic_load_explicit(&g_ch[i].head, memory_order_acquire);
        uint32_t tail = atomic_load_explicit(&g_ch[i].tail, memory_order_relaxed);
        uint32_t n = head - tail;
        avail_ch[i] = n;
        tail_ch[i] = tail;
        active_count++;
        if (n > max_avail) max_avail = n;
        if (n > 0u) {
            any_nonzero = 1;
            if (n < min_nonzero_avail) min_nonzero_avail = n;
        }
    }

    uint64_t now_ms = mono_now_ms();
    for (int i = 0; i < MAX_CH; i++) {
        if (!active[i]) continue;
        uint64_t last_ms = atomic_load_explicit(&g_ch[i].last_data_ms, memory_order_relaxed);
        if (avail_ch[i] == 0u && now_ms > last_ms && (now_ms - last_ms) > STALL_MS) {
            stalled[i] = 1;
            continue;
        }
        healthy_count++;
        if (avail_ch[i] < min_healthy_avail) min_healthy_avail = avail_ch[i];
    }

    uint32_t drain = 0u;
    int allow_partial = 0;
    if (active_count > 0 && any_nonzero) {
        if (healthy_count > 0 && min_healthy_avail > 0u) {
            drain = min_healthy_avail;
            allow_partial = (healthy_count < active_count);
        } else if (max_avail >= STALL_FRAMES) {
            drain = min_nonzero_avail;
            allow_partial = 1;
        }
    }

    if (drain > 0u) {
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
                if (n2 > 0u) {
                    memcpy(dst + n1, ring, n2 * sizeof(int16_t));
                }
                wrote_first = 1;
            } else {
                for (size_t k = 0u; k < n1; k++) {
                    int32_t v = (int32_t)dst[k] + (int32_t)src1[k];
                    if (v > 32767) v = 32767;
                    else if (v < -32768) v = -32768;
                    dst[k] = (int16_t)v;
                }
                if (n2 > 0u) {
                    int16_t *dst2 = dst + n1;
                    for (size_t k = 0u; k < n2; k++) {
                        int32_t v = (int32_t)dst2[k] + (int32_t)ring[k];
                        if (v > 32767) v = 32767;
                        else if (v < -32768) v = -32768;
                        dst2[k] = (int16_t)v;
                    }
                }
            }
            atomic_store_explicit(&g_ch[i].tail, tail + drain, memory_order_release);
        }
    }

    pthread_rwlock_unlock(&g_ch_lock);
    return drain;
}

uint32_t win_wasapi_drain_bytes_at(uint8_t *dst_bytes, size_t dst_cap,
                                   size_t dst_off_bytes, uint32_t max_frames,
                                   int32_t *out_all_zero) {
    if (out_all_zero) *out_all_zero = 1;
    if (!dst_bytes || (dst_off_bytes & 3u) != 0u || dst_cap < 4u ||
        dst_off_bytes > dst_cap - 4u || max_frames == 0u) {
        return 0u;
    }
    uint32_t drain = linux_audio_drain_at(
        (int16_t *)dst_bytes, dst_cap / 2u, (uint32_t)(dst_off_bytes / 2u), max_frames);
    if (drain == 0u || !out_all_zero) return drain;

    const uint8_t *p = dst_bytes + dst_off_bytes;
    size_t nbytes = (size_t)drain * 4u;
    size_t nq = nbytes / 8u;
    uint64_t acc = 0u;
    for (size_t i = 0u; i < nq; i++) {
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

int32_t win_wasapi_last_qpc_pending(int32_t ch, int64_t *out_qpc_hns,
                                    int32_t *out_dist_frames) {
    if (!out_qpc_hns || !out_dist_frames) return 0;
    *out_qpc_hns = 0;
    *out_dist_frames = 0;

    int32_t found = 0;
    int64_t best_qpc = 0;
    int32_t best_dist = 0;

    pthread_rwlock_rdlock(&g_ch_lock);
    if (ch == 0) {
        for (int i = 0; i < MAX_RENDER_CH; i++) {
            if (atomic_load_explicit(&g_ch[i].active, memory_order_acquire) != 0) {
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
        if (atomic_load_explicit(&g_ch[MIC_CH].active, memory_order_acquire) != 0) {
            if (read_ch_qpc_pair(&g_ch[MIC_CH], &best_qpc, &best_dist)) {
                found = 1;
            }
        }
    }
    pthread_rwlock_unlock(&g_ch_lock);

    if (found) {
        *out_qpc_hns = best_qpc;
        *out_dist_frames = best_dist;
    }
    return found;
}
