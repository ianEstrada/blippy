/* Linux system, tray, IPC, hotkeys, and recorder child lifecycle backend.
 *
 * Implements the platform_api.h "System, tray, IPC, hotkeys, and lifecycle"
 * contract in pure C11 with zero compile-time linkage against GUI, GPU, or
 * session libraries (links only with libc, libm, libpthread, libdl).
 * Optional runtime integrations (loaded via dlopen with RTLD_LAZY | RTLD_LOCAL):
 *   - libdbus-1.so.3 for StatusNotifierItem tray & desktop notifications
 *   - libxcb.so.1 for X11 global hotkeys & _NET_ACTIVE_WINDOW queries
 * Gracefully degrades to headless/no-op mode when X11/D-Bus/Wayland are absent.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "platform_api.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LINUX_NUM_HOTKEYS 4

/* Windows modifier bitmasks passed from Blood engine */
#define BB_MOD_ALT     0x0001u
#define BB_MOD_CONTROL 0x0002u
#define BB_MOD_SHIFT   0x0004u
#define BB_MOD_WIN     0x0008u

/* X11 modifier masks */
#define BB_XCB_SHIFT   (1u << 0)
#define BB_XCB_LOCK    (1u << 1)
#define BB_XCB_CONTROL (1u << 2)
#define BB_XCB_MOD1    (1u << 3) /* Alt */
#define BB_XCB_MOD2    (1u << 4) /* NumLock */
#define BB_XCB_MOD4    (1u << 6) /* Super/Win */

/* =========================================================================
 * Runtime-loaded optional D-Bus types (libdbus-1.so.3)
 * ========================================================================= */
typedef struct DBusConnection DBusConnection;
typedef struct DBusMessage DBusMessage;

typedef struct {
    const char *name;
    const char *message;
    unsigned int dummy1 : 1;
    unsigned int dummy2 : 1;
    unsigned int dummy3 : 1;
    unsigned int dummy4 : 1;
    unsigned int dummy5 : 1;
    void *padding1;
} BBDBusError;

#define BB_DBUS_BUS_SESSION 0
#define BB_DBUS_TYPE_STRING ((int)'s')
#define BB_DBUS_TYPE_INT32  ((int)'i')
#define BB_DBUS_TYPE_UINT32 ((int)'u')
#define BB_DBUS_TYPE_INVALID 0

typedef void (*pfn_dbus_error_init)(BBDBusError *);
typedef void (*pfn_dbus_error_free)(BBDBusError *);
typedef int  (*pfn_dbus_error_is_set)(const BBDBusError *);
typedef DBusConnection *(*pfn_dbus_bus_get)(int, BBDBusError *);
typedef int  (*pfn_dbus_bus_request_name)(DBusConnection *, const char *, unsigned int, BBDBusError *);
typedef DBusMessage *(*pfn_dbus_msg_new_call)(const char *, const char *, const char *, const char *);
typedef int  (*pfn_dbus_msg_append_args)(DBusMessage *, int, ...);
typedef int  (*pfn_dbus_conn_send)(DBusConnection *, DBusMessage *, uint32_t *);
typedef void (*pfn_dbus_conn_flush)(DBusConnection *);
typedef void (*pfn_dbus_msg_unref)(DBusMessage *);
typedef void (*pfn_dbus_conn_unref)(DBusConnection *);
typedef void (*pfn_dbus_conn_set_exit_on_disconnect)(DBusConnection *, int);

typedef struct {
    void *lib;
    DBusConnection *conn;
    int registered;
    char service_name[128];
    pfn_dbus_error_init error_init;
    pfn_dbus_error_free error_free;
    pfn_dbus_error_is_set error_is_set;
    pfn_dbus_bus_get bus_get;
    pfn_dbus_bus_request_name bus_request_name;
    pfn_dbus_msg_new_call msg_new_call;
    pfn_dbus_msg_append_args msg_append_args;
    pfn_dbus_conn_send conn_send;
    pfn_dbus_conn_flush conn_flush;
    pfn_dbus_msg_unref msg_unref;
    pfn_dbus_conn_unref conn_unref;
    pfn_dbus_conn_set_exit_on_disconnect set_exit_on_disconnect;
} BBDBusCtx;

/* =========================================================================
 * Runtime-loaded optional XCB types (libxcb.so.1)
 * ========================================================================= */
typedef struct xcb_connection_t xcb_connection_t;
typedef uint32_t xcb_window_t;
typedef uint32_t xcb_atom_t;
typedef uint32_t xcb_colormap_t;
typedef uint32_t xcb_visualid_t;
typedef uint8_t  xcb_keycode_t;

typedef struct {
    xcb_window_t root;
    xcb_colormap_t default_colormap;
    uint32_t white_pixel;
    uint32_t black_pixel;
    uint32_t current_input_masks;
    uint16_t width_in_pixels;
    uint16_t height_in_pixels;
    uint16_t width_in_millimeters;
    uint16_t height_in_millimeters;
    uint16_t min_installed_maps;
    uint16_t max_installed_maps;
    xcb_visualid_t root_visual;
    uint8_t backing_stores;
    uint8_t save_unders;
    uint8_t root_depth;
    uint8_t allowed_depths_len;
} bb_xcb_screen_t;

typedef struct {
    bb_xcb_screen_t *data;
    int rem;
    int index;
} bb_xcb_screen_iterator_t;

typedef struct {
    uint32_t sequence;
} bb_xcb_void_cookie_t;

typedef struct {
    uint32_t sequence;
} bb_xcb_intern_atom_cookie_t;

typedef struct {
    uint8_t response_type;
    uint8_t pad0;
    uint16_t sequence;
    uint32_t length;
    xcb_atom_t atom;
} bb_xcb_intern_atom_reply_t;

typedef struct {
    uint32_t sequence;
} bb_xcb_get_property_cookie_t;

typedef struct {
    uint8_t response_type;
    uint8_t format;
    uint16_t sequence;
    uint32_t length;
    xcb_atom_t type;
    uint32_t bytes_after;
    uint32_t value_len;
    uint8_t pad0[12];
} bb_xcb_get_property_reply_t;

