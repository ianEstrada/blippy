#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define ID_TRAY_EXIT 101
#define ID_TRAY_SETTINGS 102
#define ID_TRAY_EDITOR 103
#define ID_HOTKEY_SAVE   201
#define ID_HOTKEY_TOGGLE 202
#define ID_HOTKEY_EDITOR 203
#define ID_HOTKEY_FOLDER 204
#define NUM_HOTKEYS      4
#define WM_BLIPPY_TRAY (WM_APP + 1)
#define WM_BLIPPY_RELOAD (WM_APP + 2)
#define WM_BLIPPY_HOTKEY_SUSPEND (WM_APP + 5)
#define BLIPPY_HOST_CLASS L"BlippyHostWindow"
#define BLIPPY_TRAY_MUTEX L"Local\\Blippy.Main"
#define BLIPPY_REC_SAVE_EVENT L"Local\\Blippy.Rec.Save"
#define BLIPPY_REC_STOP_EVENT L"Local\\Blippy.Rec.Stop"

#ifndef MOD_NOREPEAT
#define MOD_NOREPEAT 0x4000
#endif

static HWND g_hwnd = NULL;
static HANDLE g_mutex = NULL;
static HWINEVENTHOOK g_hook = NULL;
static HINSTANCE g_hinst = NULL;
static ATOM g_class_atom = 0;
static NOTIFYICONDATAW g_nid;
static volatile LONG64 g_fg_epoch = 1;
static volatile LONG g_should_quit = 0;
static volatile LONG g_save_requested = 0;
static volatile LONG g_toggle_requested = 0;
static volatile LONG g_reload_requested = 0;
static volatile LONG g_ui_request = 0;
static uint32_t g_hk_mods[NUM_HOTKEYS] = { MOD_ALT, 0, 0, 0 };
static uint32_t g_hk_vk[NUM_HOTKEYS] = { 'Z', 0, 0, 0 };
static int g_hk_reg[NUM_HOTKEYS] = { 0, 0, 0, 0 };
static int g_tray_added = 0;
static int g_hotkey_suspended = 0;
static int32_t g_tray_lang = 1; // 0=es, 1=en, 2=pt (matches bb_user_lang_id)
static int32_t g_tray_state = 0; // 0=idle, 1=recording, 2=error
static HANDLE g_rec_save_ev = NULL;
static HANDLE g_rec_stop_ev = NULL;
static HANDLE g_rec_proc = NULL;
static HANDLE g_child_save_ev = NULL;
static HANDLE g_child_stop_ev = NULL;
static volatile LONG g_child_pending_flags = 0;

static void CALLBACK on_foreground_event(
    HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG idObject,
    LONG idChild, DWORD dwEventThread, DWORD dwmsEventTime) {
    (void)hook; (void)hwnd; (void)idObject; (void)idChild; (void)dwEventThread; (void)dwmsEventTime;
    if (event == EVENT_SYSTEM_FOREGROUND) {
        InterlockedIncrement64(&g_fg_epoch);
    }
}

static const wchar_t *tray_tip_for(int32_t lang, int32_t state) {
    if (lang == 0) {
        if (state == 1) return L"Blippy - Grabando";
        if (state == 2) return L"Blippy - Error";
        return L"Blippy - Inactivo";
    }
    if (lang == 2) {
        if (state == 1) return L"Blippy - Gravando";
        if (state == 2) return L"Blippy - Erro";
        return L"Blippy - Inativo";
    }
    if (state == 1) return L"Blippy - Recording";
    if (state == 2) return L"Blippy - Error";
    return L"Blippy - Idle";
}

static int apply_one_hotkey(HWND hwnd, int idx) {
    if (idx < 0 || idx >= NUM_HOTKEYS) return 0;
    if (!hwnd) return 0;
    int id = ID_HOTKEY_SAVE + idx;
    if (g_hk_reg[idx]) {
        UnregisterHotKey(hwnd, id);
        g_hk_reg[idx] = 0;
    }
    if (g_hk_vk[idx] == 0u || g_hotkey_suspended) return 1;
    g_hk_reg[idx] = RegisterHotKey(hwnd, id, g_hk_mods[idx] | MOD_NOREPEAT, g_hk_vk[idx]) ? 1 : 0;
    return g_hk_reg[idx] ? 1 : 0;
}

