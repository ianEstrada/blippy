#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvenc_host.h"

static volatile LONG g_tmp_seq = 0;

typedef struct {
    HANDLE h;
    wchar_t *wpath;
    wchar_t *tpath;
} WinFileStream;

static int is_drive_abs(const wchar_t *p, size_t len) {
    return len >= 3u &&
           ((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z')) &&
           p[1] == L':' &&
           (p[2] == L'\\' || p[2] == L'/');
}

static int is_unc_abs(const wchar_t *p, size_t len) {
    return len >= 3u &&
           (p[0] == L'\\' || p[0] == L'/') &&
           (p[1] == L'\\' || p[1] == L'/') &&
           p[2] != L'\\' && p[2] != L'/' && p[2] != L'?' && p[2] != L'.';
}

static int has_extended_prefix(const wchar_t *p, size_t len) {
    return len >= 4u && p[0] == L'\\' && p[1] == L'\\' && p[2] == L'?' && p[3] == L'\\';
}

// Converts UTF-8 path to UTF-16, prepending \\?\ (or \\?\UNC\) for absolute paths >= 240 UTF-16 code units
// (or when adding the temporary suffix would approach MAX_PATH).
static int32_t build_wide_paths(
    const uint8_t *path_utf8, size_t path_len,
    wchar_t **out_wpath, wchar_t **out_tpath) {
    *out_wpath = NULL;
    if (out_tpath) {
        *out_tpath = NULL;
    }
    if (!path_utf8 || path_len == 0 || path_len > (size_t)INT_MAX) {
        return -1;
    }
    if (memchr(path_utf8, 0, path_len) != NULL) {
        return -1;
    }

    int wlen_i = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)path_utf8, (int)path_len, NULL, 0);
    if (wlen_i <= 0 || wlen_i > INT_MAX - 80) {
        return -2;
    }
    size_t wlen = (size_t)wlen_i;
    wchar_t *raw = (wchar_t *)malloc((wlen + 1u) * sizeof(wchar_t));
    if (!raw) {
        return -3;
    }
    int conv = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)path_utf8, (int)path_len, raw, wlen_i);
    if (conv != wlen_i) {
        free(raw);
        return -2;
    }
    raw[wlen] = L'\0';

    // Canonicalize relative paths and collapse ./.. segments before \\?\ prefixing.
    DWORD full_need = GetFullPathNameW(raw, 0, NULL, NULL);
    if (full_need > 0u && full_need <= (DWORD)(INT_MAX - 80)) {
        wchar_t *full = (wchar_t *)malloc(((size_t)full_need + 1u) * sizeof(wchar_t));
        if (full) {
            DWORD full_got = GetFullPathNameW(raw, full_need + 1u, full, NULL);
            if (full_got > 0u && full_got <= full_need) {
                free(raw);
                raw = full;
                wlen = (size_t)full_got;
            } else {
                free(full);
            }
        }
    }

    wchar_t suffix[64];
    size_t suffix_len = 0u;
    if (out_tpath) {
        DWORD pid = GetCurrentProcessId();
        LONG seq = InterlockedIncrement(&g_tmp_seq);
        int sn = swprintf(suffix, 64u, L".blippy.%lu.%ld.tmp", (unsigned long)pid, (long)seq);
        if (sn < 0 || (size_t)sn >= 64u) {
            free(raw);
            return -4;
        }
        suffix_len = (size_t)sn;
    }

    int already_ext = has_extended_prefix(raw, wlen);
    int drive_abs = is_drive_abs(raw, wlen);
    int unc_abs = is_unc_abs(raw, wlen);
    int need_ext = !already_ext && (drive_abs || unc_abs) &&
                   (wlen >= 240u || (out_tpath && wlen + suffix_len >= 256u));

    size_t prefix_len = 0u;
    const wchar_t *prefix = L"";
    size_t skip = 0u;
    if (need_ext) {
        if (unc_abs) {
            prefix = L"\\\\?\\UNC\\";
            prefix_len = 8u;
            skip = 2u;
        } else {
            prefix = L"\\\\?\\";
            prefix_len = 4u;
        }
    }

    if (wlen - skip > (size_t)INT_MAX - prefix_len - suffix_len - 1u) {
        free(raw);
        return -4;
    }
    size_t final_len = prefix_len + (wlen - skip);
    wchar_t *wpath = (wchar_t *)malloc((final_len + 1u) * sizeof(wchar_t));
    wchar_t *tpath = out_tpath ? (wchar_t *)malloc((final_len + suffix_len + 1u) * sizeof(wchar_t)) : NULL;
    if (!wpath || (out_tpath && !tpath)) {
        free(raw);
        free(wpath);
        free(tpath);
        return -3;
    }

    if (prefix_len > 0u) {
        memcpy(wpath, prefix, prefix_len * sizeof(wchar_t));
    }
    memcpy(wpath + prefix_len, raw + skip, (wlen - skip) * sizeof(wchar_t));
    if (need_ext) {
        for (size_t i = prefix_len; i < final_len; i++) {
            if (wpath[i] == L'/') {
                wpath[i] = L'\\';
            }
        }
    }
    wpath[final_len] = L'\0';
    free(raw);

    if (out_tpath) {
        memcpy(tpath, wpath, final_len * sizeof(wchar_t));
        memcpy(tpath + final_len, suffix, (suffix_len + 1u) * sizeof(wchar_t));
        *out_tpath = tpath;
    }

    *out_wpath = wpath;
    return 0;
}

