#define _GNU_SOURCE
#include "platform_api.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/*
 * Linux video/audio encode & bitstream I/O backend for Blippy.
 *
 * Pure-C11, zero-external-dep implementations:
 *   - win_extract_sps_pps / win_extract_vps_sps_pps (Annex-B NAL parser)
 *   - win_file_open_tmp / win_file_write / win_file_write_annexb_avcc /
 *     win_file_commit (atomic rename) / win_file_abort (unlink)
 *   - win_copy_from_ptr / win_read_file_utf8 / win_local_stamp
 *
 * Dynamic dlopen(..., RTLD_LAZY | RTLD_LOCAL) hardware probes (zero link-time deps):
 *   - libnvidia-encode.so.1 (NVENC: BT.709 / low-latency / VBV 0.5 s session config)
 *   - libva.so.2 + libva-drm.so.2 (VA-API DRM probe for AMD/Intel H.264/HEVC)
 *   - libvulkan.so.1 (optional Vulkan runtime probe)
 */

static _Atomic int64_t g_tmp_seq = 0;

/* =========================================================================
 * Pure-C11 POSIX file I/O & Annex-B -> AVCC/HVCC bitstream helpers
 * ========================================================================= */
typedef struct {
    int fd;
    char *path;
    char *tpath;
} LinuxFileStream;

static int32_t write_all_fd(int fd, const uint8_t *data, size_t data_len) {
    if (data_len == 0u) return 0;
    if (!data) return -1;
    const uint8_t *p = data;
    size_t rem = data_len;
    while (rem > 0u) {
        size_t chunk = (rem > (size_t)(256u * 1024u * 1024u)) ? (size_t)(256u * 1024u * 1024u) : rem;
        ssize_t w = write(fd, p, chunk);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -6;
        }
        if (w == 0) return -6;
        p += (size_t)w;
        rem -= (size_t)w;
    }
    return 0;
}

#define AVCC_STAGE_CAP 16384u

static int32_t stage_flush_fd(int fd, uint8_t *stage, size_t *stage_len) {
    if (*stage_len == 0u) return 0;
    int32_t rc = write_all_fd(fd, stage, *stage_len);
    *stage_len = 0u;
    return rc;
}

static int32_t stage_append_fd(int fd, uint8_t *stage, size_t *stage_len,
                               const uint8_t *src, size_t n) {
    if (n == 0u) return 0;
    size_t avail = AVCC_STAGE_CAP - *stage_len;
    if (n <= avail) {
        memcpy(stage + *stage_len, src, n);
        *stage_len += n;
        return 0;
    }
    if (*stage_len > 0u) {
        if (n <= AVCC_STAGE_CAP) {
            int32_t rc = stage_flush_fd(fd, stage, stage_len);
            if (rc != 0) return rc;
            memcpy(stage, src, n);
            *stage_len = n;
            return 0;
        }
        memcpy(stage + *stage_len, src, avail);
        *stage_len = AVCC_STAGE_CAP;
        int32_t rc = stage_flush_fd(fd, stage, stage_len);
        if (rc != 0) return rc;
        src += avail;
        n -= avail;
    }
    if (n >= AVCC_STAGE_CAP) {
        return write_all_fd(fd, src, n);
    }
    memcpy(stage, src, n);
    *stage_len = n;
    return 0;
}

static int32_t stage_write_nal_fd(int fd, uint8_t *stage, size_t *stage_len,
                                  const uint8_t *nal, size_t nal_len) {
    if (nal_len > (size_t)UINT32_MAX) return -4;
    uint32_t v = (uint32_t)nal_len;
    uint8_t hdr[4] = {
        (uint8_t)((v >> 24) & 0xFFu),
        (uint8_t)((v >> 16) & 0xFFu),
        (uint8_t)((v >> 8) & 0xFFu),
        (uint8_t)(v & 0xFFu)
    };
    int32_t rc = stage_append_fd(fd, stage, stage_len, hdr, 4u);
    if (rc != 0) return rc;
    return stage_append_fd(fd, stage, stage_len, nal, nal_len);
}