typedef struct {
    uint32_t sequence;
} bb_xcb_get_geometry_cookie_t;

typedef struct {
    uint8_t response_type;
    uint8_t depth;
    uint16_t sequence;
    uint32_t length;
    xcb_window_t root;
    int16_t x;
    int16_t y;
    uint16_t width;
    uint16_t height;
    uint16_t border_width;
    uint8_t pad0[2];
} bb_xcb_get_geometry_reply_t;

typedef struct {
    uint8_t response_type;
    uint8_t detail;
    uint16_t sequence;
    uint32_t time;
    xcb_window_t root;
    xcb_window_t event;
    xcb_window_t child;
    int16_t root_x;
    int16_t root_y;
    int16_t event_x;
    int16_t event_y;
    uint16_t state;
    uint8_t same_screen;
    uint8_t pad0;
} bb_xcb_key_press_event_t;

typedef struct {
    uint8_t response_type;
    uint8_t pad0;
    uint16_t sequence;
    uint32_t pad[7];
    uint32_t full_sequence;
} bb_xcb_generic_event_t;

typedef xcb_connection_t *(*pfn_xcb_connect)(const char *, int *);
typedef void (*pfn_xcb_disconnect)(xcb_connection_t *);
typedef int (*pfn_xcb_connection_has_error)(xcb_connection_t *);
typedef const void *(*pfn_xcb_get_setup)(xcb_connection_t *);
typedef bb_xcb_screen_iterator_t (*pfn_xcb_setup_roots_iterator)(const void *);
typedef int (*pfn_xcb_get_file_descriptor)(xcb_connection_t *);
typedef bb_xcb_void_cookie_t (*pfn_xcb_grab_key)(xcb_connection_t *, uint8_t, xcb_window_t, uint16_t, xcb_keycode_t, uint8_t, uint8_t);
typedef bb_xcb_void_cookie_t (*pfn_xcb_ungrab_key)(xcb_connection_t *, xcb_keycode_t, xcb_window_t, uint16_t);
typedef int (*pfn_xcb_flush)(xcb_connection_t *);
typedef bb_xcb_generic_event_t *(*pfn_xcb_poll_for_event)(xcb_connection_t *);
typedef bb_xcb_intern_atom_cookie_t (*pfn_xcb_intern_atom)(xcb_connection_t *, uint8_t, uint16_t, const char *);
typedef bb_xcb_intern_atom_reply_t *(*pfn_xcb_intern_atom_reply)(xcb_connection_t *, bb_xcb_intern_atom_cookie_t, void **);
typedef bb_xcb_get_property_cookie_t (*pfn_xcb_get_property)(xcb_connection_t *, uint8_t, xcb_window_t, xcb_atom_t, xcb_atom_t, uint32_t, uint32_t);
typedef bb_xcb_get_property_reply_t *(*pfn_xcb_get_property_reply)(xcb_connection_t *, bb_xcb_get_property_cookie_t, void **);
typedef void *(*pfn_xcb_get_property_value)(const bb_xcb_get_property_reply_t *);
typedef int (*pfn_xcb_get_property_value_length)(const bb_xcb_get_property_reply_t *);
typedef bb_xcb_get_geometry_cookie_t (*pfn_xcb_get_geometry)(xcb_connection_t *, xcb_window_t);
typedef bb_xcb_get_geometry_reply_t *(*pfn_xcb_get_geometry_reply)(xcb_connection_t *, bb_xcb_get_geometry_cookie_t, void **);

typedef struct {
    void *lib;
    xcb_connection_t *conn;
    xcb_window_t root;
    uint16_t root_w;
    uint16_t root_h;
    xcb_atom_t atom_active_window;
    xcb_atom_t atom_wm_pid;
    int fd;
    pfn_xcb_connect connect;
    pfn_xcb_disconnect disconnect;
    pfn_xcb_connection_has_error has_error;
    pfn_xcb_get_setup get_setup;
    pfn_xcb_setup_roots_iterator setup_roots_iter;
    pfn_xcb_get_file_descriptor get_fd;
    pfn_xcb_grab_key grab_key;
    pfn_xcb_ungrab_key ungrab_key;
    pfn_xcb_flush flush;
    pfn_xcb_poll_for_event poll_for_event;
    pfn_xcb_intern_atom intern_atom;
    pfn_xcb_intern_atom_reply intern_atom_reply;
    pfn_xcb_get_property get_property;
    pfn_xcb_get_property_reply get_property_reply;
    pfn_xcb_get_property_value get_property_value;
    pfn_xcb_get_property_value_length get_property_value_length;
    pfn_xcb_get_geometry get_geometry;
    pfn_xcb_get_geometry_reply get_geometry_reply;
} BBXcbCtx;

/* =========================================================================
 * Module state
 * ========================================================================= */
static atomic_uint_fast64_t g_fg_epoch = 1;
static atomic_int g_should_quit = 0;
static atomic_int g_save_requested = 0;
static atomic_int g_toggle_requested = 0;
static atomic_int g_mic_toggle_requested = 0;
static atomic_int g_reload_requested = 0;
static atomic_int g_ui_request = 0;

static int g_lock_fd = -1;
static int g_ipc_fd = -1;
static char g_sock_path[PATH_MAX] = { 0 };
static char g_lock_path[PATH_MAX] = { 0 };

static uint32_t g_hk_mods[LINUX_NUM_HOTKEYS] = { BB_MOD_ALT, 0, 0, 0 };
static uint32_t g_hk_vk[LINUX_NUM_HOTKEYS]   = { 'Z', 0, 0, 0 };
static uint8_t  g_hk_keycode[LINUX_NUM_HOTKEYS] = { 0, 0, 0, 0 };
static int      g_hk_reg[LINUX_NUM_HOTKEYS]  = { 0, 0, 0, 0 };
static int      g_is_wayland = 0;

static int32_t  g_tray_lang = 1;
static int32_t  g_tray_state = 0;
static int32_t  g_tray_enabled = 1;
static int32_t  g_tray_mic = 0;
static uint32_t g_tray_secs = 60u;
static char     g_tray_hk[64] = "Alt+Z";
static char     g_tray_game[64] = { 0 };

