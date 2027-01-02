/* Win32 bridge for Blippy Settings and Editor windows.
 * Responsibilities: atomic/async config.json I/O, folder picker, autostart registry,
 * update check, and frameless/fullscreen window helpers.
 * Invariants: sets BLOOD_UI_CLEARTYPE=0 before ui_gpu_create; never blocks the UI
 * thread on config writes. */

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
    BOOL ok = CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS, NULL, NULL, &si, &pi);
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

    hSes = pOpen(L"Blippy/1.1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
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

int32_t bb_pick_folder(uint8_t *dst, size_t cap, uint32_t *out_len) {
    if (!out_len) return -1;
    *out_len = 0;
    if (!dst || cap == 0) return -1;

    HRESULT co_hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    int did_co = SUCCEEDED(co_hr);
    IFileOpenDialog *dlg = NULL;
    int32_t rc = -2;
    if (SUCCEEDED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&dlg)) && dlg) {
        DWORD opts = 0;
        if (SUCCEEDED(IFileOpenDialog_GetOptions(dlg, &opts))) {
            (void)IFileOpenDialog_SetOptions(dlg, opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        }
        if (SUCCEEDED(IFileOpenDialog_Show(dlg, NULL))) {
            IShellItem *item = NULL;
            if (SUCCEEDED(IFileOpenDialog_GetResult(dlg, &item)) && item) {
                PWSTR path = NULL;
                if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &path)) && path) {
                    int n = WideCharToMultiByte(CP_UTF8, 0, path, -1, (char *)dst, (int)cap, NULL, NULL);
                    if (n > 1) {
                        *out_len = (uint32_t)(n - 1);
                        rc = 0;
                    } else {
                        rc = -3;
                    }
                    CoTaskMemFree(path);
                }
                IShellItem_Release(item);
            }
        } else {
            rc = 1; /* cancelled */
        }
        IFileOpenDialog_Release(dlg);
    }
    if (did_co) CoUninitialize();
    return rc;
}

// ---------- Native Blood Settings window chrome & utility helpers ----------
// Delay-loaded dwmapi.dll so the tray process never pulls DWM imports eagerly.
typedef struct {
    int cxLeftWidth;
    int cxRightWidth;
    int cyTopHeight;
    int cyBottomHeight;
} BB_MARGINS;
typedef HRESULT (WINAPI *PFN_DwmExtendFrameIntoClientArea)(HWND, const BB_MARGINS *);
typedef HRESULT (WINAPI *PFN_DwmSetWindowAttribute)(HWND, DWORD, LPCVOID, DWORD);

static HANDLE g_settings_mutex = NULL;

int32_t bb_acquire_settings_mutex(void) {
    if (g_settings_mutex) return 0;
    HANDLE m = CreateMutexW(NULL, FALSE, L"Local\\Blippy.Settings");
    if (!m) return -1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(m);
        HWND existing = FindWindowW(NULL, L"Blippy");
        if (existing) {
            ShowWindow(existing, IsIconic(existing) ? SW_RESTORE : SW_SHOW);
            SetForegroundWindow(existing);
        }
        return 1;
    }
    g_settings_mutex = m;
    return 0;
}

void bb_release_settings_mutex(void) {
    if (g_settings_mutex) {
        CloseHandle(g_settings_mutex);
        g_settings_mutex = NULL;
    }
}

static WNDPROC g_orig_wndproc = NULL;
static CRITICAL_SECTION g_ed_input_cs;
static volatile LONG g_ed_input_init = 0;
static volatile LONG g_ed_wheel_enabled = 0;
static float g_ed_tl_top_y = 640.0f;
static float g_ed_wheel_dy = 0.0f;
static float g_ed_wheel_dx = 0.0f;
static int32_t g_ed_wheel_ctrl = 0;
static int32_t g_ed_wheel_shift = 0;
static float g_ed_wheel_x = 0.0f;
static float g_ed_wheel_y = 0.0f;
static volatile LONG g_ed_wheel_dirty = 0;
static volatile LONG g_ed_ctrl_zoom_mask = 0;

static void ed_input_ensure_cs(void) {
    if (InterlockedCompareExchange(&g_ed_input_init, 1, 0) == 0) {
        InitializeCriticalSection(&g_ed_input_cs);
        InterlockedExchange(&g_ed_input_init, 2);
    }
    while (InterlockedCompareExchange(&g_ed_input_init, 2, 2) != 2) Sleep(0);
}

void bb_ed_set_wheel_zone(float tl_top_y, int32_t enabled) {
    ed_input_ensure_cs();
    g_ed_tl_top_y = tl_top_y;
    InterlockedExchange(&g_ed_wheel_enabled, enabled ? 1 : 0);
}