static LRESULT CALLBACK blippy_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_BLIPPY_TRAY:
        if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) {
            InterlockedOr(&g_ui_request, 1);
            PostMessageW(hwnd, WM_NULL, 0, 0);
        } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
            POINT pt;
            if (!GetCursorPos(&pt)) {
                return 0;
            }
            HMENU menu = CreatePopupMenu();
            if (menu) {
                const wchar_t *s_cfg  = (g_tray_lang == 0) ? L"Configuraci\x00F3n" : (g_tray_lang == 2) ? L"Configura\x00E7\x00F5es" : L"Settings";
                const wchar_t *s_edit = (g_tray_lang == 0) ? L"Abrir editor" : (g_tray_lang == 2) ? L"Abrir editor" : L"Open editor";
                const wchar_t *s_quit = (g_tray_lang == 0) ? L"Salir de Blippy" : (g_tray_lang == 2) ? L"Sair do Blippy" : L"Quit Blippy";
                AppendMenuW(menu, MF_STRING, ID_TRAY_SETTINGS, s_cfg);
                AppendMenuW(menu, MF_STRING, ID_TRAY_EDITOR, s_edit);
                AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
                AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, s_quit);
                SetForegroundWindow(hwnd);
                TrackPopupMenu(menu, TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, hwnd, NULL);
                PostMessageW(hwnd, WM_NULL, 0, 0);
                DestroyMenu(menu);
            }
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_TRAY_SETTINGS:
            InterlockedOr(&g_ui_request, 1);
            break;
        case ID_TRAY_EDITOR:
            InterlockedOr(&g_ui_request, 2);
            break;
        case ID_TRAY_EXIT:
            InterlockedExchange(&g_should_quit, 1);
            PostQuitMessage(0);
            break;
        default:
            break;
        }
        return 0;
    case WM_BLIPPY_RELOAD:
        InterlockedExchange(&g_reload_requested, 1);
        return 0;
    case WM_BLIPPY_HOTKEY_SUSPEND:
        if (wp != 0) {
            g_hotkey_suspended = 1;
            for (int i = 0; i < NUM_HOTKEYS; i++) {
                if (g_hk_reg[i]) {
                    UnregisterHotKey(hwnd, ID_HOTKEY_SAVE + i);
                    g_hk_reg[i] = 0;
                }
            }
        } else {
            g_hotkey_suspended = 0;
            for (int i = 0; i < NUM_HOTKEYS; i++) {
                apply_one_hotkey(hwnd, i);
            }
        }
        return 0;
    case WM_HOTKEY:
        if (wp == ID_HOTKEY_SAVE) {
            InterlockedExchange(&g_save_requested, 1);
        } else if (wp == ID_HOTKEY_TOGGLE) {
            InterlockedExchange(&g_toggle_requested, 1);
        } else if (wp == ID_HOTKEY_EDITOR) {
            InterlockedOr(&g_ui_request, 2);
        } else if (wp == ID_HOTKEY_FOLDER) {
            InterlockedOr(&g_ui_request, 4);
        }
        return 0;
    case WM_DESTROY:
        InterlockedExchange(&g_should_quit, 1);
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

