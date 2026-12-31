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
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <shlobj.h>
#include <winhttp.h>
#include <stdint.h>
#include <limits.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#define BB_TRAY_MUTEX L"Local\\Blippy.Main"
#define BB_HOST_CLASS L"BlippyHostWindow"
#define BB_RUN_SUBKEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define BB_RUN_VALUE  L"Blippy"
#define BB_LOG_MAX    (512u * 1024u)

static int utf8_to_wide_alloc(const uint8_t *src, size_t len, wchar_t **out_w) {
    *out_w = NULL;
    if (!src || len == 0 || len > (size_t)INT_MAX) return -1;
    for (size_t i = 0; i < len; i++) {
        if (src[i] == 0) return -1;
    }
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)src, (int)len, NULL, 0);
    if (need <= 0) return -1;
    wchar_t *buf = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(wchar_t));
    if (!buf) return -1;
    int got = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)src, (int)len, buf, need);
    if (got <= 0) {
        free(buf);
        return -1;
    }
    buf[got] = 0;
    *out_w = buf;
    return got;
}

static int wide_to_utf8_buf(const wchar_t *src, uint8_t *dst, size_t cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!src || !out_len) return -1;
    size_t wlen = wcslen(src);
    if (wlen == 0) return 0;
    if (wlen > (size_t)INT_MAX) return -2;
    int need = WideCharToMultiByte(CP_UTF8, 0, src, (int)wlen, NULL, 0, NULL, NULL);
    if (need <= 0) return -1;
    size_t len = (size_t)need;
    if (!dst || len > cap || len > (size_t)UINT32_MAX) return -2;
    int got = WideCharToMultiByte(CP_UTF8, 0, src, (int)wlen, (char *)dst, need, NULL, NULL);
    if (got <= 0) return -1;
    *out_len = (uint32_t)got;
    return 0;
}

uint64_t bb_total_ram_bytes(void) {
    MEMORYSTATUSEX ms;
    ZeroMemory(&ms, sizeof(ms));
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms) || ms.ullTotalPhys == 0) {
        return 8ULL * 1024ULL * 1024ULL * 1024ULL;
    }
    return (uint64_t)ms.ullTotalPhys;
}

int32_t bb_user_lang_id(void) {
    LANGID id = GetUserDefaultUILanguage();
    switch (id & 0x3FFu) {
    case 0x0Au: return 0; // es
    case 0x16u: return 2; // pt
    default:    return 1; // en
    }
}

int32_t bb_app_dir(uint8_t *dst, size_t cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    wchar_t base[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"APPDATA", base, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        n = GetTempPathW(MAX_PATH, base);
        if (n == 0 || n >= MAX_PATH) return -1;
    }
    wchar_t full[MAX_PATH + 32];
    size_t blen = wcslen(base);
    while (blen > 0 && (base[blen - 1] == L'\\' || base[blen - 1] == L'/')) blen--;
    if (blen + 8 >= sizeof(full) / sizeof(full[0])) return -2;
    memcpy(full, base, blen * sizeof(wchar_t));
    lstrcpyW(full + blen, L"\\Blippy");
    return wide_to_utf8_buf(full, dst, cap, out_len);
}

int32_t bb_default_videos_dir(uint8_t *dst, size_t cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    PWSTR known = NULL;
    wchar_t full[MAX_PATH + 32];
    full[0] = 0;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Videos, KF_FLAG_DEFAULT, NULL, &known)) && known) {
        size_t len = wcslen(known);
        while (len > 0 && (known[len - 1] == L'\\' || known[len - 1] == L'/')) len--;
        if (len + 8 < sizeof(full) / sizeof(full[0])) {
            memcpy(full, known, len * sizeof(wchar_t));
            lstrcpyW(full + len, L"\\Blippy");
        }
        CoTaskMemFree(known);
    }
    if (full[0] == 0) {
        wchar_t home[MAX_PATH];
        DWORD n = GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return -1;
        if (n + 16 >= sizeof(full) / sizeof(full[0])) return -2;
        memcpy(full, home, n * sizeof(wchar_t));
        lstrcpyW(full + n, L"\\Videos\\Blippy");
    }
    return wide_to_utf8_buf(full, dst, cap, out_len);
}