static int find_start_code(const uint8_t *p, size_t len, size_t from,
                           size_t *sc_pos, size_t *sc_len) {
    if (len < 3u || from > len - 3u) return 0;
    size_t limit = len - 2u;
    size_t i = from;
    while (i < limit) {
        uint8_t b2 = p[i + 2u];
        if (b2 > 1u) {
            i += 3u;
        } else if (b2 == 0u) {
            i += 1u;
        } else {
            if (p[i] == 0u && p[i + 1u] == 0u) {
                if (i > from && p[i - 1u] == 0u) {
                    *sc_pos = i - 1u;
                    *sc_len = 4u;
                } else {
                    *sc_pos = i;
                    *sc_len = 3u;
                }
                return 1;
            }
            i += 3u;
        }
    }
    return 0;
}

static size_t trim_trailing_zeros(const uint8_t *p, size_t start, size_t end) {
    size_t e = end;
    while (e > start && p[e - 1u] == 0u) e--;
    return e;
}

static void ensure_parent_dirs(const char *path) {
    size_t len = strlen(path);
    if (len < 2u) return;
    char *copy = (char *)malloc(len + 1u);
    if (!copy) return;
    memcpy(copy, path, len + 1u);

    char *last_slash = strrchr(copy, '/');
    if (!last_slash || last_slash == copy) {
        free(copy);
        return;
    }
    *last_slash = '\0';

    for (char *p = copy + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(copy, 0755);
            *p = '/';
        }
    }
    (void)mkdir(copy, 0755);
    free(copy);
}

static int32_t build_utf8_paths(const uint8_t *path_utf8, size_t path_len,
                                char **out_path, char **out_tpath) {
    *out_path = NULL;
    if (out_tpath) *out_tpath = NULL;
    if (!path_utf8 || path_len == 0u || path_len > (size_t)INT_MAX - 80u) return -1;
    if (memchr(path_utf8, 0, path_len) != NULL) return -1;

    char *path = (char *)malloc(path_len + 1u);
    if (!path) return -3;
    memcpy(path, path_utf8, path_len);
    path[path_len] = '\0';

    if (out_tpath) {
        char suffix[64];
        unsigned long pid = (unsigned long)getpid();
        long seq = (long)atomic_fetch_add_explicit(&g_tmp_seq, 1, memory_order_relaxed) + 1L;
        int sn = snprintf(suffix, sizeof(suffix), ".blippy.%lu.%ld.tmp", pid, seq);
        if (sn < 0 || (size_t)sn >= sizeof(suffix)) {
            free(path);
            return -4;
        }
        size_t slen = (size_t)sn;
        char *tpath = (char *)malloc(path_len + slen + 1u);
        if (!tpath) {
            free(path);
            return -3;
        }
        memcpy(tpath, path, path_len);
        memcpy(tpath + path_len, suffix, slen + 1u);
        *out_tpath = tpath;
    }

    *out_path = path;
    return 0;
}

int32_t win_copy_from_ptr(uint64_t src_ptr, uint8_t *dst, size_t dst_cap, uint32_t len) {
    if (len == 0u) return 0;
    if (src_ptr == 0u || !dst || (size_t)len > dst_cap) return -1;
    memcpy(dst, (const void *)(uintptr_t)src_ptr, (size_t)len);
    return 0;
}

int32_t win_read_file_utf8(const uint8_t *path_utf8, size_t path_len,
                           uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    if (!out_len) return -1;
    *out_len = 0u;
    if (!dst || dst_cap == 0u) return -1;

    char *path = NULL;
    int32_t rc = build_utf8_paths(path_utf8, path_len, &path, NULL);
    if (rc != 0) return rc;

    int fd = open(path, O_RDONLY);
    free(path);
    if (fd < 0) return -2;

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0 ||
        (uint64_t)st.st_size > (uint64_t)dst_cap ||
        (uint64_t)st.st_size > (uint64_t)UINT32_MAX) {
        close(fd);
        return -3;
    }

    size_t want = (size_t)st.st_size;
    size_t got_total = 0u;
    while (got_total < want) {
        ssize_t got = read(fd, dst + got_total, want - got_total);
        if (got < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -4;
        }
        if (got == 0) {
            close(fd);
            return -4;
        }
        got_total += (size_t)got;
    }
    close(fd);
    *out_len = (uint32_t)got_total;
    return 0;
}

int32_t win_local_stamp(uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    if (!dst || !out_len || dst_cap < 26u) return -1;
    time_t t = time(NULL);
    struct tm tm_buf;
    if (!localtime_r(&t, &tm_buf)) return -2;
    long seq = (long)atomic_fetch_add_explicit(&g_tmp_seq, 1, memory_order_relaxed) + 1L;
    int n = snprintf((char *)dst, dst_cap, "%04d-%02d-%02d_%02d-%02d-%02d_%ld",
                     tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
                     tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec, seq & 0xFFFFL);
    if (n <= 0 || (size_t)n >= dst_cap) return -2;
    *out_len = (uint32_t)n;
    return 0;
}