int32_t bb_ed_poll_wheel(float *out_dy, float *out_dx, int32_t *out_ctrl, int32_t *out_shift, float *out_x, float *out_y) {
    if (InterlockedCompareExchange(&g_ed_input_init, 2, 2) != 2) return 0;
    if (InterlockedExchange(&g_ed_wheel_dirty, 0) == 0) return 0;
    EnterCriticalSection(&g_ed_input_cs);
    if (out_dy) *out_dy = g_ed_wheel_dy;
    if (out_dx) *out_dx = g_ed_wheel_dx;
    if (out_ctrl) *out_ctrl = g_ed_wheel_ctrl;
    if (out_shift) *out_shift = g_ed_wheel_shift;
    if (out_x) *out_x = g_ed_wheel_x;
    if (out_y) *out_y = g_ed_wheel_y;
    g_ed_wheel_dy = 0.0f;
    g_ed_wheel_dx = 0.0f;
    LeaveCriticalSection(&g_ed_input_cs);
    return 1;
}

int32_t bb_ed_poll_ctrl_zoom(void) {
    return (int32_t)InterlockedExchange(&g_ed_ctrl_zoom_mask, 0);
}
static HWND g_blippy_hwnd = NULL;

static BOOL CALLBACK bb_find_own_hwnd_cb(HWND hwnd, LPARAM lp) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(hwnd) && GetWindow(hwnd, GW_OWNER) == NULL) {
        wchar_t cls[64];
        if (GetClassNameW(hwnd, cls, 64) > 0 && wcscmp(cls, BB_HOST_CLASS) != 0) {
            *(HWND *)lp = hwnd;
            return FALSE;
        }
    }
    return TRUE;
}

static volatile LONG g_bb_fs_active = 0;
extern uint64_t blood_ui_toggle_fullscreen(uint64_t host);

static HWND bb_resolve_hwnd(uint64_t hwnd_u64) {
    if (hwnd_u64 != 0 && IsWindow((HWND)(uintptr_t)hwnd_u64)) {
        g_blippy_hwnd = (HWND)(uintptr_t)hwnd_u64;
        return g_blippy_hwnd;
    }
    if (g_blippy_hwnd && IsWindow(g_blippy_hwnd)) return g_blippy_hwnd;
    HWND found = NULL;
    EnumWindows(bb_find_own_hwnd_cb, (LPARAM)&found);
    if (found) g_blippy_hwnd = found;
    return found;
}

HWND bb_resolve_hwnd_pub(uint64_t hwnd_u64) {
    return bb_resolve_hwnd(hwnd_u64);
}

float bb_win_dpi_scale(uint64_t hwnd_u64) {
    HWND hwnd = bb_resolve_hwnd(hwnd_u64);
    if (!hwnd) return 1.0f;
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        typedef UINT (WINAPI *PFN_GetDpiForWindow)(HWND);
        PFN_GetDpiForWindow fn = (PFN_GetDpiForWindow)(void *)GetProcAddress(u32, "GetDpiForWindow");
        if (fn) {
            UINT dpi = fn(hwnd);
            if (dpi >= 48u && dpi <= 480u) return (float)dpi / 96.0f;
        }
    }
    return 1.0f;
}

void bb_cursor_client_pt(uint64_t hwnd_u64, float *out_x, float *out_y) {
    if (out_x) *out_x = 0.0f;
    if (out_y) *out_y = 0.0f;
    HWND hwnd = bb_resolve_hwnd(hwnd_u64);
    if (!hwnd) return;
    POINT pt;
    if (!GetCursorPos(&pt)) return;
    if (!ScreenToClient(hwnd, &pt)) return;
    float sc = bb_win_dpi_scale(hwnd_u64);
    if (sc <= 0.1f) sc = 1.0f;
    if (out_x) *out_x = (float)pt.x / sc;
    if (out_y) *out_y = (float)pt.y / sc;
}