int32_t bb_file_mtime_unix(const uint8_t *path, size_t len, int64_t *out_sec, uint32_t *out_nsec) {
    if (out_sec) *out_sec = 0;
    if (out_nsec) *out_nsec = 0;
    wchar_t *wp = NULL;
    if (utf8_to_wide_alloc(path, len, &wp) <= 0) return -1;
    WIN32_FILE_ATTRIBUTE_DATA fad;
    BOOL ok = GetFileAttributesExW(wp, GetFileExInfoStandard, &fad);
    free(wp);
    if (!ok) return -1;
    ULARGE_INTEGER u;
    u.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    u.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    const uint64_t kEpoch = 116444736000000000ULL;
    if (u.QuadPart < kEpoch) return -1;
    uint64_t diff = u.QuadPart - kEpoch;
    if (out_sec) *out_sec = (int64_t)(diff / 10000000ULL);
    if (out_nsec) *out_nsec = (uint32_t)((diff % 10000000ULL) * 100ULL);
    return 0;
}

static void ensure_parent_dir_w(const wchar_t *path) {
    size_t len = wcslen(path);
    wchar_t *tmp = (wchar_t *)malloc((len + 1u) * sizeof(wchar_t));
    if (!tmp) return;
    memcpy(tmp, path, (len + 1u) * sizeof(wchar_t));
    wchar_t *last = wcsrchr(tmp, L'\\');
    if (last && last > tmp) {
        *last = 0;
        SHCreateDirectoryExW(NULL, tmp, NULL);
    }
    free(tmp);
}

static volatile LONG g_bb_tmp_seq = 0;

int32_t bb_atomic_write_file(const uint8_t *path, size_t path_len, const uint8_t *data, size_t data_len) {
    if (data_len > 0 && !data) return -1;
    wchar_t *wp = NULL;
    if (utf8_to_wide_alloc(path, path_len, &wp) <= 0) return -1;
    size_t wlen = wcslen(wp);
    wchar_t suffix[40];
    LONG seq = InterlockedIncrement(&g_bb_tmp_seq);
    int slen = swprintf(suffix, 40, L".%lu.%ld.tmp", (unsigned long)GetCurrentProcessId(), (long)seq);
    if (slen <= 0) { free(wp); return -1; }
    wchar_t *tmp = (wchar_t *)malloc((wlen + (size_t)slen + 1u) * sizeof(wchar_t));
    if (!tmp) { free(wp); return -1; }
    memcpy(tmp, wp, wlen * sizeof(wchar_t));
    memcpy(tmp + wlen, suffix, ((size_t)slen + 1u) * sizeof(wchar_t));

    ensure_parent_dir_w(wp);

    HANDLE hf = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        free(tmp);
        free(wp);
        return -2;
    }
    size_t off = 0;
    int32_t rc = 0;
    while (off < data_len) {
        size_t chunk = data_len - off;
        if (chunk > (1u << 24)) chunk = (1u << 24);
        DWORD wr = 0;
        if (!WriteFile(hf, data + off, (DWORD)chunk, &wr, NULL) || wr != (DWORD)chunk) {
            rc = -3;
            break;
        }
        off += chunk;
    }
    if (rc == 0 && !FlushFileBuffers(hf)) rc = -3;
    if (!CloseHandle(hf) && rc == 0) rc = -3;
    if (rc != 0) {
        DeleteFileW(tmp);
        free(tmp);
        free(wp);
        return rc;
    }
    BOOL moved = MoveFileExW(tmp, wp, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!moved) DeleteFileW(tmp);
    free(tmp);
    free(wp);
    return moved ? 0 : -4;
}