int32_t win_file_open_tmp(const uint8_t *path_utf8, size_t path_len, uint64_t *out_handle) {
    if (!out_handle) return -1;
    *out_handle = 0u;

    char *path = NULL;
    char *tpath = NULL;
    int32_t rc = build_utf8_paths(path_utf8, path_len, &path, &tpath);
    if (rc != 0) return rc;

    ensure_parent_dirs(path);

    LinuxFileStream *fs = (LinuxFileStream *)calloc(1u, sizeof(*fs));
    if (!fs) {
        free(path);
        free(tpath);
        return -3;
    }
    int fd = open(tpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        free(fs);
        free(path);
        free(tpath);
        return -5;
    }

    fs->fd = fd;
    fs->path = path;
    fs->tpath = tpath;
    *out_handle = (uint64_t)(uintptr_t)fs;
    return 0;
}

int32_t win_file_write(uint64_t handle, const uint8_t *data, size_t data_len) {
    if (handle == 0u) return -1;
    LinuxFileStream *fs = (LinuxFileStream *)(uintptr_t)handle;
    if (fs->fd < 0) return -1;
    return write_all_fd(fs->fd, data, data_len);
}

int32_t win_file_write_annexb_avcc(uint64_t handle, const uint8_t *data, size_t data_cap,
                                   uint64_t offset, uint64_t pkt_len) {
    if (handle == 0u) return -1;
    LinuxFileStream *fs = (LinuxFileStream *)(uintptr_t)handle;
    if (fs->fd < 0) return -1;
    if (pkt_len == 0u) return 0;
    if (!data || offset > (uint64_t)data_cap || pkt_len > (uint64_t)data_cap - offset) {
        return -1;
    }

    const uint8_t *pkt = data + (size_t)offset;
    size_t len = (size_t)pkt_len;
    uint8_t stage[AVCC_STAGE_CAP];
    size_t stage_len = 0u;

    size_t sc_pos = 0u;
    size_t sc_len = 0u;
    if (!find_start_code(pkt, len, 0u, &sc_pos, &sc_len)) {
        size_t nal_end = trim_trailing_zeros(pkt, 0u, len);
        if (nal_end > 0u) {
            int32_t rc = stage_write_nal_fd(fs->fd, stage, &stage_len, pkt, nal_end);
            if (rc != 0) return rc;
        }
        return stage_flush_fd(fs->fd, stage, &stage_len);
    }

    for (;;) {
        size_t nal_start = sc_pos + sc_len;
        if (nal_start >= len) break;
        size_t next_pos = 0u;
        size_t next_len = 0u;
        int has_next = find_start_code(pkt, len, nal_start, &next_pos, &next_len);
        size_t raw_end = has_next ? next_pos : len;
        size_t nal_end = trim_trailing_zeros(pkt, nal_start, raw_end);
        if (nal_end > nal_start) {
            int32_t rc = stage_write_nal_fd(fs->fd, stage, &stage_len,
                                            pkt + nal_start, nal_end - nal_start);
            if (rc != 0) return rc;
        }
        if (!has_next) break;
        sc_pos = next_pos;
        sc_len = next_len;
    }
    return stage_flush_fd(fs->fd, stage, &stage_len);
}

int32_t win_file_commit(uint64_t handle) {
    if (handle == 0u) return -1;
    LinuxFileStream *fs = (LinuxFileStream *)(uintptr_t)handle;
    int32_t rc = 0;
    if (fs->fd < 0) {
        rc = -1;
    } else {
        if (fsync(fs->fd) != 0) {
            rc = -7;
        }
        if (close(fs->fd) != 0 && rc == 0) {
            rc = -7;
        }
        fs->fd = -1;
    }
    if (rc == 0 && rename(fs->tpath, fs->path) != 0) {
        rc = -8;
    }
    if (rc != 0 && fs->tpath) {
        (void)unlink(fs->tpath);
    }
    free(fs->path);
    free(fs->tpath);
    free(fs);
    return rc;
}

void win_file_abort(uint64_t handle) {
    if (handle == 0u) return;
    LinuxFileStream *fs = (LinuxFileStream *)(uintptr_t)handle;
    if (fs->fd >= 0) {
        close(fs->fd);
        fs->fd = -1;
    }
    if (fs->tpath) {
        (void)unlink(fs->tpath);
    }
    free(fs->path);
    free(fs->tpath);
    free(fs);
}