static int32_t write_all_handle(HANDLE h, const uint8_t *data, size_t data_len) {
    if (data_len == 0) {
        return 0;
    }
    if (!data) {
        return -1;
    }
    const uint8_t *p = data;
    size_t rem = data_len;
    const size_t max_chunk = (size_t)256u * 1024u * 1024u; // 256 MiB (< DWORD_MAX) for >4 GB safety
    while (rem > 0) {
        DWORD chunk = (rem > max_chunk) ? (DWORD)max_chunk : (DWORD)rem;
        DWORD written = 0;
        if (!WriteFile(h, p, chunk, &written, NULL) || written == 0 || written > chunk) {
            return -6;
        }
        p += written;
        rem -= (size_t)written;
    }
    return 0;
}

#define AVCC_STAGE_CAP 16384u

static int32_t stage_flush(HANDLE h, uint8_t *stage, size_t *stage_len) {
    if (*stage_len == 0) {
        return 0;
    }
    int32_t rc = write_all_handle(h, stage, *stage_len);
    *stage_len = 0;
    return rc;
}

static int32_t stage_append(HANDLE h, uint8_t *stage, size_t *stage_len, const uint8_t *src, size_t n) {
    if (n == 0) {
        return 0;
    }
    size_t avail = AVCC_STAGE_CAP - *stage_len;
    if (n <= avail) {
        memcpy(stage + *stage_len, src, n);
        *stage_len += n;
        return 0;
    }
    if (*stage_len > 0) {
        if (n <= AVCC_STAGE_CAP) {
            int32_t rc = stage_flush(h, stage, stage_len);
            if (rc != 0) {
                return rc;
            }
            memcpy(stage, src, n);
            *stage_len = n;
            return 0;
        }
        memcpy(stage + *stage_len, src, avail);
        *stage_len = AVCC_STAGE_CAP;
        int32_t rc = stage_flush(h, stage, stage_len);
        if (rc != 0) {
            return rc;
        }
        src += avail;
        n -= avail;
    }
    if (n >= AVCC_STAGE_CAP) {
        return write_all_handle(h, src, n);
    }
    memcpy(stage, src, n);
    *stage_len = n;
    return 0;
}

static int32_t stage_write_nal(HANDLE h, uint8_t *stage, size_t *stage_len, const uint8_t *nal, size_t nal_len) {
    if (nal_len > (size_t)UINT32_MAX) {
        return -4;
    }
    uint32_t v = (uint32_t)nal_len;
    uint8_t hdr[4];
    hdr[0] = (uint8_t)((v >> 24) & 0xFFu);
    hdr[1] = (uint8_t)((v >> 16) & 0xFFu);
    hdr[2] = (uint8_t)((v >> 8) & 0xFFu);
    hdr[3] = (uint8_t)(v & 0xFFu);
    int32_t rc = stage_append(h, stage, stage_len, hdr, 4u);
    if (rc != 0) {
        return rc;
    }
    return stage_append(h, stage, stage_len, nal, nal_len);
}

static int find_start_code(const uint8_t *p, size_t len, size_t from, size_t *sc_pos, size_t *sc_len) {
    if (len < 3u || from > len - 3u) {
        return 0;
    }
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
    while (e > start && p[e - 1u] == 0u) {
        e--;
    }
    return e;
}