int32_t bb_log_append(const uint8_t *msg, size_t len) {
    if (!msg || len == 0 || len > (size_t)UINT32_MAX) return 0;
    uint8_t dir_utf8[MAX_PATH * 4];
    uint32_t dlen = 0;
    if (bb_app_dir(dir_utf8, sizeof(dir_utf8), &dlen) != 0 || dlen == 0) return -1;
    wchar_t *wdir = NULL;
    if (utf8_to_wide_alloc(dir_utf8, dlen, &wdir) <= 0) return -1;
    SHCreateDirectoryExW(NULL, wdir, NULL);

    size_t wlen = wcslen(wdir);
    wchar_t *logp = (wchar_t *)malloc((wlen + 16u) * sizeof(wchar_t));
    if (!logp) { free(wdir); return -1; }
    memcpy(logp, wdir, wlen * sizeof(wchar_t));
    lstrcpyW(logp + wlen, L"\\blippy.log");
    free(wdir);

    HANDLE hf = CreateFileW(logp, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    free(logp);
    if (hf == INVALID_HANDLE_VALUE) return -2;

    LARGE_INTEGER fsz;
    if (GetFileSizeEx(hf, &fsz) && fsz.QuadPart > BB_LOG_MAX) {
        LARGE_INTEGER zero;
        zero.QuadPart = 0;
        if (SetFilePointerEx(hf, zero, NULL, FILE_BEGIN)) {
            (void)SetEndOfFile(hf);
        }
    } else {
        LARGE_INTEGER zero;
        zero.QuadPart = 0;
        (void)SetFilePointerEx(hf, zero, NULL, FILE_END);
    }

    SYSTEMTIME st;
    GetLocalTime(&st);
    char hdr[32];
    int hlen = snprintf(hdr, sizeof(hdr), "[%04u-%02u-%02u %02u:%02u:%02u] ",
                        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    DWORD wr = 0;
    if (hlen > 0) (void)WriteFile(hf, hdr, (DWORD)hlen, &wr, NULL);
    (void)WriteFile(hf, msg, (DWORD)len, &wr, NULL);
    (void)WriteFile(hf, "\r\n", 2, &wr, NULL);
    CloseHandle(hf);
    return 0;
}

int32_t bb_autostart_enabled(void) {
    wchar_t val[1024];
    DWORD sz = sizeof(val);
    LONG r = RegGetValueW(HKEY_CURRENT_USER, BB_RUN_SUBKEY, BB_RUN_VALUE, RRF_RT_REG_SZ, NULL, val, &sz);
    return (r == ERROR_SUCCESS && val[0] != 0) ? 1 : 0;
}

int32_t bb_autostart_set(int32_t on) {
    if (!on) {
        LONG r = RegDeleteKeyValueW(HKEY_CURRENT_USER, BB_RUN_SUBKEY, BB_RUN_VALUE);
        return (r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND) ? 0 : -1;
    }
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return -1;
    wchar_t cmd[MAX_PATH + 32];
    cmd[0] = L'"';
    memcpy(cmd + 1, exe, (size_t)n * sizeof(wchar_t));
    lstrcpyW(cmd + 1 + n, L"\" --background");
    DWORD bytes = (DWORD)((wcslen(cmd) + 1u) * sizeof(wchar_t));
    LONG r = RegSetKeyValueW(HKEY_CURRENT_USER, BB_RUN_SUBKEY, BB_RUN_VALUE, REG_SZ, cmd, bytes);
    return (r == ERROR_SUCCESS) ? 0 : -1;
}

int32_t bb_key_down(uint32_t vk) {
    if (vk == 0 || vk > 255u) return 0;
    return (GetAsyncKeyState((int)vk) < 0) ? 1 : 0;
}

int32_t bb_vk_name(uint32_t vk, uint8_t *dst, size_t cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    if (sc == 0) return -1;
    LONG lp = (LONG)(sc << 16);
    if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN ||
        vk == VK_INSERT || vk == VK_DELETE || vk == VK_HOME || vk == VK_END ||
        vk == VK_PRIOR || vk == VK_NEXT || vk == VK_RCONTROL || vk == VK_RMENU ||
        vk == VK_DIVIDE || vk == VK_NUMLOCK) {
        lp |= (1L << 24);
    }
    wchar_t name[64];
    int n = GetKeyNameTextW(lp, name, 64);
    if (n <= 0) return -1;
    return wide_to_utf8_buf(name, dst, cap, out_len);
}

int32_t bb_tray_running(void) {
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, BB_TRAY_MUTEX);
    if (!h) return 0;
    CloseHandle(h);
    return 1;
}