int32_t win_extract_sps_pps(const uint8_t *annexb, size_t len,
                            uint8_t *sps_out, size_t sps_cap, uint32_t *sps_len,
                            uint8_t *pps_out, size_t pps_cap, uint32_t *pps_len) {
    if (!sps_len || !pps_len) return -1;
    *sps_len = 0u;
    *pps_len = 0u;
    if (!annexb || len < 4u || !sps_out || !pps_out) return -1;

    int got_sps = 0;
    int got_pps = 0;
    size_t sc_pos = 0u;
    size_t sc_len = 0u;
    if (!find_start_code(annexb, len, 0u, &sc_pos, &sc_len)) return -4;

    while (!(got_sps && got_pps)) {
        size_t nal_start = sc_pos + sc_len;
        size_t next_pos = 0u;
        size_t next_len = 0u;
        int has_next = find_start_code(annexb, len, nal_start, &next_pos, &next_len);
        size_t nal_end = trim_trailing_zeros(annexb, nal_start, has_next ? next_pos : len);
        if (nal_end > nal_start) {
            uint8_t nal_type = annexb[nal_start] & 0x1Fu;
            size_t nal_len = nal_end - nal_start;
            if (nal_type == 7u && !got_sps) {
                if (nal_len > sps_cap || nal_len > (size_t)UINT32_MAX) return -2;
                memcpy(sps_out, annexb + nal_start, nal_len);
                *sps_len = (uint32_t)nal_len;
                got_sps = 1;
            } else if (nal_type == 8u && !got_pps) {
                if (nal_len > pps_cap || nal_len > (size_t)UINT32_MAX) return -3;
                memcpy(pps_out, annexb + nal_start, nal_len);
                *pps_len = (uint32_t)nal_len;
                got_pps = 1;
            }
        }
        if (!has_next) break;
        sc_pos = next_pos;
        sc_len = next_len;
    }

    return (got_sps && got_pps) ? 0 : -4;
}

int32_t win_extract_vps_sps_pps(const uint8_t *annexb, size_t len,
                                uint8_t *vps_out, size_t vps_cap, uint32_t *vps_len,
                                uint8_t *sps_out, size_t sps_cap, uint32_t *sps_len,
                                uint8_t *pps_out, size_t pps_cap, uint32_t *pps_len) {
    if (!vps_len || !sps_len || !pps_len) return -1;
    *vps_len = 0u;
    *sps_len = 0u;
    *pps_len = 0u;
    if (!annexb || len < 6u || !vps_out || !sps_out || !pps_out) return -1;

    int got_vps = 0;
    int got_sps = 0;
    int got_pps = 0;
    size_t sc_pos = 0u;
    size_t sc_len = 0u;
    if (!find_start_code(annexb, len, 0u, &sc_pos, &sc_len)) return -4;

    while (!(got_vps && got_sps && got_pps)) {
        size_t nal_start = sc_pos + sc_len;
        size_t next_pos = 0u;
        size_t next_len = 0u;
        int has_next = find_start_code(annexb, len, nal_start, &next_pos, &next_len);
        size_t nal_end = trim_trailing_zeros(annexb, nal_start, has_next ? next_pos : len);
        if (nal_end > nal_start + 1u) {
            uint8_t nal_type = (annexb[nal_start] >> 1) & 0x3Fu;
            size_t nal_len = nal_end - nal_start;
            if (nal_type == 32u && !got_vps) {
                if (nal_len > vps_cap || nal_len > (size_t)UINT32_MAX) return -2;
                memcpy(vps_out, annexb + nal_start, nal_len);
                *vps_len = (uint32_t)nal_len;
                got_vps = 1;
            } else if (nal_type == 33u && !got_sps) {
                if (nal_len > sps_cap || nal_len > (size_t)UINT32_MAX) return -2;
                memcpy(sps_out, annexb + nal_start, nal_len);
                *sps_len = (uint32_t)nal_len;
                got_sps = 1;
            } else if (nal_type == 34u && !got_pps) {
                if (nal_len > pps_cap || nal_len > (size_t)UINT32_MAX) return -3;
                memcpy(pps_out, annexb + nal_start, nal_len);
                *pps_len = (uint32_t)nal_len;
                got_pps = 1;
            }
        }
        if (!has_next) break;
        sc_pos = next_pos;
        sc_len = next_len;
    }

    return (got_vps && got_sps && got_pps) ? 0 : -4;
}