int32_t win_init_tray(int32_t show_icon) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    InterlockedExchange(&g_should_quit, 0);
    InterlockedExchange(&g_save_requested, 0);
    InterlockedExchange(&g_toggle_requested, 0);
    InterlockedExchange(&g_reload_requested, 0);
    InterlockedExchange(&g_ui_request, 0);
    InterlockedExchange64(&g_fg_epoch, 1);
    g_tray_added = 0;
    for (int i = 0; i < NUM_HOTKEYS; i++) g_hk_reg[i] = 0;
    g_hotkey_suspended = 0;

    g_mutex = CreateMutexW(NULL, TRUE, BLIPPY_TRAY_MUTEX);
    if (!g_mutex) {
        return -4;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(g_mutex);
        g_mutex = NULL;
        return -1;
    }

    g_hinst = GetModuleHandleW(NULL);
    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = blippy_wndproc;
    wc.hInstance = g_hinst;
    wc.lpszClassName = BLIPPY_HOST_CLASS;
    g_class_atom = RegisterClassW(&wc);
    if (!g_class_atom && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        ReleaseMutex(g_mutex);
        CloseHandle(g_mutex);
        g_mutex = NULL;
        return -2;
    }

    g_hwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW, BLIPPY_HOST_CLASS, BLIPPY_HOST_CLASS,
        WS_OVERLAPPED, 0, 0, 0, 0, NULL, NULL, g_hinst, NULL);
    if (!g_hwnd) {
        if (g_class_atom) {
            UnregisterClassW(BLIPPY_HOST_CLASS, g_hinst);
            g_class_atom = 0;
        }
        ReleaseMutex(g_mutex);
        CloseHandle(g_mutex);
        g_mutex = NULL;
        return -2;
    }

    if (show_icon) {
        ZeroMemory(&g_nid, sizeof(g_nid));
        g_nid.cbSize = sizeof(g_nid);
        g_nid.hWnd = g_hwnd;
        g_nid.uID = 1;
        g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        g_nid.uCallbackMessage = WM_BLIPPY_TRAY;
        g_nid.hIcon = LoadIconW(g_hinst, MAKEINTRESOURCEW(1));
        if (!g_nid.hIcon) {
            g_nid.hIcon = LoadIconW(NULL, IDI_APPLICATION);
        }
        lstrcpynW(g_nid.szTip, tray_tip_for(g_tray_lang, g_tray_state), 128);
        g_tray_added = Shell_NotifyIconW(NIM_ADD, &g_nid) ? 1 : 0;
    }

    g_hook = SetWinEventHook(
        EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
        NULL, on_foreground_event, 0, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (!g_hook) {
        if (g_tray_added) {
            Shell_NotifyIconW(NIM_DELETE, &g_nid);
            g_tray_added = 0;
        }
        DestroyWindow(g_hwnd);
        g_hwnd = NULL;
        MSG msg;
        while (PeekMessageW(&msg, NULL, WM_QUIT, WM_QUIT, PM_REMOVE)) {}
        if (g_class_atom) {
            UnregisterClassW(BLIPPY_HOST_CLASS, g_hinst);
            g_class_atom = 0;
        }
        ReleaseMutex(g_mutex);
        CloseHandle(g_mutex);
        g_mutex = NULL;
        return -3;
    }
    for (int i = 0; i < NUM_HOTKEYS; i++) {
        apply_one_hotkey(g_hwnd, i);
    }
    return 0;
}

uint64_t win_fg_epoch(void) {
    return (uint64_t)InterlockedCompareExchange64(&g_fg_epoch, 0, 0);
}

int32_t win_should_quit(void) {
    return (int32_t)InterlockedCompareExchange(&g_should_quit, 0, 0);
}

int32_t win_take_save_request(void) {
    return (int32_t)InterlockedExchange(&g_save_requested, 0);
}

int32_t win_take_toggle_request(void) {
    return (int32_t)InterlockedExchange(&g_toggle_requested, 0);
}

int32_t win_take_reload_request(void) {
    return (int32_t)InterlockedExchange(&g_reload_requested, 0);
}

int32_t win_rebind_hotkey_id(int32_t idx, uint32_t mods, uint32_t vk) {
    if (idx < 0 || idx >= NUM_HOTKEYS) return 0;
    g_hk_mods[idx] = mods & (MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN);
    g_hk_vk[idx] = (vk <= 0xFEu) ? vk : 0u;
    if (!g_hwnd) return 0;
    return apply_one_hotkey(g_hwnd, idx);
}

int32_t win_rebind_hotkey(uint32_t mods, uint32_t vk) {
    return win_rebind_hotkey_id(0, mods, vk);
}