uint32_t bb_tray_pid(void) {
    HWND hw = FindWindowW(BB_HOST_CLASS, NULL);
    if (!hw) return 0u;
    DWORD pid = 0;
    GetWindowThreadProcessId(hw, &pid);
    return (uint32_t)pid;
}

int32_t bb_post_tray(uint32_t msg, uint64_t wparam) {
    HWND hw = FindWindowW(BB_HOST_CLASS, NULL);
    if (!hw) return 0;
    return PostMessageW(hw, msg, (WPARAM)wparam, 0) ? 1 : 0;
}

static size_t append_win_arg_quoted(wchar_t *dst, const wchar_t *arg) {
    size_t pos = 0;
    if (dst) dst[pos] = L'"';
    pos++;
    size_t bs = 0;
    for (const wchar_t *p = arg; *p; p++) {
        if (*p == L'\\') {
            bs++;
        } else if (*p == L'"') {
            for (size_t k = 0; k < bs * 2u + 1u; k++) {
                if (dst) dst[pos] = L'\\';
                pos++;
            }
            if (dst) dst[pos] = L'"';
            pos++;
            bs = 0;
        } else {
            for (size_t k = 0; k < bs; k++) {
                if (dst) dst[pos] = L'\\';
                pos++;
            }
            bs = 0;
            if (dst) dst[pos] = *p;
            pos++;
        }
    }
    for (size_t k = 0; k < bs * 2u; k++) {
        if (dst) dst[pos] = L'\\';
        pos++;
    }
    if (dst) dst[pos] = L'"';
    pos++;
    return pos;
}

int32_t bb_spawn_mode(int32_t mode, const uint8_t *arg_utf8, size_t arg_len) {
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return -1;

    wchar_t *warg = NULL;
    if (arg_len > 0) {
        if (!arg_utf8 || utf8_to_wide_alloc(arg_utf8, arg_len, &warg) <= 0 || !warg) return -1;
    }

    const wchar_t *flag = NULL;
    if (mode == 0) flag = L" --background";
    else if (mode == 1) flag = L" --settings";
    else if (mode == 2) flag = L" --editor";
    else if (mode == 3) flag = L"";
    else if (mode == 4) flag = L" --apply-update";
    else { free(warg); return -1; }

    size_t flen = wcslen(flag);
    size_t qlen = (warg && warg[0] != 0) ? (1u + append_win_arg_quoted(NULL, warg)) : 0u;
    size_t total = 1u + n + 1u + flen + qlen + 1u;
    wchar_t *cmd = (wchar_t *)malloc(total * sizeof(wchar_t));
    if (!cmd) { free(warg); return -1; }
    size_t pos = 0;
    cmd[pos++] = L'"';
    memcpy(cmd + pos, exe, n * sizeof(wchar_t)); pos += n;
    cmd[pos++] = L'"';
    memcpy(cmd + pos, flag, flen * sizeof(wchar_t)); pos += flen;
    if (warg && warg[0] != 0) {
        cmd[pos++] = L' ';
        pos += append_win_arg_quoted(cmd + pos, warg);
    }
    cmd[pos] = 0;
    free(warg);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));
    BOOL ok = CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    free(cmd);
    if (!ok) return -2;
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return 0;
}