static LRESULT CALLBACK bb_frameless_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_GETMINMAXINFO && InterlockedCompareExchange(&g_bb_fs_active, 0, 0) == 0) {
        MINMAXINFO *mmi = (MINMAXINFO *)lp;
        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi;
        ZeroMemory(&mi, sizeof(mi));
        mi.cbSize = sizeof(mi);
        if (mmi && GetMonitorInfoW(mon, &mi)) {
            mmi->ptMaxPosition.x = mi.rcWork.left - mi.rcMonitor.left;
            mmi->ptMaxPosition.y = mi.rcWork.top - mi.rcMonitor.top;
            mmi->ptMaxSize.x = mi.rcWork.right - mi.rcWork.left;
            mmi->ptMaxSize.y = mi.rcWork.bottom - mi.rcWork.top;
        }
    }
    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && wp == VK_F11 && (lp & (1LL << 30)) == 0) {
        LONG next = InterlockedCompareExchange(&g_bb_fs_active, 0, 0) ? 0 : 1;
        InterlockedExchange(&g_bb_fs_active, next);
        /* Let shell_win.c handle the actual toggle cleanly. */
    }
    if (msg == WM_KEYDOWN && InterlockedCompareExchange(&g_ed_wheel_enabled, 0, 0) != 0) {
        if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
            if (wp == VK_ADD || wp == VK_OEM_PLUS) {
                InterlockedOr(&g_ed_ctrl_zoom_mask, 1);
                return 0;
            }
            if (wp == VK_SUBTRACT || wp == VK_OEM_MINUS) {
                InterlockedOr(&g_ed_ctrl_zoom_mask, 2);
                return 0;
            }
            if (wp == '0' && (lp & (1LL << 30)) == 0) {
                InterlockedOr(&g_ed_ctrl_zoom_mask, 4);
                return 0;
            }
        }
    }
    if ((msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) && InterlockedCompareExchange(&g_ed_wheel_enabled, 0, 0) != 0) {
        POINT pt = { (int)(short)LOWORD(lp), (int)(short)HIWORD(lp) };
        ScreenToClient(hwnd, &pt);
        UINT dpi = GetDpiForWindow(hwnd);
        float sc = dpi ? ((float)dpi / 96.0f) : 1.0f;
        if (sc <= 0.1f) sc = 1.0f;
        float lx = (float)pt.x / sc;
        float ly = (float)pt.y / sc;
        if (ly >= g_ed_tl_top_y) {
            ed_input_ensure_cs();
            float delta = (float)(short)HIWORD(wp) / 120.0f;
            int32_t ctrl = (LOWORD(wp) & MK_CONTROL) ? 1 : 0;
            int32_t shift = (LOWORD(wp) & MK_SHIFT) ? 1 : 0;
            EnterCriticalSection(&g_ed_input_cs);
            if (msg == WM_MOUSEWHEEL) g_ed_wheel_dy += delta;
            else g_ed_wheel_dx += delta;
            g_ed_wheel_ctrl = ctrl;
            g_ed_wheel_shift = shift;
            g_ed_wheel_x = lx;
            g_ed_wheel_y = ly;
            InterlockedExchange(&g_ed_wheel_dirty, 1);
            LeaveCriticalSection(&g_ed_input_cs);
            return 0;
        }
    }
    if (msg == WM_NCCALCSIZE && wp != 0) {
        NCCALCSIZE_PARAMS *nc = (NCCALCSIZE_PARAMS *)lp;
        if (IsZoomed(hwnd) && InterlockedCompareExchange(&g_bb_fs_active, 0, 0) == 0) {
            HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi;
            ZeroMemory(&mi, sizeof(mi));
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(mon, &mi)) {
                nc->rgrc[0] = mi.rcWork;
            }
        }
        return 0;
    }
    if (msg == WM_NCHITTEST && !IsZoomed(hwnd)) {
        POINT pt = { (int)(short)LOWORD(lp), (int)(short)HIWORD(lp) };
        RECT rc;
        if (GetWindowRect(hwnd, &rc)) {
            const int b = 7;
            int left = (pt.x < rc.left + b);
            int right = (pt.x >= rc.right - b);
            int top = (pt.y < rc.top + b);
            int bottom = (pt.y >= rc.bottom - b);
            if (top && left) return HTTOPLEFT;
            if (top && right) return HTTOPRIGHT;
            if (bottom && left) return HTBOTTOMLEFT;
            if (bottom && right) return HTBOTTOMRIGHT;
            if (left) return HTLEFT;
            if (right) return HTRIGHT;
            if (top) return HTTOP;
            if (bottom) return HTBOTTOM;
        }
    }
    if (g_orig_wndproc) {
        return CallWindowProcW(g_orig_wndproc, hwnd, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int32_t bb_win_set_frameless(uint64_t hwnd_u64) {
    HWND hwnd = bb_resolve_hwnd(hwnd_u64);
    if (!hwnd) return -1;

    if (!g_orig_wndproc) {
        WNDPROC prev = (WNDPROC)(void *)GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
        if (prev && prev != bb_frameless_wndproc) {
            g_orig_wndproc = prev;
            (void)SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)(void *)bb_frameless_wndproc);
        }
    }

    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    style &= ~((LONG_PTR)WS_CAPTION);
    style |= (LONG_PTR)(WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_CLIPCHILDREN);
    SetWindowLongPtrW(hwnd, GWL_STYLE, style);

    HMODULE dwm = LoadLibraryExW(L"dwmapi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (dwm) {
        PFN_DwmSetWindowAttribute pSetAttr =
            (PFN_DwmSetWindowAttribute)(void *)GetProcAddress(dwm, "DwmSetWindowAttribute");
        PFN_DwmExtendFrameIntoClientArea pExtend =
            (PFN_DwmExtendFrameIntoClientArea)(void *)GetProcAddress(dwm, "DwmExtendFrameIntoClientArea");
        if (pSetAttr) {
            BOOL dark = TRUE;
            (void)pSetAttr(hwnd, 20u /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
            DWORD corner = 2u /* DWMWCP_ROUND */;
            (void)pSetAttr(hwnd, 33u /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof(corner));
        }
        if (pExtend) {
            BB_MARGINS m = { 0, 0, 0, 1 };
            (void)pExtend(hwnd, &m);
        }
        FreeLibrary(dwm);
    }

    SetWindowPos(hwnd, NULL, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    return 0;
}

void bb_win_start_drag(uint64_t hwnd_u64) {
    HWND hwnd = bb_resolve_hwnd(hwnd_u64);
    if (!hwnd) return;
    ReleaseCapture();
    SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
}

void bb_win_minimize(uint64_t hwnd_u64) {
    HWND hwnd = bb_resolve_hwnd(hwnd_u64);
    if (hwnd) ShowWindow(hwnd, SW_MINIMIZE);
}

void bb_win_toggle_maximize(uint64_t hwnd_u64) {
    HWND hwnd = bb_resolve_hwnd(hwnd_u64);
    if (hwnd) ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
}

void bb_win_close(uint64_t hwnd_u64) {
    HWND hwnd = bb_resolve_hwnd(hwnd_u64);
    if (hwnd) PostMessageW(hwnd, WM_CLOSE, 0, 0);
}

static int64_t filetime_to_unix_s(FILETIME ft) {
    ULARGE_INTEGER uli;
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    const uint64_t epoch_diff = 116444736000000000ULL;
    if (uli.QuadPart < epoch_diff) return 0;
    return (int64_t)((uli.QuadPart - epoch_diff) / 10000000ULL);
}

static void scan_mp4_dir(const wchar_t *dir, int depth, uint32_t *count, int64_t *latest) {
    size_t dlen = wcslen(dir);
    if (dlen + 3u >= 520u) return;
    wchar_t pattern[524];
    memcpy(pattern, dir, dlen * sizeof(wchar_t));
    pattern[dlen] = L'\\';
    pattern[dlen + 1] = L'*';
    pattern[dlen + 2] = 0;

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.cFileName[0] == L'.' &&
            (fd.cFileName[1] == 0 || (fd.cFileName[1] == L'.' && fd.cFileName[2] == 0))) {
            continue;
        }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth == 0) {
                size_t flen = wcslen(fd.cFileName);
                if (dlen + 1u + flen < 516u) {
                    wchar_t sub[524];
                    memcpy(sub, dir, dlen * sizeof(wchar_t));
                    sub[dlen] = L'\\';
                    memcpy(sub + dlen + 1u, fd.cFileName, (flen + 1u) * sizeof(wchar_t));
                    scan_mp4_dir(sub, 1, count, latest);
                }
            }
            continue;
        }
        size_t flen = wcslen(fd.cFileName);
        if (flen >= 4u && _wcsicmp(fd.cFileName + flen - 4u, L".mp4") == 0) {
            (*count)++;
            int64_t sec = filetime_to_unix_s(fd.ftLastWriteTime);
            if (sec > *latest) *latest = sec;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

int32_t bb_clips_stats(const uint8_t *dir_utf8, size_t dir_len, uint32_t *out_count, int64_t *out_last_unix) {
    if (out_count) *out_count = 0;
    if (out_last_unix) *out_last_unix = 0;
    if (!dir_utf8 || dir_len == 0 || !out_count || !out_last_unix) return -1;
    wchar_t *wdir = NULL;
    if (utf8_to_wide_alloc(dir_utf8, dir_len, &wdir) <= 0 || !wdir) return -1;
    uint32_t cnt = 0;
    int64_t last = 0;
    scan_mp4_dir(wdir, 0, &cnt, &last);
    free(wdir);
    *out_count = cnt;
    *out_last_unix = last;
    return 0;
}

int64_t bb_unix_now_sec(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return filetime_to_unix_s(ft);
}

static uint8_t g_hk_prev[256];
static int g_hk_armed = 0;

void bb_hotkey_capture_arm(void) {
    for (int vk = 0; vk < 256; vk++) {
        g_hk_prev[vk] = (GetAsyncKeyState(vk) & 0x8000) ? 1u : 0u;
    }
    g_hk_armed = 1;
}

/* Returns: 0 = waiting, 1 = captured (out_vk, out_mods), 2 = cancelled (Esc). */
int32_t bb_hotkey_capture_poll(uint32_t *out_vk, uint32_t *out_mods) {
    if (out_vk) *out_vk = 0;
    if (out_mods) *out_mods = 0;
    if (!g_hk_armed || !out_vk || !out_mods) return 0;

    for (int vk = 0x08; vk <= 0xFE; vk++) {
        uint8_t down = (GetAsyncKeyState(vk) & 0x8000) ? 1u : 0u;
        uint8_t was = g_hk_prev[vk];
        g_hk_prev[vk] = down;
        if (!down || was) continue;
        /* Ignore mouse buttons and modifier-only keys. */
        if (vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
            vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
            vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
            vk == VK_LWIN || vk == VK_RWIN || vk == VK_CAPITAL) {
            continue;
        }
        if (vk == VK_ESCAPE) {
            g_hk_armed = 0;
            return 2;
        }
        uint32_t mods = 0;
        if (GetAsyncKeyState(VK_MENU) & 0x8000) mods |= 1u;    /* MOD_ALT */
        if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= 2u; /* MOD_CONTROL */
        if (GetAsyncKeyState(VK_SHIFT) & 0x8000) mods |= 4u;   /* MOD_SHIFT */
        *out_vk = (uint32_t)vk;
        *out_mods = mods;
        g_hk_armed = 0;
        return 1;
    }
    return 0;
}

int32_t bb_find_latest_tag(const uint8_t *json, size_t len, uint8_t *out_tag, size_t cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!json || len < 12 || !out_tag || !out_len || cap == 0) return -1;
    const char *needle = "\"tag_name\"";
    size_t nlen = 10u;
    for (size_t i = 0; i + nlen + 3u < len; i++) {
        if (memcmp(json + i, needle, nlen) == 0) {
            size_t j = i + nlen;
            while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == ':')) j++;
            if (j < len && json[j] == '"') {
                j++;
                size_t start = j;
                while (j < len && json[j] != '"') j++;
                size_t tlen = j - start;
                if (tlen > 0 && tlen < cap) {
                    memcpy(out_tag, json + start, tlen);
                    *out_len = (uint32_t)tlen;
                    return 0;
                }
            }
        }
    }
    return -2;
}