void win_set_tray_lang(int32_t lang_id) {
    if (lang_id < 0 || lang_id > 2) lang_id = 1;
    g_tray_lang = lang_id;
    if (!g_tray_added || !g_hwnd) return;
    g_nid.uFlags = NIF_TIP;
    lstrcpynW(g_nid.szTip, tray_tip_for(g_tray_lang, g_tray_state), 128);
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

void win_set_tray_status(int32_t state) {
    g_tray_state = state;
    if (!g_tray_added || !g_hwnd) return;
    g_nid.uFlags = NIF_TIP;
    lstrcpynW(g_nid.szTip, tray_tip_for(g_tray_lang, g_tray_state), 128);
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

void win_open_folder_utf8(const uint8_t *path_utf8, size_t len) {
    if (!path_utf8 || len == 0 || len >= 32760) return;
    int wn = MultiByteToWideChar(CP_UTF8, 0, (const char *)path_utf8, (int)len, NULL, 0);
    if (wn <= 0) return;
    wchar_t *wp = (wchar_t *)malloc(((size_t)wn + 1u) * sizeof(wchar_t));
    if (!wp) return;
    MultiByteToWideChar(CP_UTF8, 0, (const char *)path_utf8, (int)len, wp, wn);
    wp[wn] = L'\0';
    CreateDirectoryW(wp, NULL);
    ShellExecuteW(NULL, L"open", wp, NULL, NULL, SW_SHOWNORMAL);
    free(wp);
}

int32_t win_take_ui_request(void) {
    return (int32_t)InterlockedExchange(&g_ui_request, 0);
}

static int32_t spawn_self_with_arg(const wchar_t *arg, HANDLE *out_proc) {
    if (!arg) return -1;
    if (out_proc) *out_proc = NULL;

    size_t exe_cap = 1024u;
    wchar_t *exe = NULL;
    DWORD exe_len = 0;
    for (;;) {
        wchar_t *buf = (wchar_t *)realloc(exe, exe_cap * sizeof(wchar_t));
        if (!buf) {
            free(exe);
            return -2;
        }
        exe = buf;
        exe_len = GetModuleFileNameW(NULL, exe, (DWORD)exe_cap);
        if (exe_len == 0) {
            free(exe);
            return -2;
        }
        if ((size_t)exe_len < exe_cap) {
            break;
        }
        if (exe_cap >= 32768u) {
            free(exe);
            return -2;
        }
        exe_cap *= 2u;
    }

    size_t arg_len = wcslen(arg);
    size_t cmd_len = 1u + (size_t)exe_len + arg_len;
    wchar_t *cmd = (wchar_t *)malloc((cmd_len + 1u) * sizeof(wchar_t));
    if (!cmd) {
        free(exe);
        return -2;
    }
    cmd[0] = L'"';
    memcpy(cmd + 1u, exe, (size_t)exe_len * sizeof(wchar_t));
    memcpy(cmd + 1u + (size_t)exe_len, arg, (arg_len + 1u) * sizeof(wchar_t));

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));

    BOOL ok = CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    free(cmd);
    free(exe);
    if (!ok) {
        return -3;
    }
    CloseHandle(pi.hThread);
    if (out_proc) {
        *out_proc = pi.hProcess;
    } else {
        CloseHandle(pi.hProcess);
    }
    return 0;
}

static BOOL try_focus_own_window(const wchar_t *title) {
    HWND hw = FindWindowW(NULL, title);
    if (!hw) return FALSE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hw, &pid);
    if (pid == 0) return FALSE;
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) return FALSE;
    wchar_t other[MAX_PATH];
    DWORD olen = MAX_PATH;
    wchar_t self[MAX_PATH];
    DWORD slen = GetModuleFileNameW(NULL, self, MAX_PATH);
    BOOL match = FALSE;
    if (slen > 0 && slen < MAX_PATH && QueryFullProcessImageNameW(hp, 0, other, &olen)) {
        match = (lstrcmpiW(self, other) == 0);
    }
    CloseHandle(hp);
    if (!match) return FALSE;
    if (IsIconic(hw)) {
        ShowWindow(hw, SW_RESTORE);
    } else {
        ShowWindow(hw, SW_SHOW);
    }
    SetForegroundWindow(hw);
    return TRUE;
}

int32_t win_spawn_self(int32_t mode) {
    const wchar_t *arg = NULL;
    if (mode == 1) {
        if (try_focus_own_window(L"Blippy")) return 0;
        arg = L"\" --settings";
    } else if (mode == 2) {
        if (try_focus_own_window(L"Blippy Editor") ||
            try_focus_own_window(L"Editor de Blippy") ||
            try_focus_own_window(L"Editor do Blippy")) {
            return 0;
        }
        arg = L"\" --editor";
    } else {
        return -1;
    }
    return spawn_self_with_arg(arg, NULL);
}

int32_t win_rec_parent_init(void) {
    if (g_rec_save_ev && g_rec_stop_ev) return 0;
    if (!g_rec_save_ev) {
        g_rec_save_ev = CreateEventW(NULL, FALSE, FALSE, BLIPPY_REC_SAVE_EVENT);
    }
    if (!g_rec_stop_ev) {
        g_rec_stop_ev = CreateEventW(NULL, FALSE, FALSE, BLIPPY_REC_STOP_EVENT);
    }
    if (!g_rec_save_ev || !g_rec_stop_ev) {
        if (g_rec_save_ev) { CloseHandle(g_rec_save_ev); g_rec_save_ev = NULL; }
        if (g_rec_stop_ev) { CloseHandle(g_rec_stop_ev); g_rec_stop_ev = NULL; }
        return -1;
    }
    return 0;
}

int32_t win_rec_is_alive(void) {
    if (!g_rec_proc) return 0;
    return (WaitForSingleObject(g_rec_proc, 0) == WAIT_TIMEOUT) ? 1 : 0;
}