int32_t win_copy_from_ptr(uint64_t src_ptr, uint8_t *dst, size_t dst_cap, uint32_t len) {
    if (len == 0) {
        return 0;
    }
    if (src_ptr == 0 || !dst || (size_t)len > dst_cap) {
        return -1;
    }
    memcpy(dst, (const void *)(uintptr_t)src_ptr, (size_t)len);
    return 0;
}

int32_t win_read_file_utf8(
    const uint8_t *path_utf8, size_t path_len,
    uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    if (!out_len) return -1;
    *out_len = 0;
    if (!dst || dst_cap == 0) return -1;
    wchar_t *wpath = NULL;
    int32_t rc = build_wide_paths(path_utf8, path_len, &wpath, NULL);
    if (rc != 0) return rc;

    HANDLE h = CreateFileW(
        wpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wpath);
    if (h == INVALID_HANDLE_VALUE) return -2;

    LARGE_INTEGER fsz;
    if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < 0 || (uint64_t)fsz.QuadPart > (uint64_t)dst_cap || (uint64_t)fsz.QuadPart > (uint64_t)UINT32_MAX) {
        CloseHandle(h);
        return -3;
    }
    DWORD want = (DWORD)fsz.QuadPart;
    DWORD got_total = 0;
    while (got_total < want) {
        DWORD got = 0;
        if (!ReadFile(h, dst + got_total, want - got_total, &got, NULL) || got == 0) {
            CloseHandle(h);
            return -4;
        }
        got_total += got;
    }
    CloseHandle(h);
    *out_len = (uint32_t)got_total;
    return 0;
}