extern const uint8_t g_electrolize_ttf[];
extern const size_t g_electrolize_ttf_len;

/* Writes embedded Electrolize-Regular.ttf to %LOCALAPPDATA%\Blippy\fonts\ once and returns UTF-8 path. */
int32_t bb_ensure_font_path(uint8_t *dst, size_t cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!dst || !out_len || cap == 0) return -1;

    wchar_t base[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        n = GetTempPathW(MAX_PATH, base);
        if (n == 0 || n >= MAX_PATH) return -2;
    }

    wchar_t dir1[MAX_PATH];
    wchar_t dir2[MAX_PATH];
    wchar_t fpath[MAX_PATH];
    int r1 = swprintf(dir1, MAX_PATH, L"%ls\\Blippy", base);
    int r2 = swprintf(dir2, MAX_PATH, L"%ls\\Blippy\\fonts", base);
    int r3 = swprintf(fpath, MAX_PATH, L"%ls\\Blippy\\fonts\\Electrolize-Regular.ttf", base);
    if (r1 <= 0 || r2 <= 0 || r3 <= 0) return -3;

    (void)CreateDirectoryW(dir1, NULL);
    (void)CreateDirectoryW(dir2, NULL);

    int need_write = 1;
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExW(fpath, GetFileExInfoStandard, &fad)) {
        uint64_t fsz = ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
        if (fsz == (uint64_t)g_electrolize_ttf_len) need_write = 0;
    }
    if (need_write) {
        HANDLE h = CreateFileW(fpath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) return -4;
        DWORD written = 0;
        BOOL ok = WriteFile(h, g_electrolize_ttf, (DWORD)g_electrolize_ttf_len, &written, NULL);
        CloseHandle(h);
        if (!ok || (size_t)written != g_electrolize_ttf_len) return -5;
    }

    int u8len = WideCharToMultiByte(CP_UTF8, 0, fpath, -1, NULL, 0, NULL, NULL);
    if (u8len <= 1 || (size_t)(u8len - 1) > cap) return -6;
    (void)WideCharToMultiByte(CP_UTF8, 0, fpath, -1, (char *)dst, (int)cap, NULL, NULL);
    *out_len = (uint32_t)(u8len - 1);
    return 0;
}