static BBDBusCtx g_dbus;
static BBXcbCtx  g_xcb;

/* Recorder child process state (parent side) */
static pid_t g_rec_pid = -1;

/* Recorder child side signal pipe */
static int g_child_pipe[2] = { -1, -1 };
static volatile sig_atomic_t g_child_sig_flags = 0;

/* Monotonic session clock epoch */
static atomic_int_fast64_t g_session_t0_100ns = 0;

/* =========================================================================
 * Helpers
 * ========================================================================= */
static int sys_mkdir_p(const char *path, mode_t mode) {
    char tmp[PATH_MAX];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1u);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static int sys_runtime_dir(char *out, size_t cap) {
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    int n;
    if (xdg && xdg[0] != '\0') {
        n = snprintf(out, cap, "%s/blippy", xdg);
    } else {
        n = snprintf(out, cap, "/tmp/blippy-%lu", (unsigned long)getuid());
    }
    if (n <= 0 || (size_t)n >= cap) return -1;
    if (sys_mkdir_p(out, 0700) != 0) return -1;
    return 0;
}

static void sys_copy_utf8(const uint8_t *src, size_t len, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src || len == 0) return;
    size_t n = (len < cap - 1u) ? len : (cap - 1u);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* =========================================================================
 * Optional D-Bus StatusNotifierItem (runtime dlopen only)
 * ========================================================================= */
static void sys_dbus_close(void) {
    if (g_dbus.conn && g_dbus.conn_unref) {
        g_dbus.conn_unref(g_dbus.conn);
        g_dbus.conn = NULL;
    }
    if (g_dbus.lib) {
        dlclose(g_dbus.lib);
        g_dbus.lib = NULL;
    }
    memset(&g_dbus, 0, sizeof(g_dbus));
}

static void sys_dbus_init_tray(void) {
    const char *addr = getenv("DBUS_SESSION_BUS_ADDRESS");
    if (!addr || addr[0] == '\0') {
        return; /* Headless / no session bus: gracefully no-op */
    }
    void *lib = dlopen("libdbus-1.so.3", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) {
        return;
    }
    g_dbus.lib = lib;
    g_dbus.error_init = (pfn_dbus_error_init)dlsym(lib, "dbus_error_init");
    g_dbus.error_free = (pfn_dbus_error_free)dlsym(lib, "dbus_error_free");
    g_dbus.error_is_set = (pfn_dbus_error_is_set)dlsym(lib, "dbus_error_is_set");
    g_dbus.bus_get = (pfn_dbus_bus_get)dlsym(lib, "dbus_bus_get");
    g_dbus.bus_request_name = (pfn_dbus_bus_request_name)dlsym(lib, "dbus_bus_request_name");
    g_dbus.msg_new_call = (pfn_dbus_msg_new_call)dlsym(lib, "dbus_message_new_method_call");
    g_dbus.msg_append_args = (pfn_dbus_msg_append_args)dlsym(lib, "dbus_message_append_args");
    g_dbus.conn_send = (pfn_dbus_conn_send)dlsym(lib, "dbus_connection_send");
    g_dbus.conn_flush = (pfn_dbus_conn_flush)dlsym(lib, "dbus_connection_flush");
    g_dbus.msg_unref = (pfn_dbus_msg_unref)dlsym(lib, "dbus_message_unref");
    g_dbus.conn_unref = (pfn_dbus_conn_unref)dlsym(lib, "dbus_connection_unref");
    g_dbus.set_exit_on_disconnect = (pfn_dbus_conn_set_exit_on_disconnect)dlsym(lib, "dbus_connection_set_exit_on_disconnect");

    if (!g_dbus.error_init || !g_dbus.error_free || !g_dbus.error_is_set ||
        !g_dbus.bus_get || !g_dbus.bus_request_name || !g_dbus.msg_new_call ||
        !g_dbus.msg_append_args || !g_dbus.conn_send || !g_dbus.conn_flush ||
        !g_dbus.msg_unref || !g_dbus.conn_unref) {
        sys_dbus_close();
        return;
    }

    BBDBusError err;
    memset(&err, 0, sizeof(err));
    g_dbus.error_init(&err);
    g_dbus.conn = g_dbus.bus_get(BB_DBUS_BUS_SESSION, &err);
    if (g_dbus.error_is_set(&err) || !g_dbus.conn) {
        g_dbus.error_free(&err);
        sys_dbus_close();
        return;
    }
    if (g_dbus.set_exit_on_disconnect) {
        g_dbus.set_exit_on_disconnect(g_dbus.conn, 0);
    }

    snprintf(g_dbus.service_name, sizeof(g_dbus.service_name),
             "org.kde.StatusNotifierItem-%lu-1", (unsigned long)getpid());
    (void)g_dbus.bus_request_name(g_dbus.conn, g_dbus.service_name, 0u, &err);
    if (g_dbus.error_is_set(&err)) {
        g_dbus.error_free(&err);
        return;
    }

    DBusMessage *msg = g_dbus.msg_new_call(
        "org.kde.StatusNotifierWatcher",
        "/StatusNotifierWatcher",
        "org.kde.StatusNotifierWatcher",
        "RegisterStatusNotifierItem");
    if (msg) {
        const char *svc = g_dbus.service_name;
        if (g_dbus.msg_append_args(msg, BB_DBUS_TYPE_STRING, &svc, BB_DBUS_TYPE_INVALID)) {
            uint32_t serial = 0;
            g_dbus.conn_send(g_dbus.conn, msg, &serial);
            g_dbus.conn_flush(g_dbus.conn);
            g_dbus.registered = 1;
        }
        g_dbus.msg_unref(msg);
    }
}

/* =========================================================================
 * Optional XCB global hotkeys & foreground query (runtime dlopen only)
 * ========================================================================= */
static void sys_xcb_close(void) {
    if (g_xcb.conn && g_xcb.disconnect) {
        g_xcb.disconnect(g_xcb.conn);
        g_xcb.conn = NULL;
    }
    if (g_xcb.lib) {
        dlclose(g_xcb.lib);
        g_xcb.lib = NULL;
    }
    memset(&g_xcb, 0, sizeof(g_xcb));
    g_xcb.fd = -1;
}