static int json_append(char **buf, size_t *len, size_t *cap, const char *s, size_t n) {
    if (n > (size_t)-1 - 1u || *len > (size_t)-1 - (n + 1u)) return -1;
    size_t need = *len + n + 1u;
    if (need > *cap) {
        size_t nc = (*cap == 0) ? 512u : *cap;
        while (nc < need) {
            if (nc > (size_t)-1 / 2u) { nc = need; break; }
            nc *= 2u;
        }
        char *nb = (char *)realloc(*buf, nc);
        if (!nb) return -1;
        *buf = nb;
        *cap = nc;
    }
    memcpy(*buf + *len, s, n);
    *len += n;
    (*buf)[*len] = 0;
    return 0;
}

static int json_append_escaped_w(char **buf, size_t *len, size_t *cap, const wchar_t *ws) {
    if (!ws) return 0;
    int need = WideCharToMultiByte(CP_UTF8, 0, ws, -1, NULL, 0, NULL, NULL);
    if (need <= 1) return 0;
    char *tmp = (char *)malloc((size_t)need);
    if (!tmp) return -1;
    int got = WideCharToMultiByte(CP_UTF8, 0, ws, -1, tmp, need, NULL, NULL);
    if (got <= 1) { free(tmp); return 0; }
    int rc = 0;
    for (int i = 0; i < got - 1 && rc == 0; i++) {
        unsigned char c = (unsigned char)tmp[i];
        if (c == '"' || c == '\\') {
            char esc[2] = { '\\', (char)c };
            rc = json_append(buf, len, cap, esc, 2);
        } else if (c < 0x20u) {
            char esc[8];
            int el = snprintf(esc, sizeof(esc), "\\u%04x", c);
            rc = json_append(buf, len, cap, esc, (size_t)el);
        } else {
            rc = json_append(buf, len, cap, (const char *)&c, 1);
        }
    }
    free(tmp);
    return rc;
}

static const CLSID kBbClsidMMDevEnum = {
    0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e }
};
static const IID kBbIidMMDevEnum = {
    0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 }
};