typedef UINT (WINAPI *PFN_GetDpiForWindow)(HWND);

/* Returns the window client area in logical DIP points (96 DPI basis). */
int32_t bb_win_client_size(uint64_t hwnd_u64, float *out_w, float *out_h) {
    if (out_w) *out_w = 0.0f;
    if (out_h) *out_h = 0.0f;
    if (!out_w || !out_h) return -1;
    HWND hwnd = bb_resolve_hwnd(hwnd_u64);
    if (!hwnd) return -1;
    RECT rc;
    if (!GetClientRect(hwnd, &rc)) return -2;
    float scale = 1.0f;
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        PFN_GetDpiForWindow pDpi = (PFN_GetDpiForWindow)(void *)GetProcAddress(u32, "GetDpiForWindow");
        if (pDpi) {
            UINT dpi = pDpi(hwnd);
            if (dpi >= 72u && dpi <= 480u) scale = (float)dpi / 96.0f;
        }
    }
    *out_w = (float)(rc.right - rc.left) / scale;
    *out_h = (float)(rc.bottom - rc.top) / scale;
    return 0;
}

/* Replaces target_utf8 with the currently running update executable once tray/settings exit,
   then relaunches target_utf8. Pure Win32 C11 (zero Rust runtime dependency). */
int32_t bb_apply_update(const uint8_t *target_utf8, size_t target_len) {
    if (!target_utf8 || target_len == 0) return -1;
    wchar_t *wtarget = NULL;
    if (utf8_to_wide_alloc(target_utf8, target_len, &wtarget) <= 0 || !wtarget) return -1;

    for (int i = 0; i < 100; i++) {
        HANDLE hm = OpenMutexW(SYNCHRONIZE, FALSE, BB_TRAY_MUTEX);
        HANDLE hs = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\Blippy.Settings");
        int alive = (hm != NULL) || (hs != NULL);
        if (hm) CloseHandle(hm);
        if (hs) CloseHandle(hs);
        if (!alive) break;
        Sleep(100);
    }

    wchar_t me[MAX_PATH];
    DWORD mlen = GetModuleFileNameW(NULL, me, MAX_PATH);
    if (mlen == 0 || mlen >= MAX_PATH) {
        free(wtarget);
        return -2;
    }
    if (_wcsicmp(me, wtarget) == 0) {
        free(wtarget);
        return -3;
    }

    size_t tlen = wcslen(wtarget);
    wchar_t *wold = (wchar_t *)malloc((tlen + 16u) * sizeof(wchar_t));
    if (!wold) {
        free(wtarget);
        return -4;
    }
    wcscpy(wold, wtarget);
    wchar_t *dot = wcsrchr(wold, L'.');
    wchar_t *slash = wcsrchr(wold, L'\\');
    if (dot && (!slash || dot > slash)) {
        wcscpy(dot, L".old.exe");
    } else {
        wcscat(wold, L".old.exe");
    }

    (void)DeleteFileW(wold);
    if (!MoveFileExW(wtarget, wold, MOVEFILE_REPLACE_EXISTING)) {
        free(wold);
        free(wtarget);
        return -5;
    }
    if (!CopyFileW(me, wtarget, FALSE)) {
        (void)MoveFileExW(wold, wtarget, MOVEFILE_REPLACE_EXISTING);
        free(wold);
        free(wtarget);
        return -6;
    }

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);
    size_t clen = wcslen(wtarget) + 4u;
    wchar_t *cmd = (wchar_t *)malloc(clen * sizeof(wchar_t));
    if (cmd) {
        swprintf(cmd, clen, L"\"%ls\"", wtarget);
        if (CreateProcessW(wtarget, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS, NULL, NULL, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        free(cmd);
    }

    free(wold);
    free(wtarget);
    return 0;
}

/* Async coalesced config saver: ZERO UI-thread disk stalls, ZERO loading cursor! */
static CRITICAL_SECTION g_cfg_save_cs;
static volatile LONG g_cfg_save_init = 0;
static HANDLE g_cfg_save_ev = NULL;
static HANDLE g_cfg_save_thread = NULL;
static wchar_t g_cfg_save_path[MAX_PATH] = { 0 };
static uint8_t *g_cfg_save_buf = NULL;
static size_t g_cfg_save_len = 0;
static volatile LONG g_cfg_save_pending = 0;

extern int32_t win_set_current_thread_bg_eco(void);

static DWORD WINAPI bb_cfg_save_worker(LPVOID param) {
    (void)param;
    (void)win_set_current_thread_bg_eco();
    for (;;) {
        WaitForSingleObject(g_cfg_save_ev, INFINITE);
        for (;;) {
            wchar_t wp[MAX_PATH];
            uint8_t *copy = NULL;
            size_t len = 0;
            EnterCriticalSection(&g_cfg_save_cs);
            if (InterlockedExchange(&g_cfg_save_pending, 0) != 0 && g_cfg_save_path[0] != 0 && g_cfg_save_buf && g_cfg_save_len > 0) {
                wcsncpy(wp, g_cfg_save_path, MAX_PATH - 1);
                wp[MAX_PATH - 1] = 0;
                len = g_cfg_save_len;
                copy = (uint8_t *)malloc(len);
                if (copy) memcpy(copy, g_cfg_save_buf, len);
            }
            LeaveCriticalSection(&g_cfg_save_cs);
            if (!copy) break;

            /* Fast atomic write (no FlushFileBuffers / WRITE_THROUGH SSD barrier stall). */
            ensure_parent_dir_w(wp);
            wchar_t tmp[MAX_PATH + 32];
            LONG seq = InterlockedIncrement(&g_bb_tmp_seq);
            swprintf(tmp, MAX_PATH + 32, L"%ls.%lu.%ld.tmp", wp, (unsigned long)GetCurrentProcessId(), (long)seq);
            HANDLE hf = CreateFileW(tmp, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            int ok = 0;
            if (hf != INVALID_HANDLE_VALUE) {
                DWORD wr = 0;
                if (WriteFile(hf, copy, (DWORD)len, &wr, NULL) && wr == (DWORD)len) ok = 1;
                CloseHandle(hf);
            }
            free(copy);
            if (ok && MoveFileExW(tmp, wp, MOVEFILE_REPLACE_EXISTING)) {
                HWND hw = FindWindowW(BB_HOST_CLASS, NULL);
                if (hw) (void)PostMessageW(hw, WM_APP + 2, 0, 0);
            } else {
                DeleteFileW(tmp);
            }
            Sleep(25); /* Natural debounce: rapid slider drags coalesce cleanly into 1 write/reload. */
        }
    }
    return 0;
}

int32_t bb_save_config_async(const uint8_t *path, size_t path_len, const uint8_t *data, size_t data_len) {
    if (!path || path_len == 0 || !data || data_len == 0) return -1;
    if (InterlockedCompareExchange(&g_cfg_save_init, 1, 0) == 0) {
        InitializeCriticalSection(&g_cfg_save_cs);
        g_cfg_save_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
        g_cfg_save_thread = CreateThread(NULL, 0, bb_cfg_save_worker, NULL, 0, NULL);
        if (g_cfg_save_thread) SetThreadPriority(g_cfg_save_thread, THREAD_PRIORITY_BELOW_NORMAL);
        InterlockedExchange(&g_cfg_save_init, 2);
    }
    while (InterlockedCompareExchange(&g_cfg_save_init, 2, 2) != 2) Sleep(0);
    wchar_t *wp = NULL;
    if (utf8_to_wide_alloc(path, path_len, &wp) <= 0 || !wp) return -1;
    EnterCriticalSection(&g_cfg_save_cs);
    wcsncpy(g_cfg_save_path, wp, MAX_PATH - 1);
    g_cfg_save_path[MAX_PATH - 1] = 0;
    uint8_t *nb = (uint8_t *)realloc(g_cfg_save_buf, data_len);
    if (nb) {
        g_cfg_save_buf = nb;
        memcpy(g_cfg_save_buf, data, data_len);
        g_cfg_save_len = data_len;
        InterlockedExchange(&g_cfg_save_pending, 1);
    }
    LeaveCriticalSection(&g_cfg_save_cs);
    free(wp);
    if (g_cfg_save_ev) SetEvent(g_cfg_save_ev);
    return 0;
}

/* Returns primary monitor refresh rate in Hz (e.g. 60, 120, 144, 240). */
uint32_t bb_display_refresh_hz(void) {
    /* Query the active window's monitor (fallback: primary display) so multi-monitor setups match its real Hz. */
    HWND hw = GetForegroundWindow();
    if (hw) {
        HMONITOR hm = MonitorFromWindow(hw, MONITOR_DEFAULTTONEAREST);
        if (hm) {
            MONITORINFOEXW mi;
            ZeroMemory(&mi, sizeof(mi));
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hm, (MONITORINFO *)&mi)) {
                DEVMODEW dm;
                ZeroMemory(&dm, sizeof(dm));
                dm.dmSize = sizeof(dm);
                if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency >= 30u && dm.dmDisplayFrequency <= 500u) {
                    return (uint32_t)dm.dmDisplayFrequency;
                }
            }
        }
    }
    DEVMODEW dm;
    ZeroMemory(&dm, sizeof(dm));
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency >= 30u && dm.dmDisplayFrequency <= 500u) {
        return (uint32_t)dm.dmDisplayFrequency;
    }
    return 60u;
}