int32_t win_local_stamp(uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    if (!dst || !out_len || dst_cap < 26u) return -1;
    SYSTEMTIME st;
    GetLocalTime(&st);
    LONG seq = InterlockedIncrement(&g_tmp_seq);
    int n = snprintf((char *)dst, dst_cap, "%04u-%02u-%02u_%02u-%02u-%02u_%ld",
        (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
        (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond, (long)(seq & 0xFFFF));
    if (n <= 0 || (size_t)n >= dst_cap) return -2;
    *out_len = (uint32_t)n;
    return 0;
}

static size_t skip_unc_root(const wchar_t *p, size_t len, size_t pos) {
    // Skip server segment.
    while (pos < len && p[pos] != L'\\' && p[pos] != L'/') pos++;
    while (pos < len && (p[pos] == L'\\' || p[pos] == L'/')) pos++;
    // Skip share segment.
    while (pos < len && p[pos] != L'\\' && p[pos] != L'/') pos++;
    while (pos < len && (p[pos] == L'\\' || p[pos] == L'/')) pos++;
    return pos;
}

// Returns the byte offset after the filesystem root (drive, \\?\C:\, \\server\share\, \\?\UNC\server\share\).
static size_t win_io_dir_root_offset(const wchar_t *p, size_t len) {
    if (!p || len == 0u) return 0u;
    if (has_extended_prefix(p, len)) {
        if (len >= 8u &&
            (p[4] == L'U' || p[4] == L'u') &&
            (p[5] == L'N' || p[5] == L'n') &&
            (p[6] == L'C' || p[6] == L'c') &&
            (p[7] == L'\\' || p[7] == L'/')) {
            return skip_unc_root(p, len, 8u);
        }
        return (len >= 7u) ? 7u : len;
    }
    if (is_unc_abs(p, len)) {
        return skip_unc_root(p, len, 2u);
    }
    if (is_drive_abs(p, len)) {
        return 3u;
    }
    return 0u;
}

static void ensure_parent_dirs(const wchar_t *wpath) {
    size_t len = wcslen(wpath);
    if (len < 4u) return;
    size_t start = win_io_dir_root_offset(wpath, len);
    if (start >= len) return;

    wchar_t *copy = (wchar_t *)malloc((len + 1u) * sizeof(wchar_t));
    if (!copy) return;
    memcpy(copy, wpath, (len + 1u) * sizeof(wchar_t));

    int found_parent = 0;
    for (size_t i = len; i > start; i--) {
        if (copy[i - 1u] == L'\\' || copy[i - 1u] == L'/') {
            copy[i - 1u] = L'\0';
            found_parent = 1;
            break;
        }
    }
    if (!found_parent) {
        free(copy);
        return;
    }
    for (size_t i = start; copy[i] != L'\0'; i++) {
        if (copy[i] == L'\\' || copy[i] == L'/') {
            wchar_t saved = copy[i];
            copy[i] = L'\0';
            CreateDirectoryW(copy, NULL);
            copy[i] = saved;
        }
    }
    CreateDirectoryW(copy, NULL);
    free(copy);
}

int32_t win_file_open_tmp(const uint8_t *path_utf8, size_t path_len, uint64_t *out_handle) {
    if (!out_handle) {
        return -1;
    }
    *out_handle = 0;

    wchar_t *wpath = NULL;
    wchar_t *tpath = NULL;
    int32_t rc = build_wide_paths(path_utf8, path_len, &wpath, &tpath);
    if (rc != 0) {
        return rc;
    }

    ensure_parent_dirs(wpath);

    WinFileStream *fs = (WinFileStream *)calloc(1u, sizeof(*fs));
    if (!fs) {
        free(wpath);
        free(tpath);
        return -3;
    }
    HANDLE h = CreateFileW(
        tpath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        free(fs);
        free(wpath);
        free(tpath);
        return -5;
    }

    fs->h = h;
    fs->wpath = wpath;
    fs->tpath = tpath;
    *out_handle = (uint64_t)(uintptr_t)fs;
    return 0;
}

int32_t win_file_write(uint64_t handle, const uint8_t *data, size_t data_len) {
    if (handle == 0) {
        return -1;
    }
    WinFileStream *fs = (WinFileStream *)(uintptr_t)handle;
    if (!fs->h || fs->h == INVALID_HANDLE_VALUE) {
        return -1;
    }
    return write_all_handle(fs->h, data, data_len);
}

int32_t win_file_write_annexb_avcc(
    uint64_t handle, const uint8_t *data, size_t data_len, uint64_t offset, uint64_t pkt_len) {
    if (handle == 0) {
        return -1;
    }
    WinFileStream *fs = (WinFileStream *)(uintptr_t)handle;
    if (!fs->h || fs->h == INVALID_HANDLE_VALUE) {
        return -1;
    }
    if (pkt_len == 0) {
        return 0;
    }
    if (!data || offset > (uint64_t)data_len || pkt_len > (uint64_t)data_len - offset) {
        return -1;
    }

    const uint8_t *pkt = data + (size_t)offset;
    size_t len = (size_t)pkt_len;
    uint8_t stage[AVCC_STAGE_CAP];
    size_t stage_len = 0;

    size_t sc_pos = 0;
    size_t sc_len = 0;
    if (!find_start_code(pkt, len, 0u, &sc_pos, &sc_len)) {
        size_t nal_end = trim_trailing_zeros(pkt, 0u, len);
        if (nal_end > 0u) {
            int32_t rc = stage_write_nal(fs->h, stage, &stage_len, pkt, nal_end);
            if (rc != 0) {
                return rc;
            }
        }
        return stage_flush(fs->h, stage, &stage_len);
    }

    for (;;) {
        size_t nal_start = sc_pos + sc_len;
        if (nal_start >= len) {
            break;
        }
        size_t next_pos = 0;
        size_t next_len = 0;
        int has_next = find_start_code(pkt, len, nal_start, &next_pos, &next_len);
        size_t raw_end = has_next ? next_pos : len;
        size_t nal_end = trim_trailing_zeros(pkt, nal_start, raw_end);
        if (nal_end > nal_start) {
            int32_t rc = stage_write_nal(
                fs->h, stage, &stage_len, pkt + nal_start, nal_end - nal_start);
            if (rc != 0) {
                return rc;
            }
        }
        if (!has_next) {
            break;
        }
        sc_pos = next_pos;
        sc_len = next_len;
    }
    return stage_flush(fs->h, stage, &stage_len);
}

int32_t win_file_commit(uint64_t handle) {
    if (handle == 0) {
        return -1;
    }
    WinFileStream *fs = (WinFileStream *)(uintptr_t)handle;
    int32_t rc = 0;
    if (!fs->h || fs->h == INVALID_HANDLE_VALUE) {
        rc = -1;
    } else {
        if (!FlushFileBuffers(fs->h)) {
            rc = -7;
        }
        if (!CloseHandle(fs->h) && rc == 0) {
            rc = -7;
        }
        fs->h = INVALID_HANDLE_VALUE;
    }
    if (rc == 0 && !MoveFileExW(fs->tpath, fs->wpath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        rc = -8;
    }
    if (rc != 0 && fs->tpath) {
        DeleteFileW(fs->tpath);
    }
    free(fs->wpath);
    free(fs->tpath);
    free(fs);
    return rc;
}

void win_file_abort(uint64_t handle) {
    if (handle == 0) {
        return;
    }
    WinFileStream *fs = (WinFileStream *)(uintptr_t)handle;
    if (fs->h && fs->h != INVALID_HANDLE_VALUE) {
        CloseHandle(fs->h);
        fs->h = INVALID_HANDLE_VALUE;
    }
    if (fs->tpath) {
        DeleteFileW(fs->tpath);
    }
    free(fs->wpath);
    free(fs->tpath);
    free(fs);
}

int32_t win_read_seq_header(uint64_t nvenc_session, uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    if (nvenc_session == 0 || !dst || !out_len) {
        return -1;
    }
    *out_len = 0;
    uint32_t cap = (dst_cap > (size_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)dst_cap;
    return (int32_t)nvenc_get_seq_header((NvencSession *)(uintptr_t)nvenc_session, dst, cap, out_len);
}

int32_t win_extract_sps_pps(
    const uint8_t *annexb, size_t len,
    uint8_t *sps_out, size_t sps_cap, uint32_t *sps_len,
    uint8_t *pps_out, size_t pps_cap, uint32_t *pps_len) {
    if (!sps_len || !pps_len) {
        return -1;
    }
    *sps_len = 0;
    *pps_len = 0;
    if (!annexb || len < 4u || !sps_out || !pps_out) {
        return -1;
    }

    int got_sps = 0;
    int got_pps = 0;
    size_t sc_pos = 0;
    size_t sc_len = 0;
    if (!find_start_code(annexb, len, 0u, &sc_pos, &sc_len)) {
        return -4;
    }

    while (!(got_sps && got_pps)) {
        size_t nal_start = sc_pos + sc_len;
        size_t next_pos = 0;
        size_t next_len = 0;
        int has_next = find_start_code(annexb, len, nal_start, &next_pos, &next_len);
        size_t nal_end = has_next ? next_pos : len;
        while (nal_end > nal_start && annexb[nal_end - 1u] == 0u) {
            nal_end--;
        }
        if (nal_end > nal_start) {
            uint8_t nal_type = annexb[nal_start] & 0x1Fu;
            size_t nal_len = nal_end - nal_start;
            if (nal_type == 7u && !got_sps) {
                if (nal_len > sps_cap || nal_len > (size_t)UINT32_MAX) {
                    return -2;
                }
                memcpy(sps_out, annexb + nal_start, nal_len);
                *sps_len = (uint32_t)nal_len;
                got_sps = 1;
            } else if (nal_type == 8u && !got_pps) {
                if (nal_len > pps_cap || nal_len > (size_t)UINT32_MAX) {
                    return -3;
                }
                memcpy(pps_out, annexb + nal_start, nal_len);
                *pps_len = (uint32_t)nal_len;
                got_pps = 1;
            }
        }
        if (!has_next) {
            break;
        }
        sc_pos = next_pos;
        sc_len = next_len;
    }

    return (got_sps && got_pps) ? 0 : -4;
}

int32_t win_extract_vps_sps_pps(
    const uint8_t *annexb, size_t len,
    uint8_t *vps_out, size_t vps_cap, uint32_t *vps_len,
    uint8_t *sps_out, size_t sps_cap, uint32_t *sps_len,
    uint8_t *pps_out, size_t pps_cap, uint32_t *pps_len) {
    if (!vps_len || !sps_len || !pps_len) {
        return -1;
    }
    *vps_len = 0;
    *sps_len = 0;
    *pps_len = 0;
    if (!annexb || len < 6u || !vps_out || !sps_out || !pps_out) {
        return -1;
    }

    int got_vps = 0;
    int got_sps = 0;
    int got_pps = 0;
    size_t sc_pos = 0;
    size_t sc_len = 0;
    if (!find_start_code(annexb, len, 0u, &sc_pos, &sc_len)) {
        return -4;
    }

    while (!(got_vps && got_sps && got_pps)) {
        size_t nal_start = sc_pos + sc_len;
        size_t next_pos = 0;
        size_t next_len = 0;
        int has_next = find_start_code(annexb, len, nal_start, &next_pos, &next_len);
        size_t nal_end = has_next ? next_pos : len;
        while (nal_end > nal_start && annexb[nal_end - 1u] == 0u) {
            nal_end--;
        }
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
        if (!has_next) {
            break;
        }
        sc_pos = next_pos;
        sc_len = next_len;
    }

    return (got_vps && got_sps && got_pps) ? 0 : -4;
}

int32_t win_set_current_thread_bg_eco(void) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    typedef BOOL (WINAPI *pfn_SetThreadInformation)(HANDLE, INT, LPVOID, DWORD);
    struct {
        ULONG Version;
        ULONG ControlMask;
        ULONG StateMask;
    } pts;
    pts.Version = 1u;     /* THREAD_POWER_THROTTLING_CURRENT_VERSION */
    pts.ControlMask = 1u; /* THREAD_POWER_THROTTLING_EXECUTION_SPEED */
    pts.StateMask = 1u;   /* THREAD_POWER_THROTTLING_EXECUTION_SPEED */
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (k32) {
        pfn_SetThreadInformation fn = (pfn_SetThreadInformation)GetProcAddress(k32, "SetThreadInformation");
        if (fn) {
            (void)fn(GetCurrentThread(), 3 /* ThreadPowerThrottling */, &pts, (DWORD)sizeof(pts));
        }
    }
    return 0;
}

/* Single-threaded encoder-thread overflow stash for win_nvenc_encode_into(). */
static uint8_t *g_nvenc_ovf = NULL;
static size_t g_nvenc_ovf_cap = 0u;
static uint32_t g_nvenc_ovf_len = 0u;

typedef struct {
    uint8_t *dst;
    size_t dst_cap;
    uint32_t *out_len;
    int64_t *out_pts;
    int32_t *out_is_idr;
    int32_t ovf_err;
} NvencIntoCtx;

static void nvenc_into_cb(const uint8_t *data, uint32_t len, int64_t pts_100ns, int is_idr, void *user) {
    NvencIntoCtx *ctx = (NvencIntoCtx *)user;
    *ctx->out_len = len;
    *ctx->out_pts = pts_100ns;
    *ctx->out_is_idr = is_idr ? 1 : 0;
    if (len == 0u || !data) {
        return;
    }
    if (ctx->dst && (size_t)len <= ctx->dst_cap) {
        memcpy(ctx->dst, data, (size_t)len);
        return;
    }
    if ((size_t)len > g_nvenc_ovf_cap) {
        uint8_t *grown = (uint8_t *)realloc(g_nvenc_ovf, (size_t)len);
        if (!grown) {
            g_nvenc_ovf_len = 0u;
            ctx->ovf_err = -2;
            return;
        }
        g_nvenc_ovf = grown;
        g_nvenc_ovf_cap = (size_t)len;
    }
    memcpy(g_nvenc_ovf, data, (size_t)len);
    g_nvenc_ovf_len = len;
}

/* Encodes straight from the locked NVENC bitstream into dst (single copy).
 * Returns 0 on success (including overflow stash — caller checks *out_len > dst_cap
 * and calls win_nvenc_take_overflow()), or non-zero NVENCSTATUS / negative error code. */
int32_t win_nvenc_encode_into(
    void *session, uint64_t d3d11_tex, int64_t pts_100ns, int32_t force_idr,
    uint8_t *dst, size_t dst_cap,
    uint32_t *out_len, int64_t *out_pts, int32_t *out_is_idr) {
    if (out_len) *out_len = 0u;
    if (out_pts) *out_pts = 0;
    if (out_is_idr) *out_is_idr = 0;
    g_nvenc_ovf_len = 0u;
    if (!session || d3d11_tex == 0u || !out_len || !out_pts || !out_is_idr) {
        return -1;
    }

    NvencIntoCtx ctx;
    ctx.dst = dst;
    ctx.dst_cap = dst_cap;
    ctx.out_len = out_len;
    ctx.out_pts = out_pts;
    ctx.out_is_idr = out_is_idr;
    ctx.ovf_err = 0;

    int rc = nvenc_encode_cb(
        (NvencSession *)session, (void *)(uintptr_t)d3d11_tex, pts_100ns, force_idr ? 1 : 0,
        nvenc_into_cb, &ctx);
    if (rc != 0) {
        g_nvenc_ovf_len = 0u;
        if (g_nvenc_ovf_cap > 262144u) {
            free(g_nvenc_ovf);
            g_nvenc_ovf = NULL;
            g_nvenc_ovf_cap = 0u;
        }
        *out_len = 0u;
        *out_pts = 0;
        *out_is_idr = 0;
        return (int32_t)rc;
    }
    if (ctx.ovf_err != 0) {
        g_nvenc_ovf_len = 0u;
        if (g_nvenc_ovf_cap > 262144u) {
            free(g_nvenc_ovf);
            g_nvenc_ovf = NULL;
            g_nvenc_ovf_cap = 0u;
        }
        *out_len = 0u;
        *out_pts = 0;
        *out_is_idr = 0;
        return ctx.ovf_err;
    }
    return 0;
}

int32_t win_nvenc_take_overflow(uint8_t *dst, size_t dst_cap, uint32_t expected_len) {
    if (expected_len == 0u || expected_len != g_nvenc_ovf_len || !dst || (size_t)expected_len > dst_cap) {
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

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif
#ifndef SND_ASYNC
#define SND_ASYNC 0x0001u
#define SND_NODEFAULT 0x0002u
#define SND_MEMORY 0x0004u
#endif

typedef BOOL (WINAPI *pfn_PlaySoundW)(LPCWSTR, HMODULE, DWORD);

static INIT_ONCE g_sound_once = INIT_ONCE_STATIC_INIT;
static uint8_t *g_saved_wav = NULL;
static pfn_PlaySoundW g_play_sound = NULL;

static void write_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void write_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static BOOL CALLBACK init_saved_sound_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    HMODULE mod = LoadLibraryExW(L"winmm.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) return TRUE;
    g_play_sound = (pfn_PlaySoundW)(uintptr_t)GetProcAddress(mod, "PlaySoundW");
    if (!g_play_sound) return TRUE;

    // Exact match to clippy/src/ui_kit/sound.rs: C6 (1046.5 Hz, 75 ms) -> G6 (1568.0 Hz, 130 ms).
    const uint32_t rate = 44100u;
    const float freqs[2] = { 1046.5f, 1568.0f };
    const float durs[2] = { 0.075f, 0.130f };
    const uint32_t n0 = (uint32_t)((float)rate * durs[0]);
    const uint32_t n1 = (uint32_t)((float)rate * durs[1]);
    const uint32_t total_samples = n0 + n1;
    const uint32_t data_len = total_samples * 2u;
    uint8_t *wav = (uint8_t *)malloc(44u + (size_t)data_len);
    if (!wav) return TRUE;

    memcpy(wav, "RIFF", 4u);
    write_u32_le(wav + 4u, 36u + data_len);
    memcpy(wav + 8u, "WAVEfmt ", 8u);
    write_u32_le(wav + 16u, 16u);
    write_u16_le(wav + 20u, 1u); // PCM
    write_u16_le(wav + 22u, 1u); // mono
    write_u32_le(wav + 24u, rate);
    write_u32_le(wav + 28u, rate * 2u);
    write_u16_le(wav + 32u, 2u);
    write_u16_le(wav + 34u, 16u);
    memcpy(wav + 36u, "data", 4u);
    write_u32_le(wav + 40u, data_len);

    const float two_pi = 6.28318530718f;
    uint32_t out_idx = 0u;
    for (int note = 0; note < 2; note++) {
        uint32_t n = (note == 0) ? n0 : n1;
        float freq = freqs[note];
        for (uint32_t i = 0u; i < n; i++) {
            float t = (float)i / (float)rate;
            float attack = (t / 0.004f);
            if (attack > 1.0f) attack = 1.0f;
            float decay = expf(-t * 22.0f);
            float s = sinf(two_pi * freq * t) * 0.85f + sinf(two_pi * freq * 2.0f * t) * 0.15f;
            int32_t v = (int32_t)(s * attack * decay * 0.30f * 32767.0f);
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            write_u16_le(wav + 44u + (size_t)out_idx * 2u, (uint16_t)(int16_t)v);
            out_idx++;
        }
    }
    g_saved_wav = wav;
    return TRUE;
}

void win_play_saved_sound(void) {
    InitOnceExecuteOnce(&g_sound_once, init_saved_sound_cb, NULL, NULL);
    if (g_play_sound && g_saved_wav) {
        (void)g_play_sound((LPCWSTR)g_saved_wav, NULL, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
    }
}