int32_t bb_list_mics_json(uint8_t *dst, size_t cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!dst || !out_len || cap < 2u) return -1;

    HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    int did_co = SUCCEEDED(co);

    char *jbuf = NULL;
    size_t jlen = 0, jcap = 0;
    if (json_append(&jbuf, &jlen, &jcap, "[", 1) != 0) {
        if (did_co) CoUninitialize();
        return -2;
    }

    int json_ok = 1;
    IMMDeviceEnumerator *en = NULL;
    if (SUCCEEDED(CoCreateInstance(&kBbClsidMMDevEnum, NULL, CLSCTX_ALL,
                                   &kBbIidMMDevEnum, (void **)&en)) && en) {
        IMMDeviceCollection *col = NULL;
        if (SUCCEEDED(IMMDeviceEnumerator_EnumAudioEndpoints(en, eCapture, DEVICE_STATE_ACTIVE, &col)) && col) {
            UINT count = 0;
            (void)IMMDeviceCollection_GetCount(col, &count);
            int first = 1;
            for (UINT i = 0; i < count && json_ok; i++) {
                IMMDevice *dev = NULL;
                if (FAILED(IMMDeviceCollection_Item(col, i, &dev)) || !dev) continue;
                LPWSTR id = NULL;
                (void)IMMDevice_GetId(dev, &id);
                IPropertyStore *ps = NULL;
                PROPVARIANT pv;
                PropVariantInit(&pv);
                const wchar_t *name = L"Microphone";
                if (SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &ps)) && ps) {
                    if (SUCCEEDED(IPropertyStore_GetValue(ps, &PKEY_Device_FriendlyName, &pv)) &&
                        pv.vt == VT_LPWSTR && pv.pwszVal) {
                        name = pv.pwszVal;
                    }
                }
                if (!first && json_append(&jbuf, &jlen, &jcap, ",", 1) != 0) json_ok = 0;
                first = 0;
                if (json_ok && json_append(&jbuf, &jlen, &jcap, "{\"id\":\"", 7) != 0) json_ok = 0;
                if (json_ok && id && json_append_escaped_w(&jbuf, &jlen, &jcap, id) != 0) json_ok = 0;
                if (json_ok && json_append(&jbuf, &jlen, &jcap, "\",\"name\":\"", 10) != 0) json_ok = 0;
                if (json_ok && json_append_escaped_w(&jbuf, &jlen, &jcap, name) != 0) json_ok = 0;
                if (json_ok && json_append(&jbuf, &jlen, &jcap, "\"}", 2) != 0) json_ok = 0;

                PropVariantClear(&pv);
                if (ps) IPropertyStore_Release(ps);
                if (id) CoTaskMemFree(id);
                IMMDevice_Release(dev);
            }
            IMMDeviceCollection_Release(col);
        }
        IMMDeviceEnumerator_Release(en);
    }
    if (did_co) CoUninitialize();
    if (!json_ok || json_append(&jbuf, &jlen, &jcap, "]", 1) != 0) {
        free(jbuf);
        return -2;
    }
    if (!jbuf || jlen > cap || jlen > (size_t)UINT32_MAX) {
        free(jbuf);
        return -3;
    }
    memcpy(dst, jbuf, jlen);
    *out_len = (uint32_t)jlen;
    free(jbuf);
    return 0;
}

// Delay-loaded WinHTTP GET helper (zero static winhttp.dll import).
typedef HINTERNET (WINAPI *PFN_WinHttpOpen)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
typedef HINTERNET (WINAPI *PFN_WinHttpConnect)(HINTERNET, LPCWSTR, INTERNET_PORT, DWORD);
typedef HINTERNET (WINAPI *PFN_WinHttpOpenRequest)(HINTERNET, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR *, DWORD);
typedef BOOL (WINAPI *PFN_WinHttpSendRequest)(HINTERNET, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR);
typedef BOOL (WINAPI *PFN_WinHttpReceiveResponse)(HINTERNET, LPVOID);
typedef BOOL (WINAPI *PFN_WinHttpQueryHeaders)(HINTERNET, DWORD, LPCWSTR, LPVOID, LPDWORD, LPDWORD);
typedef BOOL (WINAPI *PFN_WinHttpQueryDataAvailable)(HINTERNET, LPDWORD);
typedef BOOL (WINAPI *PFN_WinHttpReadData)(HINTERNET, LPVOID, DWORD, LPDWORD);
typedef BOOL (WINAPI *PFN_WinHttpCloseHandle)(HINTERNET);
typedef BOOL (WINAPI *PFN_WinHttpCrackUrl)(LPCWSTR, DWORD, DWORD, LPURL_COMPONENTS);
typedef BOOL (WINAPI *PFN_WinHttpSetTimeouts)(HINTERNET, int, int, int, int);