/* High-resolution monotonic clock in milliseconds for 240 FPS playhead smoothness. */
uint64_t bb_mono_now_ms(void) {
    static LARGE_INTEGER freq = { 0 };
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (freq.QuadPart <= 0) return (uint64_t)GetTickCount64();
    return (uint64_t)((now.QuadPart * 1000LL) / freq.QuadPart);
}

/* Absolute monitor borderless fullscreen tracked explicitly (never guessed from window rect,
   so Alt+Tab, Aero Snap, and Maximize can NEVER falsely trigger fullscreen!). */
int32_t bb_win_is_fullscreen(uint64_t hwnd_in) {
    (void)hwnd_in;
    return (InterlockedCompareExchange(&g_bb_fs_active, 0, 0) != 0) ? 1 : 0;
}

void bb_win_set_fullscreen(uint64_t hwnd_in, int32_t on) {
    LONG want = (on != 0) ? 1 : 0;
    LONG cur = InterlockedCompareExchange(&g_bb_fs_active, 0, 0);
    if (want != cur && hwnd_in != 0uLL) {
        InterlockedExchange(&g_bb_fs_active, want);
        (void)blood_ui_toggle_fullscreen(hwnd_in);
    }
}

int32_t bb_file_exists_utf8(const uint8_t *path, size_t path_len) {
    if (!path || path_len == 0) return 0;
    wchar_t *wp = NULL;
    if (utf8_to_wide_alloc(path, path_len, &wp) <= 0 || !wp) return 0;
    DWORD attr = GetFileAttributesW(wp);
    free(wp);
    return (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0u) ? 1 : 0;
}