static xcb_atom_t sys_xcb_intern(const char *name) {
    if (!g_xcb.conn || !g_xcb.intern_atom || !g_xcb.intern_atom_reply) return 0;
    bb_xcb_intern_atom_cookie_t ck = g_xcb.intern_atom(g_xcb.conn, 0, (uint16_t)strlen(name), name);
    bb_xcb_intern_atom_reply_t *rep = g_xcb.intern_atom_reply(g_xcb.conn, ck, NULL);
    if (!rep) return 0;
    xcb_atom_t a = rep->atom;
    free(rep);
    return a;
}

static int sys_xcb_ensure(void) {
    if (g_xcb.conn) return 0;
    const char *disp = getenv("DISPLAY");
    if (!disp || disp[0] == '\0') {
        return -1;
    }
    void *lib = dlopen("libxcb.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) {
        return -1;
    }
    g_xcb.lib = lib;
    g_xcb.fd = -1;
    g_xcb.connect = (pfn_xcb_connect)dlsym(lib, "xcb_connect");
    g_xcb.disconnect = (pfn_xcb_disconnect)dlsym(lib, "xcb_disconnect");
    g_xcb.has_error = (pfn_xcb_connection_has_error)dlsym(lib, "xcb_connection_has_error");
    g_xcb.get_setup = (pfn_xcb_get_setup)dlsym(lib, "xcb_get_setup");
    g_xcb.setup_roots_iter = (pfn_xcb_setup_roots_iterator)dlsym(lib, "xcb_setup_roots_iterator");
    g_xcb.get_fd = (pfn_xcb_get_file_descriptor)dlsym(lib, "xcb_get_file_descriptor");
    g_xcb.grab_key = (pfn_xcb_grab_key)dlsym(lib, "xcb_grab_key");
    g_xcb.ungrab_key = (pfn_xcb_ungrab_key)dlsym(lib, "xcb_ungrab_key");
    g_xcb.flush = (pfn_xcb_flush)dlsym(lib, "xcb_flush");
    g_xcb.poll_for_event = (pfn_xcb_poll_for_event)dlsym(lib, "xcb_poll_for_event");
    g_xcb.intern_atom = (pfn_xcb_intern_atom)dlsym(lib, "xcb_intern_atom");
    g_xcb.intern_atom_reply = (pfn_xcb_intern_atom_reply)dlsym(lib, "xcb_intern_atom_reply");
    g_xcb.get_property = (pfn_xcb_get_property)dlsym(lib, "xcb_get_property");
    g_xcb.get_property_reply = (pfn_xcb_get_property_reply)dlsym(lib, "xcb_get_property_reply");
    g_xcb.get_property_value = (pfn_xcb_get_property_value)dlsym(lib, "xcb_get_property_value");
    g_xcb.get_property_value_length = (pfn_xcb_get_property_value_length)dlsym(lib, "xcb_get_property_value_length");
    g_xcb.get_geometry = (pfn_xcb_get_geometry)dlsym(lib, "xcb_get_geometry");
    g_xcb.get_geometry_reply = (pfn_xcb_get_geometry_reply)dlsym(lib, "xcb_get_geometry_reply");

    if (!g_xcb.connect || !g_xcb.disconnect || !g_xcb.has_error ||
        !g_xcb.get_setup || !g_xcb.setup_roots_iter || !g_xcb.get_fd ||
        !g_xcb.grab_key || !g_xcb.ungrab_key || !g_xcb.flush || !g_xcb.poll_for_event) {
        sys_xcb_close();
        return -1;
    }

    int screenp = 0;
    g_xcb.conn = g_xcb.connect(NULL, &screenp);
    if (!g_xcb.conn || g_xcb.has_error(g_xcb.conn)) {
        sys_xcb_close();
        return -1;
    }
    const void *setup = g_xcb.get_setup(g_xcb.conn);
    bb_xcb_screen_iterator_t it = g_xcb.setup_roots_iter(setup);
    if (!it.data) {
        sys_xcb_close();
        return -1;
    }
    g_xcb.root = it.data->root;
    g_xcb.root_w = it.data->width_in_pixels;
    g_xcb.root_h = it.data->height_in_pixels;
    g_xcb.fd = g_xcb.get_fd(g_xcb.conn);
    g_xcb.atom_active_window = sys_xcb_intern("_NET_ACTIVE_WINDOW");
    g_xcb.atom_wm_pid = sys_xcb_intern("_NET_WM_PID");
    return 0;
}

static uint16_t sys_mods_to_xcb(uint32_t mods) {
    uint16_t xm = 0;
    if (mods & BB_MOD_SHIFT)   xm |= BB_XCB_SHIFT;
    if (mods & BB_MOD_CONTROL) xm |= BB_XCB_CONTROL;
    if (mods & BB_MOD_ALT)     xm |= BB_XCB_MOD1;
    if (mods & BB_MOD_WIN)     xm |= BB_XCB_MOD4;
    return xm;
}

/* Best-effort US evdev+8 keycode mapping for common Windows VK codes. */
static uint8_t sys_vk_to_x11_keycode(uint32_t vk) {
    switch (vk) {
    case 'A': return 38; case 'B': return 56; case 'C': return 54; case 'D': return 40;
    case 'E': return 26; case 'F': return 41; case 'G': return 42; case 'H': return 43;
    case 'I': return 31; case 'J': return 44; case 'K': return 45; case 'L': return 46;
    case 'M': return 58; case 'N': return 57; case 'O': return 32; case 'P': return 33;
    case 'Q': return 24; case 'R': return 27; case 'S': return 39; case 'T': return 28;
    case 'U': return 30; case 'V': return 55; case 'W': return 25; case 'X': return 53;
    case 'Y': return 29; case 'Z': return 52;
    case '0': return 19; case '1': return 10; case '2': return 11; case '3': return 12;
    case '4': return 13; case '5': return 14; case '6': return 15; case '7': return 16;
    case '8': return 17; case '9': return 18;
    case 0x70: return 67; /* F1 */  case 0x71: return 68; /* F2 */
    case 0x72: return 69; /* F3 */  case 0x73: return 70; /* F4 */
    case 0x74: return 71; /* F5 */  case 0x75: return 72; /* F6 */
    case 0x76: return 73; /* F7 */  case 0x77: return 74; /* F8 */
    case 0x78: return 75; /* F9 */  case 0x79: return 76; /* F10 */
    case 0x7A: return 95; /* F11 */ case 0x7B: return 96; /* F12 */
    case 0x20: return 65; /* Space */
    case 0x0D: return 36; /* Enter */
    case 0x1B: return 9;  /* Escape */
    default: return 0;
    }
}