int32_t bb_https_get(const uint8_t *url, size_t url_len, uint8_t *dst, size_t cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!url || url_len == 0 || !dst || !out_len || cap == 0) return -1;
    wchar_t *wurl = NULL;
    if (utf8_to_wide_alloc(url, url_len, &wurl) <= 0) return -1;
    size_t wurl_len = wcslen(wurl);
    if (wurl_len > (size_t)UINT32_MAX) { free(wurl); return -1; }

    HMODULE dll = LoadLibraryExW(L"winhttp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) { free(wurl); return -2; }

    PFN_WinHttpOpen pOpen = (PFN_WinHttpOpen)(void *)GetProcAddress(dll, "WinHttpOpen");
    PFN_WinHttpConnect pConnect = (PFN_WinHttpConnect)(void *)GetProcAddress(dll, "WinHttpConnect");
    PFN_WinHttpOpenRequest pReq = (PFN_WinHttpOpenRequest)(void *)GetProcAddress(dll, "WinHttpOpenRequest");
    PFN_WinHttpSendRequest pSend = (PFN_WinHttpSendRequest)(void *)GetProcAddress(dll, "WinHttpSendRequest");
    PFN_WinHttpReceiveResponse pRecv = (PFN_WinHttpReceiveResponse)(void *)GetProcAddress(dll, "WinHttpReceiveResponse");
    PFN_WinHttpQueryHeaders pQueryHdr = (PFN_WinHttpQueryHeaders)(void *)GetProcAddress(dll, "WinHttpQueryHeaders");
    PFN_WinHttpQueryDataAvailable pAvail = (PFN_WinHttpQueryDataAvailable)(void *)GetProcAddress(dll, "WinHttpQueryDataAvailable");
    PFN_WinHttpReadData pRead = (PFN_WinHttpReadData)(void *)GetProcAddress(dll, "WinHttpReadData");
    PFN_WinHttpCloseHandle pClose = (PFN_WinHttpCloseHandle)(void *)GetProcAddress(dll, "WinHttpCloseHandle");
    PFN_WinHttpCrackUrl pCrack = (PFN_WinHttpCrackUrl)(void *)GetProcAddress(dll, "WinHttpCrackUrl");
    PFN_WinHttpSetTimeouts pTimeouts = (PFN_WinHttpSetTimeouts)(void *)GetProcAddress(dll, "WinHttpSetTimeouts");

    int32_t rc = -3;
    HINTERNET hSes = NULL, hCon = NULL, hReq = NULL;
    if (!pOpen || !pConnect || !pReq || !pSend || !pRecv || !pQueryHdr || !pAvail || !pRead || !pClose || !pCrack) {
        goto done;
    }

    URL_COMPONENTS uc;
    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256];
    wchar_t path[1024];
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;  uc.dwUrlPathLength = 1024;
    if (!pCrack(wurl, (DWORD)wurl_len, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) { rc = -4; goto done; }

    hSes = pOpen(L"Blippy/0.1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSes) { rc = -5; goto done; }
    if (pTimeouts) (void)pTimeouts(hSes, 10000, 10000, 15000, 30000);
    hCon = pConnect(hSes, host, uc.nPort ? uc.nPort : INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hCon) { rc = -5; goto done; }
    hReq = pReq(hCon, L"GET", path[0] ? path : L"/", NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hReq) { rc = -5; goto done; }
    if (!pSend(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !pRecv(hReq, NULL)) {
        rc = -6; goto done;
    }
    DWORD status = 0, ssz = sizeof(status);
    if (!pQueryHdr(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssz, WINHTTP_NO_HEADER_INDEX) || status == 0) {
        rc = -6; goto done;
    }
    if (status < 200 || status >= 300) { rc = -(int32_t)(1000u + status); goto done; }

    size_t total = 0;
    for (;;) {
        DWORD avail = 0;
        if (!pAvail(hReq, &avail)) { rc = -7; goto done; }
        if (avail == 0) break;
        if ((size_t)avail > cap - total || (size_t)avail > (size_t)UINT32_MAX - total) { rc = -8; goto done; }
        DWORD got = 0;
        if (!pRead(hReq, dst + total, avail, &got)) { rc = -7; goto done; }
        if (got == 0) break;
        total += got;
    }
    *out_len = (uint32_t)total;
    rc = 0;

done:
    if (hReq && pClose) pClose(hReq);
    if (hCon && pClose) pClose(hCon);
    if (hSes && pClose) pClose(hSes);
    FreeLibrary(dll);
    free(wurl);
    return rc;
}