int32_t bb_read_file_utf8(const uint8_t *path, size_t path_len, uint8_t *dst, size_t cap, uint32_t *out_len) {
    if (out_len) *out_len = 0u;
    if (!path || path_len == 0 || !dst || cap == 0) return -1;
    wchar_t *wp = NULL;
    if (utf8_to_wide_alloc(path, path_len, &wp) <= 0 || !wp) return -1;
    HANDLE h = CreateFileW(wp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wp);
    if (h == INVALID_HANDLE_VALUE) return -2;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || (uint64_t)sz.QuadPart > cap) {
        CloseHandle(h);
        return -3;
    }
    DWORD want = (DWORD)sz.QuadPart;
    DWORD got = 0;
    BOOL ok = (want == 0) ? TRUE : ReadFile(h, dst, want, &got, NULL);
    CloseHandle(h);
    if (!ok) return -4;
    if (out_len) *out_len = (uint32_t)got;
    return 0;
}

int32_t bb_write_file_atomic(const uint8_t *path, size_t path_len, const uint8_t *data, size_t data_len) {
    if (!path || path_len == 0 || !data) return -1;
    wchar_t *wp = NULL;
    if (utf8_to_wide_alloc(path, path_len, &wp) <= 0 || !wp) return -1;
    wchar_t dir[MAX_PATH], tmp[MAX_PATH];
    wcsncpy(dir, wp, MAX_PATH - 1); dir[MAX_PATH - 1] = 0;
    wchar_t *sl = wcsrchr(dir, L'\\');
    if (sl) { *sl = 0; CreateDirectoryW(dir, NULL); }
    swprintf(tmp, MAX_PATH, L"%ls.tmp", wp);
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) { free(wp); return -2; }
    DWORD wr = 0;
    BOOL ok = (data_len == 0) ? TRUE : WriteFile(h, data, (DWORD)data_len, &wr, NULL);
    if (ok) (void)FlushFileBuffers(h);
    CloseHandle(h);
    int32_t rc = -3;
    if (ok && wr == (DWORD)data_len && MoveFileExW(tmp, wp, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        rc = 0;
    } else {
        DeleteFileW(tmp);
    }
    free(wp);
    return rc;
}

uint32_t bb_key_mods(void) {
    uint32_t m = 0u;
    if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) m |= 1u;
    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) m |= 2u;
    if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0) m |= 4u;
    return m;
}

/* Disable pkg/ui's optional 48 MB ClearType 2048x2048x4 companion atlas unless the user
   explicitly opted in via BLOOD_UI_CLEARTYPE. Grayscale R8 subpixel atlas remains active. */
void bb_ui_prepare_env(void) {
    char buf[16];
    if (GetEnvironmentVariableA("BLOOD_UI_CLEARTYPE", buf, (DWORD)sizeof(buf)) == 0u) {
        SetEnvironmentVariableA("BLOOD_UI_CLEARTYPE", "0");
    }
}