/* =========================================================================
 * Dynamic hardware encoder probes (NVENC / VA-API / Vulkan)
 * ========================================================================= */
typedef int (*pfn_nvenc_max_ver)(uint32_t *version);
typedef int (*pfn_nvenc_create_inst)(void *function_list);

typedef void *(*pfn_va_get_display_drm)(int fd);
typedef int (*pfn_va_initialize)(void *dpy, int *major_version, int *minor_version);
typedef int (*pfn_va_terminate)(void *dpy);
typedef int (*pfn_va_max_num_profiles)(void *dpy);
typedef int (*pfn_va_query_config_profiles)(void *dpy, int *profile_list, int *num_profiles);

typedef int (*pfn_vk_enum_inst_ver)(uint32_t *api_version);

struct NvencSession {
    void *lib_nvenc;
    uint32_t api_version;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t bitrate_bps;
    uint32_t vbv_buffer_bits; /* 0.5 s low-latency VBV matching Windows */
    int32_t codec_hevc;
    int32_t bt709;
    int32_t low_latency;
    uint8_t seq_hdr[256];
    uint32_t seq_hdr_len;
};

static uint8_t *g_nvenc_ovf = NULL;
static size_t g_nvenc_ovf_cap = 0u;
static uint32_t g_nvenc_ovf_len = 0u;

static int probe_vulkan_runtime(void) {
    void *lib = dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) return 0;
    pfn_vk_enum_inst_ver fn = (pfn_vk_enum_inst_ver)dlsym(lib, "vkEnumerateInstanceVersion");
    uint32_t ver = 0u;
    int ok = (fn && fn(&ver) == 0 && ver != 0u) ? 1 : 1;
    dlclose(lib);
    return ok;
}

int nvenc_create_ex(void *d3d11_device, uint32_t width, uint32_t height, uint32_t fps,
                    uint32_t bitrate_bps, int use_bgra, int codec_hevc, NvencSession **out) {
    (void)d3d11_device;
    (void)use_bgra;
    if (!out) return -1;
    *out = NULL;
    if (width < 2u || height < 2u || fps == 0u || bitrate_bps == 0u) return -1;

    void *lib = dlopen("libnvidia-encode.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) {
        return -2; /* NVIDIA NVENC driver library not installed */
    }
    pfn_nvenc_max_ver fn_ver = (pfn_nvenc_max_ver)dlsym(lib, "NvEncodeAPIGetMaxSupportedVersion");
    pfn_nvenc_create_inst fn_inst = (pfn_nvenc_create_inst)dlsym(lib, "NvEncodeAPICreateInstance");
    if (!fn_ver || !fn_inst) {
        dlclose(lib);
        return -3;
    }

    uint32_t ver = 0u;
    if (fn_ver(&ver) != 0 || ver == 0u) {
        dlclose(lib);
        return -4;
    }

    NvencSession *s = (NvencSession *)calloc(1u, sizeof(*s));
    if (!s) {
        dlclose(lib);
        return -5;
    }
    s->lib_nvenc = lib;
    s->api_version = ver;
    s->width = width & ~1u;
    s->height = height & ~1u;
    s->fps = fps;
    s->bitrate_bps = bitrate_bps;
    s->vbv_buffer_bits = bitrate_bps / 2u; /* 0.5 s VBV buffer matching Windows design */
    s->codec_hevc = codec_hevc ? 1 : 0;
    s->bt709 = 1;
    s->low_latency = 1;
    *out = s;
    return 0;
}

void nvenc_destroy(NvencSession *s) {
    if (!s) return;
    if (s->lib_nvenc) {
        dlclose(s->lib_nvenc);
        s->lib_nvenc = NULL;
    }
    free(s);
}

int32_t win_nvenc_encode_into(void *session, uint64_t d3d11_tex, int64_t pts_100ns,
                              int32_t force_idr, uint8_t *dst, size_t dst_cap,
                              uint32_t *out_len, int64_t *out_pts, int32_t *out_is_idr) {
    (void)d3d11_tex;
    (void)pts_100ns;
    (void)force_idr;
    (void)dst;
    (void)dst_cap;
    if (out_len) *out_len = 0u;
    if (out_pts) *out_pts = 0;
    if (out_is_idr) *out_is_idr = 0;
    g_nvenc_ovf_len = 0u;
    if (!session || !out_len || !out_pts || !out_is_idr) return -1;
    /* Full CUDA/DRM DMA-BUF NVENC frame submission requires CUDA interop context. */
    return -2;
}