static int sys_apply_hotkey(int idx) {
    if (idx < 0 || idx >= LINUX_NUM_HOTKEYS) return 0;
    if (g_hk_reg[idx] && g_xcb.conn && g_hk_keycode[idx] != 0) {
        uint16_t xm = sys_mods_to_xcb(g_hk_mods[idx]);
        g_xcb.ungrab_key(g_xcb.conn, g_hk_keycode[idx], g_xcb.root, xm);
        g_xcb.ungrab_key(g_xcb.conn, g_hk_keycode[idx], g_xcb.root, (uint16_t)(xm | BB_XCB_MOD2));
        g_xcb.ungrab_key(g_xcb.conn, g_hk_keycode[idx], g_xcb.root, (uint16_t)(xm | BB_XCB_LOCK));
        g_xcb.ungrab_key(g_xcb.conn, g_hk_keycode[idx], g_xcb.root, (uint16_t)(xm | BB_XCB_MOD2 | BB_XCB_LOCK));
        g_xcb.flush(g_xcb.conn);
    }
    g_hk_reg[idx] = 0;
    g_hk_keycode[idx] = 0;

    if (g_hk_vk[idx] == 0u) return 1;
    if (g_is_wayland && !getenv("DISPLAY")) {
        /* Wayland portal readiness hook: org.freedesktop.portal.GlobalShortcuts
         * requires interactive compositor consent and is negotiated separately. */
        return 0;
    }
    if (sys_xcb_ensure() != 0) return 0;
    uint8_t kc = sys_vk_to_x11_keycode(g_hk_vk[idx]);
    if (kc == 0) return 0;
    uint16_t xm = sys_mods_to_xcb(g_hk_mods[idx]);
    g_xcb.grab_key(g_xcb.conn, 0, g_xcb.root, xm, kc, 1 /* Async */, 1 /* Async */);
    g_xcb.grab_key(g_xcb.conn, 0, g_xcb.root, (uint16_t)(xm | BB_XCB_MOD2), kc, 1, 1);
    g_xcb.grab_key(g_xcb.conn, 0, g_xcb.root, (uint16_t)(xm | BB_XCB_LOCK), kc, 1, 1);
    g_xcb.grab_key(g_xcb.conn, 0, g_xcb.root, (uint16_t)(xm | BB_XCB_MOD2 | BB_XCB_LOCK), kc, 1, 1);
    g_xcb.flush(g_xcb.conn);
    g_hk_keycode[idx] = kc;
    g_hk_reg[idx] = 1;
    return 1;
}

static void sys_poll_xcb_events(void) {
    if (!g_xcb.conn || !g_xcb.poll_for_event) return;
    bb_xcb_generic_event_t *ev;
    while ((ev = g_xcb.poll_for_event(g_xcb.conn)) != NULL) {
        uint8_t type = (uint8_t)(ev->response_type & 0x7Fu);
        if (type == 2 /* XCB_KEY_PRESS */) {
            bb_xcb_key_press_event_t *kp = (bb_xcb_key_press_event_t *)ev;
            uint16_t st = (uint16_t)(kp->state & ~(BB_XCB_MOD2 | BB_XCB_LOCK));
            for (int i = 0; i < LINUX_NUM_HOTKEYS; i++) {
                if (g_hk_reg[i] && kp->detail == g_hk_keycode[i] &&
                    st == sys_mods_to_xcb(g_hk_mods[i])) {
                    if (i == 0) atomic_store(&g_save_requested, 1);
                    else if (i == 1) atomic_store(&g_toggle_requested, 1);
                    else if (i == 2) atomic_fetch_or(&g_ui_request, 2);
                    else if (i == 3) atomic_fetch_or(&g_ui_request, 4);
                }
            }
        }
        free(ev);
    }
}

/* =========================================================================
 * IPC command dispatch (Unix domain socket)
 * ========================================================================= */
static void sys_handle_ipc_cmd(const char *cmd) {
    if (!cmd || cmd[0] == '\0') return;
    if (strcmp(cmd, "save") == 0) {
        atomic_store(&g_save_requested, 1);
    } else if (strcmp(cmd, "toggle") == 0) {
        atomic_store(&g_toggle_requested, 1);
    } else if (strcmp(cmd, "mic") == 0) {
        atomic_store(&g_mic_toggle_requested, 1);
    } else if (strcmp(cmd, "reload") == 0) {
        atomic_store(&g_reload_requested, 1);
    } else if (strcmp(cmd, "settings") == 0) {
        atomic_fetch_or(&g_ui_request, 1);
    } else if (strcmp(cmd, "editor") == 0) {
        atomic_fetch_or(&g_ui_request, 2);
    } else if (strcmp(cmd, "folder") == 0) {
        atomic_fetch_or(&g_ui_request, 4);
    } else if (strcmp(cmd, "quit") == 0) {
        atomic_store(&g_should_quit, 1);
    }
}

static void sys_poll_ipc(void) {
    if (g_ipc_fd < 0) return;
    for (;;) {
        int cfd = accept(g_ipc_fd, NULL, NULL);
        if (cfd < 0) break;
        char buf[128];
        ssize_t n = read(cfd, buf, sizeof(buf) - 1u);
        close(cfd);
        if (n > 0) {
            buf[n] = '\0';
            while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
                             buf[n - 1] == ' '  || buf[n - 1] == '\t')) {
                buf[--n] = '\0';
            }
            sys_handle_ipc_cmd(buf);
        }
    }
}