int32_t win_rec_spawn(void) {
    if (g_rec_proc) {
        if (WaitForSingleObject(g_rec_proc, 0) == WAIT_TIMEOUT) {
            return -1;
        }
        CloseHandle(g_rec_proc);
        g_rec_proc = NULL;
    }
    if (!g_rec_save_ev || !g_rec_stop_ev) {
        return -2;
    }
    ResetEvent(g_rec_save_ev);
    ResetEvent(g_rec_stop_ev);
    return spawn_self_with_arg(L"\" --record", &g_rec_proc);
}

void win_rec_signal_save(void) {
    if (g_rec_save_ev) SetEvent(g_rec_save_ev);
}

void win_rec_signal_stop(void) {
    if (g_rec_stop_ev) SetEvent(g_rec_stop_ev);
}

int32_t win_rec_wait_exit(uint32_t timeout_ms) {
    if (!g_rec_proc) return 1;
    DWORD wr = WaitForSingleObject(g_rec_proc, timeout_ms);
    if (wr == WAIT_TIMEOUT) {
        return 0;
    }
    CloseHandle(g_rec_proc);
    g_rec_proc = NULL;
    return 1;
}

void win_rec_parent_shutdown(void) {
    if (g_rec_proc) {
        win_rec_signal_stop();
        if (!win_rec_wait_exit(3000u)) {
            TerminateProcess(g_rec_proc, 1u);
            WaitForSingleObject(g_rec_proc, 1000u);
            CloseHandle(g_rec_proc);
            g_rec_proc = NULL;
        }
    }
    if (g_rec_save_ev) { CloseHandle(g_rec_save_ev); g_rec_save_ev = NULL; }
    if (g_rec_stop_ev) { CloseHandle(g_rec_stop_ev); g_rec_stop_ev = NULL; }
}

int32_t win_rec_child_init(void) {
    InterlockedExchange(&g_child_pending_flags, 0);
    if (g_child_save_ev && g_child_stop_ev) return 0;
    if (!g_child_save_ev) {
        g_child_save_ev = OpenEventW(SYNCHRONIZE, FALSE, BLIPPY_REC_SAVE_EVENT);
    }
    if (!g_child_stop_ev) {
        g_child_stop_ev = OpenEventW(SYNCHRONIZE, FALSE, BLIPPY_REC_STOP_EVENT);
    }
    if (!g_child_save_ev || !g_child_stop_ev) {
        if (g_child_save_ev) { CloseHandle(g_child_save_ev); g_child_save_ev = NULL; }
        if (g_child_stop_ev) { CloseHandle(g_child_stop_ev); g_child_stop_ev = NULL; }
        return -1;
    }
    return 0;
}

int32_t win_rec_child_poll(uint32_t *out_flags) {
    if (!out_flags) return -1;
    *out_flags = 0u;
    if (!g_child_save_ev || !g_child_stop_ev) return -1;
    uint32_t flags = (uint32_t)InterlockedExchange(&g_child_pending_flags, 0);
    if (WaitForSingleObject(g_child_save_ev, 0) == WAIT_OBJECT_0) flags |= 1u;
    if (WaitForSingleObject(g_child_stop_ev, 0) == WAIT_OBJECT_0) flags |= 2u;
    *out_flags = flags;
    return 0;
}

void win_rec_child_sleep_ms(uint32_t ms) {
    if (ms == 0u || !g_child_save_ev || !g_child_stop_ev) return;
    if (InterlockedCompareExchange(&g_child_pending_flags, 0, 0) != 0) return;
    HANDLE hs[2] = { g_child_save_ev, g_child_stop_ev };
    DWORD wr = WaitForMultipleObjects(2, hs, FALSE, ms);
    if (wr == WAIT_OBJECT_0) {
        InterlockedOr(&g_child_pending_flags, 1);
    } else if (wr == WAIT_OBJECT_0 + 1) {
        InterlockedOr(&g_child_pending_flags, 2);
    }
}

void win_rec_child_close(void) {
    if (g_child_save_ev) { CloseHandle(g_child_save_ev); g_child_save_ev = NULL; }
    if (g_child_stop_ev) { CloseHandle(g_child_stop_ev); g_child_stop_ev = NULL; }
    InterlockedExchange(&g_child_pending_flags, 0);
}

int32_t win_hotkey_ok(void) {
    return g_hk_reg[0] ? 1 : 0;
}