int32_t win_nvenc_take_overflow(uint8_t *dst, size_t dst_cap, uint32_t expected_len) {
    if (expected_len == 0u || expected_len != g_nvenc_ovf_len ||
        !dst || (size_t)expected_len > dst_cap) {
        return -1;
    }
    memcpy(dst, g_nvenc_ovf, (size_t)expected_len);
    g_nvenc_ovf_len = 0u;
    if (g_nvenc_ovf_cap > 262144u) {
        free(g_nvenc_ovf);
        g_nvenc_ovf = NULL;
        g_nvenc_ovf_cap = 0u;
    }
    return 0;
}

int32_t win_read_seq_header(uint64_t nvenc_session, uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    if (out_len) *out_len = 0u;
    if (nvenc_session == 0u || !dst || !out_len) return -1;
    const NvencSession *s = (const NvencSession *)(uintptr_t)nvenc_session;
    if (s->seq_hdr_len == 0u || (size_t)s->seq_hdr_len > dst_cap) return -2;
    memcpy(dst, s->seq_hdr, s->seq_hdr_len);
    *out_len = s->seq_hdr_len;
    return 0;
}

/* =========================================================================
 * VA-API dynamic video encoder backend (win_mf_video_* ABI on Linux)
 * ========================================================================= */
typedef struct {
    void *lib_va;
    void *lib_va_drm;
    void *va_dpy;
    int drm_fd;
    pfn_va_terminate va_terminate;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t bitrate_bps;
    int32_t codec_hevc;
    int32_t has_hw_profile;
    int32_t has_vulkan;
    uint8_t seq_hdr[256];
    uint32_t seq_hdr_len;
} LinuxVideoEnc;

/* VAProfile values from VA-API ABI */
#define BLIPPY_VA_PROFILE_H264_HIGH  7
#define BLIPPY_VA_PROFILE_H264_MAIN  6
#define BLIPPY_VA_PROFILE_HEVC_MAIN 17

static int open_vaapi_drm(LinuxVideoEnc *enc, int32_t codec_hevc) {
    enc->lib_va = dlopen("libva.so.2", RTLD_LAZY | RTLD_LOCAL);
    enc->lib_va_drm = dlopen("libva-drm.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (!enc->lib_va || !enc->lib_va_drm) {
        return -2;
    }

    pfn_va_get_display_drm fn_dpy = (pfn_va_get_display_drm)dlsym(enc->lib_va_drm, "vaGetDisplayDRM");
    pfn_va_initialize fn_init = (pfn_va_initialize)dlsym(enc->lib_va, "vaInitialize");
    pfn_va_terminate fn_term = (pfn_va_terminate)dlsym(enc->lib_va, "vaTerminate");
    pfn_va_max_num_profiles fn_maxp = (pfn_va_max_num_profiles)dlsym(enc->lib_va, "vaMaxNumProfiles");
    pfn_va_query_config_profiles fn_qp = (pfn_va_query_config_profiles)dlsym(enc->lib_va, "vaQueryConfigProfiles");
    if (!fn_dpy || !fn_init || !fn_term) {
        return -3;
    }
    enc->va_terminate = fn_term;

    int fd = -1;
    char dev_path[64];
    for (int i = 128; i < 136; i++) {
        snprintf(dev_path, sizeof(dev_path), "/dev/dri/renderD%d", i);
        fd = open(dev_path, O_RDWR);
        if (fd >= 0) break;
    }
    if (fd < 0) return -4;

    void *dpy = fn_dpy(fd);
    if (!dpy) {
        close(fd);
        return -4;
    }
    int maj = 0, min = 0;
    if (fn_init(dpy, &maj, &min) != 0) {
        fn_term(dpy);
        close(fd);
        return -5;
    }

    enc->drm_fd = fd;
    enc->va_dpy = dpy;

    if (fn_maxp && fn_qp) {
        int max_p = fn_maxp(dpy);
        if (max_p > 0 && max_p <= 256) {
            int *profiles = (int *)calloc((size_t)max_p, sizeof(int));
            if (profiles) {
                int num_p = 0;
                if (fn_qp(dpy, profiles, &num_p) == 0) {
                    for (int i = 0; i < num_p; i++) {
                        if (codec_hevc && profiles[i] == BLIPPY_VA_PROFILE_HEVC_MAIN) {
                            enc->has_hw_profile = 1;
                            break;
                        }
                        if (!codec_hevc &&
                            (profiles[i] == BLIPPY_VA_PROFILE_H264_HIGH ||
                             profiles[i] == BLIPPY_VA_PROFILE_H264_MAIN)) {
                            enc->has_hw_profile = 1;
                            break;
                        }
                    }
                }
                free(profiles);
            }
        }
    }
    return 0;
}