static int sys_ipc_init(void) {
    char rt[PATH_MAX];
    if (sys_runtime_dir(rt, sizeof(rt)) != 0) return -1;

    snprintf(g_lock_path, sizeof(g_lock_path), "%s/tray.lock", rt);
    snprintf(g_sock_path, sizeof(g_sock_path), "%s/tray.sock", rt);

    int lfd = open(g_lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lfd < 0) return -1;
    if (flock(lfd, LOCK_EX | LOCK_NB) != 0) {
        close(lfd);
        return -2; /* Another tray instance already owns the lock */
    }
    g_lock_fd = lfd;

    unlink(g_sock_path);
    int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (sfd < 0) {
        return 0; /* Lock acquired; IPC socket best-effort */
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(g_sock_path) >= sizeof(addr.sun_path)) {
        close(sfd);
        return 0;
    }
    strcpy(addr.sun_path, g_sock_path);
    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(sfd, 8) != 0) {
        close(sfd);
        return 0;
    }
    g_ipc_fd = sfd;
    return 0;
}

/* =========================================================================
 * Public API: Tray, IPC, Hotkeys, Windowing & Lifecycle
 * ========================================================================= */
int32_t win_init_tray(int32_t show_icon) {
    const char *stype = getenv("XDG_SESSION_TYPE");
    if ((stype && strcmp(stype, "wayland") == 0) || getenv("WAYLAND_DISPLAY") != NULL) {
        g_is_wayland = 1;
    }

    int rc = sys_ipc_init();
    if (rc == -2) {
        return -1; /* Already running */
    }

    atomic_store(&g_should_quit, 0);
    atomic_store(&g_save_requested, 0);
    atomic_store(&g_toggle_requested, 0);
    atomic_store(&g_mic_toggle_requested, 0);
    atomic_store(&g_reload_requested, 0);
    atomic_store(&g_ui_request, 0);

    if (show_icon) {
        sys_dbus_init_tray();
    }
    (void)sys_apply_hotkey(0);
    return 0;
}

uint64_t win_fg_epoch(void) {
    return (uint64_t)atomic_load(&g_fg_epoch);
}

int32_t win_should_quit(void) {
    return (int32_t)atomic_load(&g_should_quit);
}

int32_t win_take_save_request(void) {
    return (int32_t)atomic_exchange(&g_save_requested, 0);
}

int32_t win_take_toggle_request(void) {
    return (int32_t)atomic_exchange(&g_toggle_requested, 0);
}

int32_t win_take_mic_toggle_request(void) {
    return (int32_t)atomic_exchange(&g_mic_toggle_requested, 0);
}

int32_t win_take_reload_request(void) {
    return (int32_t)atomic_exchange(&g_reload_requested, 0);
}

int32_t win_rebind_hotkey_id(int32_t idx, uint32_t mods, uint32_t vk) {
    if (idx < 0 || idx >= LINUX_NUM_HOTKEYS) return 0;
    g_hk_mods[idx] = mods;
    g_hk_vk[idx] = vk;
    return sys_apply_hotkey(idx) ? 1 : 0;
}

int32_t win_take_ui_request(void) {
    return (int32_t)atomic_exchange(&g_ui_request, 0);
}

int32_t win_spawn_self(int32_t mode) {
    const char *flag = NULL;
    if (mode == 0) flag = "--settings";
    else if (mode == 1) flag = "--editor";
    else if (mode == 2) flag = "--record";
    else return -1;

    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1u);
    if (n <= 0) return -2;
    exe[n] = '\0';

    pid_t pid = fork();
    if (pid < 0) return -3;
    if (pid == 0) {
        setsid();
        char *argv[3] = { exe, (char *)flag, NULL };
        execv(exe, argv);
        _exit(127);
    }
    return 0;
}

int32_t win_hotkey_ok(void) {
    return g_hk_reg[0] ? 1 : 0;
}

void win_set_tray_lang(int32_t lang_id) {
    if (lang_id < 0 || lang_id > 2) lang_id = 1;
    g_tray_lang = lang_id;
}

void win_set_tray_status(int32_t state) {
    g_tray_state = state;
}

void win_set_tray_info(int32_t enabled, int32_t mic_enabled, uint32_t secs,
                       const uint8_t *hk_utf8, size_t hk_len,
                       const uint8_t *game_utf8, size_t game_len) {
    g_tray_enabled = enabled ? 1 : 0;
    g_tray_mic = mic_enabled ? 1 : 0;
    g_tray_secs = (secs == 0u) ? 60u : secs;
    sys_copy_utf8(hk_utf8, hk_len, g_tray_hk, sizeof(g_tray_hk));
    sys_copy_utf8(game_utf8, game_len, g_tray_game, sizeof(g_tray_game));
}

void win_tray_balloon(const uint8_t *title_utf8, size_t title_len,
                      const uint8_t *text_utf8, size_t text_len, int32_t warn) {
    (void)warn;
    if (!g_dbus.conn || !g_dbus.msg_new_call || !g_dbus.msg_append_args ||
        !g_dbus.conn_send || !g_dbus.conn_flush || !g_dbus.msg_unref) {
        return;
    }
    char title[128], body[256];
    sys_copy_utf8(title_utf8, title_len, title, sizeof(title));
    sys_copy_utf8(text_utf8, text_len, body, sizeof(body));
    DBusMessage *msg = g_dbus.msg_new_call(
        "org.freedesktop.Notifications",
        "/org/freedesktop/Notifications",
        "org.freedesktop.Notifications",
        "Notify");
    if (msg) {
        const char *app = "Blippy";
        const char *icon = "camera-video";
        const char *t = title;
        const char *b = body;
        uint32_t replaces = 0;
        int32_t timeout_ms = 3500;
        if (g_dbus.msg_append_args(
                msg,
                BB_DBUS_TYPE_STRING, &app,
                BB_DBUS_TYPE_UINT32, &replaces,
                BB_DBUS_TYPE_STRING, &icon,
                BB_DBUS_TYPE_STRING, &t,
                BB_DBUS_TYPE_STRING, &b,
                BB_DBUS_TYPE_INVALID)) {
            (void)timeout_ms;
            uint32_t serial = 0;
            g_dbus.conn_send(g_dbus.conn, msg, &serial);
            g_dbus.conn_flush(g_dbus.conn);
        }
        g_dbus.msg_unref(msg);
    }
}