// Event-driven wait with timeout (ms): 0% CPU spin while waiting for game or tray menu.
void win_wait_events(uint32_t timeout_ms) {
    MSG msg;
    uint64_t ep0 = win_fg_epoch();
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            InterlockedExchange(&g_should_quit, 1);
            return;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (timeout_ms == 0 || win_should_quit() != 0 || win_fg_epoch() != ep0) {
        return;
    }
    MsgWaitForMultipleObjectsEx(0, NULL, timeout_ms, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            InterlockedExchange(&g_should_quit, 1);
            return;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

void win_trim_working_set(void) {
    SetProcessWorkingSetSizeEx(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1, 0);
}

// Queries foreground window & monitor rect + process basename (UTF-8).
// Returns 1 if valid foreground window found, 0 otherwise.
int32_t win_query_foreground(
    int64_t *wx, int64_t *wy, int64_t *ww, int64_t *wh,
    int64_t *mx, int64_t *my, int64_t *mw, int64_t *mh,
    uint8_t *name_buf, size_t name_cap, uint32_t *out_len) {
    if (!wx || !wy || !ww || !wh || !mx || !my || !mw || !mh || !name_buf || !out_len) {
        return 0;
    }
    *out_len = 0;
    if (name_cap == 0 || name_cap > (size_t)INT_MAX) {
        return 0;
    }
    HWND h = GetForegroundWindow();
    if (!h || !IsWindow(h) || IsIconic(h)) {
        return 0;
    }
    RECT wr;
    if (!GetWindowRect(h, &wr)) {
        return 0;
    }
    HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    ZeroMemory(&mi, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        return 0;
    }
    *wx = wr.left; *wy = wr.top; *ww = wr.right - wr.left; *wh = wr.bottom - wr.top;
    *mx = mi.rcMonitor.left; *my = mi.rcMonitor.top;
    *mw = mi.rcMonitor.right - mi.rcMonitor.left; *mh = mi.rcMonitor.bottom - mi.rcMonitor.top;

    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!pid) {
        return 0;
    }
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) {
        return 0;
    }
    wchar_t path[1024];
    DWORD sz = 1024;
    int32_t ok = 0;
    if (QueryFullProcessImageNameW(proc, 0, path, &sz) && sz > 0) {
        const wchar_t *base = path;
        for (DWORD i = 0; i < sz; i++) {
            if (path[i] == L'\\' || path[i] == L'/') base = path + i + 1;
        }
        int n = WideCharToMultiByte(CP_UTF8, 0, base, -1, (char *)name_buf, (int)name_cap, NULL, NULL);
        if (n > 1 && (size_t)n <= name_cap) {
            *out_len = (uint32_t)(n - 1);
            ok = 1;
        }
    }
    CloseHandle(proc);
    return ok;
}

uint32_t win_foreground_pid(void) {
    HWND h = GetForegroundWindow();
    if (!h || !IsWindow(h) || IsIconic(h)) return 0u;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    return (uint32_t)pid;
}

int32_t win_pid_is_alive(uint32_t pid) {
    if (pid == 0u) return 0;
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!hp) return 0;
    DWORD code = 0;
    int32_t alive = (GetExitCodeProcess(hp, &code) && code == STILL_ACTIVE) ? 1 : 0;
    CloseHandle(hp);
    return alive;
}

void win_shutdown_tray(void) {
    if (g_hook) {
        UnhookWinEvent(g_hook);
        g_hook = NULL;
    }
    if (g_tray_added) {
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        g_tray_added = 0;
    }
    if (g_hwnd) {
        for (int i = 0; i < NUM_HOTKEYS; i++) {
            if (g_hk_reg[i]) {
                UnregisterHotKey(g_hwnd, ID_HOTKEY_SAVE + i);
                g_hk_reg[i] = 0;
            }
        }
    }
    if (g_hwnd) {
        DestroyWindow(g_hwnd);
        g_hwnd = NULL;
    }
    if (g_class_atom && g_hinst) {
        UnregisterClassW(BLIPPY_HOST_CLASS, g_hinst);
        g_class_atom = 0;
    }
    // Drain WM_QUIT posted by WM_DESTROY so a subsequent win_init_tray starts clean.
    MSG msg;
    while (PeekMessageW(&msg, NULL, WM_QUIT, WM_QUIT, PM_REMOVE)) {}
    if (g_mutex) {
        ReleaseMutex(g_mutex);
        CloseHandle(g_mutex);
        g_mutex = NULL;
    }
}