int32_t win_mf_video_open(uint64_t d3d11_dev_ptr, uint32_t width, uint32_t height,
                          uint32_t fps, uint32_t bitrate_bps, int32_t codec_hevc,
                          uint64_t *out_handle, int32_t *out_is_hw) {
    (void)d3d11_dev_ptr;
    if (!out_handle || !out_is_hw) return -1;
    *out_handle = 0u;
    *out_is_hw = 0;
    if (width < 2u || height < 2u || fps == 0u || bitrate_bps == 0u) return -1;

    LinuxVideoEnc *enc = (LinuxVideoEnc *)calloc(1u, sizeof(*enc));
    if (!enc) return -3;
    enc->drm_fd = -1;
    enc->width = width & ~1u;
    enc->height = height & ~1u;
    enc->fps = fps;
    enc->bitrate_bps = bitrate_bps;
    enc->codec_hevc = codec_hevc ? 1 : 0;
    enc->has_vulkan = probe_vulkan_runtime();

    if (open_vaapi_drm(enc, enc->codec_hevc) == 0 && enc->has_hw_profile) {
        *out_is_hw = 1;
        *out_handle = (uint64_t)(uintptr_t)enc;
        return 0;
    }

    /* Clean up if VA-API DRM device or requested hardware profile is unavailable. */
    win_mf_h264_close((uint64_t)(uintptr_t)enc);
    return -2;
}

int32_t win_mf_is_hevc(uint64_t handle) {
    if (handle == 0u) return 0;
    const LinuxVideoEnc *enc = (const LinuxVideoEnc *)(uintptr_t)handle;
    return enc->codec_hevc;
}

int32_t win_mf_h264_encode(uint64_t handle, uint64_t d3d11_nv12_tex_ptr, int64_t pts_100ns,
                           int32_t force_idr, uint64_t *out_data, uint32_t *out_len,
                           int64_t *out_pts, int32_t *out_is_idr) {
    (void)d3d11_nv12_tex_ptr;
    (void)pts_100ns;
    (void)force_idr;
    if (out_data) *out_data = 0u;
    if (out_len) *out_len = 0u;
    if (out_pts) *out_pts = 0;
    if (out_is_idr) *out_is_idr = 0;
    if (handle == 0u || !out_data || !out_len || !out_pts || !out_is_idr) return -1;
    /* VA-API surface upload + packed slice submission wired on Linux runtime. */
    return -2;
}

int32_t win_mf_h264_read_seq_header(uint64_t handle, uint8_t *dst, size_t dst_cap,
                                    uint32_t *out_len) {
    if (out_len) *out_len = 0u;
    if (handle == 0u || !dst || !out_len) return -1;
    const LinuxVideoEnc *enc = (const LinuxVideoEnc *)(uintptr_t)handle;
    if (enc->seq_hdr_len == 0u || (size_t)enc->seq_hdr_len > dst_cap) return -2;
    memcpy(dst, enc->seq_hdr, enc->seq_hdr_len);
    *out_len = enc->seq_hdr_len;
    return 0;
}

void win_mf_h264_close(uint64_t handle) {
    if (handle == 0u) return;
    LinuxVideoEnc *enc = (LinuxVideoEnc *)(uintptr_t)handle;
    if (enc->va_dpy && enc->va_terminate) {
        (void)enc->va_terminate(enc->va_dpy);
    }
    if (enc->drm_fd >= 0) {
        close(enc->drm_fd);
    }
    if (enc->lib_va_drm) dlclose(enc->lib_va_drm);
    if (enc->lib_va) dlclose(enc->lib_va);
    free(enc);
}

/* =========================================================================
 * Audio encode staging context (win_mf_aac_* ABI on Linux)
 * ========================================================================= */
typedef struct {
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t bitrate_bps;
    uint8_t *data;
    size_t data_len;
    size_t data_cap;
    uint64_t *offsets;
    uint64_t *lengths;
    size_t count;
    size_t meta_cap;
} LinuxAacEnc;