void win_open_folder_utf8(const uint8_t *path_utf8, size_t path_len) {
    if (!path_utf8 || path_len == 0) return;
    char path[PATH_MAX];
    sys_copy_utf8(path_utf8, path_len, path, sizeof(path));
    if (path[0] == '\0') return;
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        char *argv[3] = { (char *)"xdg-open", path, NULL };
        execvp("xdg-open", argv);
        _exit(127);
    }
}

void win_wait_events(uint32_t timeout_ms) {
    sys_poll_ipc();
    sys_poll_xcb_events();
    if (timeout_ms == 0 || win_should_quit() != 0) {
        return;
    }

    struct pollfd pfds[2];
    nfds_t nfds = 0;
    if (g_ipc_fd >= 0) {
        pfds[nfds].fd = g_ipc_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    if (g_xcb.conn && g_xcb.fd >= 0) {
        pfds[nfds].fd = g_xcb.fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }

    if (nfds == 0) {
        struct timespec ts;
        ts.tv_sec = (time_t)(timeout_ms / 1000u);
        ts.tv_nsec = (long)((timeout_ms % 1000u) * 1000000u);
        nanosleep(&ts, NULL);
        return;
    }

    int t = (timeout_ms > (uint32_t)INT_MAX) ? INT_MAX : (int)timeout_ms;
    (void)poll(pfds, nfds, t);
    sys_poll_ipc();
    sys_poll_xcb_events();
}

void win_trim_working_set(void) {
    /* Linux glibc returns freed heap pages automatically via madvise; no-op. */
}

void win_set_process_bg_eco(void) {
    (void)setpriority(PRIO_PROCESS, 0, 10);
}

void win_set_process_normal(void) {
    (void)setpriority(PRIO_PROCESS, 0, 0);
}

int32_t win_set_current_thread_bg_eco(void) {
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    (void)pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);
#ifdef PRIO_PROCESS
    (void)setpriority(PRIO_PROCESS, 0, 10);
#endif
    return 1;
}

static uint32_t sys_xcb_get_active_pid(void) {
    if (!g_xcb.conn || !g_xcb.atom_active_window || !g_xcb.atom_wm_pid ||
        !g_xcb.get_property || !g_xcb.get_property_reply ||
        !g_xcb.get_property_value || !g_xcb.get_property_value_length) {
        return 0u;
    }
    bb_xcb_get_property_cookie_t ck1 = g_xcb.get_property(
        g_xcb.conn, 0, g_xcb.root, g_xcb.atom_active_window, 33 /* WINDOW */, 0, 1);
    bb_xcb_get_property_reply_t *r1 = g_xcb.get_property_reply(g_xcb.conn, ck1, NULL);
    if (!r1) return 0u;
    xcb_window_t win = 0;
    if (g_xcb.get_property_value_length(r1) >= 4) {
        memcpy(&win, g_xcb.get_property_value(r1), 4);
    }
    free(r1);
    if (win == 0) return 0u;

    bb_xcb_get_property_cookie_t ck2 = g_xcb.get_property(
        g_xcb.conn, 0, win, g_xcb.atom_wm_pid, 6 /* CARDINAL */, 0, 1);
    bb_xcb_get_property_reply_t *r2 = g_xcb.get_property_reply(g_xcb.conn, ck2, NULL);
    if (!r2) return 0u;
    uint32_t pid = 0;
    if (g_xcb.get_property_value_length(r2) >= 4) {
        memcpy(&pid, g_xcb.get_property_value(r2), 4);
    }
    free(r2);
    return pid;
}

static int sys_read_proc_comm(uint32_t pid, uint8_t *buf, size_t cap, uint32_t *out_len) {
    char p[64];
    snprintf(p, sizeof(p), "/proc/%u/comm", pid);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, cap - 1u);
    close(fd);
    if (n <= 0) return 0;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) n--;
    buf[n] = '\0';
    *out_len = (uint32_t)n;
    return 1;
}

int32_t win_query_foreground(int64_t *wx, int64_t *wy, int64_t *ww, int64_t *wh,
                             int64_t *mx, int64_t *my, int64_t *mw, int64_t *mh,
                             uint8_t *name_buf, size_t name_cap, uint32_t *out_len) {
    if (!wx || !wy || !ww || !wh || !mx || !my || !mw || !mh || !name_buf || !out_len) {
        return 0;
    }
    *out_len = 0;
    if (name_cap < 2) return 0;
    if (sys_xcb_ensure() != 0) return 0;

    uint32_t pid = sys_xcb_get_active_pid();
    if (pid == 0u) return 0;

    *mx = 0; *my = 0;
    *mw = (int64_t)(g_xcb.root_w ? g_xcb.root_w : 1920);
    *mh = (int64_t)(g_xcb.root_h ? g_xcb.root_h : 1080);
    *wx = *mx; *wy = *my; *ww = *mw; *wh = *mh;

    return sys_read_proc_comm(pid, name_buf, name_cap, out_len);
}

uint32_t win_foreground_pid(void) {
    if (sys_xcb_ensure() != 0) return 0u;
    return sys_xcb_get_active_pid();
}

int32_t win_pid_is_alive(uint32_t pid) {
    if (pid == 0u) return 0;
    if (kill((pid_t)pid, 0) == 0) return 1;
    return (errno == EPERM) ? 1 : 0;
}

void win_shutdown_tray(void) {
    for (int i = 0; i < LINUX_NUM_HOTKEYS; i++) {
        if (g_hk_reg[i] && g_xcb.conn && g_hk_keycode[i] != 0) {
            uint16_t xm = sys_mods_to_xcb(g_hk_mods[i]);
            g_xcb.ungrab_key(g_xcb.conn, g_hk_keycode[i], g_xcb.root, xm);
            g_xcb.ungrab_key(g_xcb.conn, g_hk_keycode[i], g_xcb.root, (uint16_t)(xm | BB_XCB_MOD2));
            g_xcb.ungrab_key(g_xcb.conn, g_hk_keycode[i], g_xcb.root, (uint16_t)(xm | BB_XCB_LOCK));
            g_xcb.ungrab_key(g_xcb.conn, g_hk_keycode[i], g_xcb.root, (uint16_t)(xm | BB_XCB_MOD2 | BB_XCB_LOCK));
        }
        g_hk_reg[i] = 0;
        g_hk_keycode[i] = 0;
    }
    sys_xcb_close();
    sys_dbus_close();
    if (g_ipc_fd >= 0) {
        close(g_ipc_fd);
        g_ipc_fd = -1;
    }
    if (g_sock_path[0] != '\0') {
        unlink(g_sock_path);
        g_sock_path[0] = '\0';
    }
    if (g_lock_fd >= 0) {
        flock(g_lock_fd, LOCK_UN);
        close(g_lock_fd);
        g_lock_fd = -1;
    }
}

/* =========================================================================
 * Recorder child process lifecycle (fork + execv + POSIX signals/pipes)
 * ========================================================================= */
int32_t win_rec_parent_init(void) {
    g_rec_pid = -1;
    return 0;
}

int32_t win_rec_spawn(void) {
    if (win_rec_is_alive()) return 0;
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1u);
    if (n <= 0) return -1;
    exe[n] = '\0';

    pid_t pid = fork();
    if (pid < 0) return -2;
    if (pid == 0) {
        char *argv[3] = { exe, (char *)"--record", NULL };
        execv(exe, argv);
        _exit(127);
    }
    g_rec_pid = pid;
    return 0;
}

int32_t win_rec_is_alive(void) {
    if (g_rec_pid <= 0) return 0;
    int status = 0;
    pid_t r = waitpid(g_rec_pid, &status, WNOHANG);
    if (r == 0) return 1;
    g_rec_pid = -1;
    return 0;
}

void win_rec_signal_save(void) {
    if (g_rec_pid > 0) {
        (void)kill(g_rec_pid, SIGUSR1);
    }
}

void win_rec_signal_stop(void) {
    if (g_rec_pid > 0) {
        (void)kill(g_rec_pid, SIGTERM);
    }
}

int32_t win_rec_wait_exit(uint32_t timeout_ms) {
    if (g_rec_pid <= 0) return 1;
    int64_t deadline = win_now_100ns() + (int64_t)timeout_ms * 10000LL;
    for (;;) {
        int status = 0;
        pid_t r = waitpid(g_rec_pid, &status, WNOHANG);
        if (r != 0) {
            g_rec_pid = -1;
            return 1;
        }
        if (win_now_100ns() >= deadline) {
            return 0;
        }
        struct timespec ts = { 0, 5000000L }; /* 5 ms */
        nanosleep(&ts, NULL);
    }
}

void win_rec_parent_shutdown(void) {
    if (g_rec_pid > 0) {
        win_rec_signal_stop();
        (void)win_rec_wait_exit(500u);
    }
}

static void sys_child_sig_handler(int sig) {
    int saved_errno = errno;
    if (sig == SIGUSR1) {
        g_child_sig_flags |= 1;
    } else if (sig == SIGTERM || sig == SIGINT) {
        g_child_sig_flags |= 2;
    }
    if (g_child_pipe[1] >= 0) {
        uint8_t b = 1;
        ssize_t r = write(g_child_pipe[1], &b, 1);
        (void)r;
    }
    errno = saved_errno;
}

int32_t win_rec_child_init(void) {
    g_child_sig_flags = 0;
    if (g_child_pipe[0] < 0) {
        if (pipe2(g_child_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
            return -1;
        }
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sys_child_sig_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    (void)sigaction(SIGUSR1, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);
    return 0;
}

int32_t win_rec_child_poll(uint32_t *out_flags) {
    if (!out_flags) return -1;
    uint32_t f = (uint32_t)g_child_sig_flags;
    g_child_sig_flags = 0;
    if (g_child_pipe[0] >= 0) {
        uint8_t drain[32];
        while (read(g_child_pipe[0], drain, sizeof(drain)) > 0) {}
    }
    *out_flags = f;
    return 0;
}

void win_rec_child_sleep_ms(uint32_t ms) {
    if (ms == 0u || g_child_sig_flags != 0) return;
    if (g_child_pipe[0] < 0) {
        struct timespec ts;
        ts.tv_sec = (time_t)(ms / 1000u);
        ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
        nanosleep(&ts, NULL);
        return;
    }
    struct pollfd pfd;
    pfd.fd = g_child_pipe[0];
    pfd.events = POLLIN;
    pfd.revents = 0;
    int t = (ms > (uint32_t)INT_MAX) ? INT_MAX : (int)ms;
    (void)poll(&pfd, 1, t);
}

void win_rec_child_close(void) {
    if (g_child_pipe[0] >= 0) { close(g_child_pipe[0]); g_child_pipe[0] = -1; }
    if (g_child_pipe[1] >= 0) { close(g_child_pipe[1]); g_child_pipe[1] = -1; }
    g_child_sig_flags = 0;
}

/* =========================================================================
 * Time & notifications
 * ========================================================================= */
int64_t win_now_100ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 10000000LL + (int64_t)(ts.tv_nsec / 100L);
}

void win_sleep_100ns(int64_t hns) {
    if (hns <= 0) return;
    struct timespec ts;
    ts.tv_sec = (time_t)(hns / 10000000LL);
    ts.tv_nsec = (long)((hns % 10000000LL) * 100LL);
    nanosleep(&ts, NULL);
}

void win_time_shutdown(void) {
    /* CLOCK_MONOTONIC needs no teardown on Linux. */
}

int64_t win_abs_to_session_100ns(uint64_t abs_hns) {
    int64_t t0 = atomic_load(&g_session_t0_100ns);
    if (t0 == 0) {
        int64_t now = (int64_t)abs_hns;
        int64_t expected = 0;
        if (atomic_compare_exchange_strong(&g_session_t0_100ns, &expected, now)) {
            t0 = now;
        } else {
            t0 = expected;
        }
    }
    return (int64_t)abs_hns - t0;
}

void win_play_saved_sound(void) {
    /* Zero compile-time audio dependency in tray process. */
}