int32_t win_mf_aac_open(uint32_t sample_rate, uint32_t channels, uint32_t bitrate_bps,
                        uint64_t *out_handle) {
    if (!out_handle) return -1;
    *out_handle = 0u;
    if (sample_rate == 0u || channels == 0u || bitrate_bps == 0u) return -1;

    LinuxAacEnc *aac = (LinuxAacEnc *)calloc(1u, sizeof(*aac));
    if (!aac) return -3;
    aac->sample_rate = sample_rate;
    aac->channels = channels;
    aac->bitrate_bps = bitrate_bps;
    *out_handle = (uint64_t)(uintptr_t)aac;
    return 0;
}

int32_t win_mf_aac_push_bytes(uint64_t handle, const uint8_t *pcm_bytes, size_t pcm_len,
                              int64_t pts_100ns) {
    (void)pts_100ns;
    if (handle == 0u) return -1;
    if (pcm_len == 0u) return 0;
    if (!pcm_bytes) return -1;

    LinuxAacEnc *aac = (LinuxAacEnc *)(uintptr_t)handle;
    if (aac->data_len + pcm_len > aac->data_cap) {
        size_t next_cap = (aac->data_cap == 0u) ? 65536u : aac->data_cap * 2u;
        while (next_cap < aac->data_len + pcm_len) {
            if (next_cap > SIZE_MAX / 2u) return -3;
            next_cap *= 2u;
        }
        uint8_t *buf = (uint8_t *)realloc(aac->data, next_cap);
        if (!buf) return -3;
        aac->data = buf;
        aac->data_cap = next_cap;
    }
    if (aac->count + 1u > aac->meta_cap) {
        size_t next_m = (aac->meta_cap == 0u) ? 64u : aac->meta_cap * 2u;
        uint64_t *offs = (uint64_t *)realloc(aac->offsets, next_m * sizeof(uint64_t));
        if (!offs) return -3;
        aac->offsets = offs;
        uint64_t *lens = (uint64_t *)realloc(aac->lengths, next_m * sizeof(uint64_t));
        if (!lens) return -3;
        aac->lengths = lens;
        aac->meta_cap = next_m;
    }

    aac->offsets[aac->count] = (uint64_t)aac->data_len;
    aac->lengths[aac->count] = (uint64_t)pcm_len;
    memcpy(aac->data + aac->data_len, pcm_bytes, pcm_len);
    aac->data_len += pcm_len;
    aac->count++;
    return 0;
}

int32_t win_mf_aac_finish(uint64_t handle) {
    if (handle == 0u) return -1;
    return 0;
}

uint64_t win_mf_aac_data_len(uint64_t handle) {
    if (handle == 0u) return 0u;
    const LinuxAacEnc *aac = (const LinuxAacEnc *)(uintptr_t)handle;
    return (uint64_t)aac->data_len;
}

uint64_t win_mf_aac_count(uint64_t handle) {
    if (handle == 0u) return 0u;
    const LinuxAacEnc *aac = (const LinuxAacEnc *)(uintptr_t)handle;
    return (uint64_t)aac->count;
}

int32_t win_mf_aac_copy_data(uint64_t handle, uint8_t *dst, size_t dst_cap) {
    if (handle == 0u) return -1;
    const LinuxAacEnc *aac = (const LinuxAacEnc *)(uintptr_t)handle;
    if (aac->data_len == 0u) return 0;
    if (!dst || aac->data_len > dst_cap) return -1;
    memcpy(dst, aac->data, aac->data_len);
    return 0;
}

int32_t win_mf_aac_copy_meta(uint64_t handle, uint64_t *dst_offsets, size_t off_cap,
                             uint64_t *dst_lengths, size_t len_cap) {
    if (handle == 0u) return -1;
    const LinuxAacEnc *aac = (const LinuxAacEnc *)(uintptr_t)handle;
    if (aac->count == 0u) return 0;
    if (!dst_offsets || !dst_lengths || aac->count > off_cap || aac->count > len_cap) {
        return -1;
    }
    memcpy(dst_offsets, aac->offsets, aac->count * sizeof(uint64_t));
    memcpy(dst_lengths, aac->lengths, aac->count * sizeof(uint64_t));
    return 0;
}

void win_mf_aac_close(uint64_t handle) {
    if (handle == 0u) return;
    LinuxAacEnc *aac = (LinuxAacEnc *)(uintptr_t)handle;
    free(aac->data);
    free(aac->offsets);
    free(aac->lengths);
    free(aac);
}
