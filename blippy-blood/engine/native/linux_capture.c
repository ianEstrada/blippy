#define _GNU_SOURCE
#include "platform_api.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/*
 * Linux display capture backend for Blippy.
 *
 * Strictly zero compile-time linkage against session/GPU/display libraries:
 *   - Wayland path (preferred when WAYLAND_DISPLAY is set):
 *       dlopen("libdbus-1.so.3") + dlopen("libpipewire-0.3.so.0")
 *       probes org.freedesktop.portal.ScreenCast + PipeWire DMA-BUF runtime.
 *   - X11 fallback (when DISPLAY is set and Wayland portal is not active):
 *       dlopen("libxcb.so.1"), dlopen("libxcb-shm.so.0"), dlopen("libxcb-randr.so.0")
 *       captures root window via xcb_shm_get_image and converts BGRA/BGRX -> NV12 (BT.709).
 *
 * Headless / missing-.so environments degrade gracefully with negative status codes.
 */

/* =========================================================================
 * Minimal ABI-compatible XCB / D-Bus / PipeWire declarations (no headers needed)
 * ========================================================================= */
typedef uint32_t blippy_xcb_window_t;
typedef uint32_t blippy_xcb_drawable_t;
typedef uint32_t blippy_xcb_shm_seg_t;
typedef uint32_t blippy_xcb_colormap_t;
typedef uint32_t blippy_xcb_visualid_t;
typedef uint8_t  blippy_xcb_keycode_t;

typedef struct {
    unsigned int sequence;
} blippy_xcb_void_cookie_t;

typedef struct {
    unsigned int sequence;
} blippy_xcb_shm_get_image_cookie_t;

typedef struct {
    uint8_t  response_type;
    uint8_t  depth;
    uint16_t sequence;
    uint32_t length;
    blippy_xcb_visualid_t visual;
    uint32_t size;
} blippy_xcb_shm_get_image_reply_t;

typedef struct {
    uint8_t  response_type;
    uint8_t  error_code;
    uint16_t sequence;
    uint32_t resource_id;
    uint16_t minor_code;
    uint8_t  major_code;
    uint8_t  pad0;
    uint32_t pad[5];
    uint32_t full_sequence;
} blippy_xcb_generic_error_t;

typedef struct {
    blippy_xcb_window_t   root;
    blippy_xcb_colormap_t default_colormap;
    uint32_t white_pixel;
    uint32_t black_pixel;
    uint32_t current_input_masks;
    uint16_t width_in_pixels;
    uint16_t height_in_pixels;
    uint16_t width_in_millimeters;
    uint16_t height_in_millimeters;
    uint16_t min_installed_maps;
    uint16_t max_installed_maps;
    blippy_xcb_visualid_t root_visual;
    uint8_t  backing_stores;
    uint8_t  save_unders;
    uint8_t  root_depth;
    uint8_t  allowed_depths_len;
} blippy_xcb_screen_t;

typedef struct {
    blippy_xcb_screen_t *data;
    int rem;
    int index;
} blippy_xcb_screen_iterator_t;

typedef void blippy_xcb_connection_t;
typedef void blippy_xcb_setup_t;

/* XCB function pointers */
typedef blippy_xcb_connection_t *(*pfn_xcb_connect)(const char *displayname, int *screenp);
typedef void (*pfn_xcb_disconnect)(blippy_xcb_connection_t *c);
typedef int (*pfn_xcb_connection_has_error)(blippy_xcb_connection_t *c);
typedef const blippy_xcb_setup_t *(*pfn_xcb_get_setup)(blippy_xcb_connection_t *c);
typedef blippy_xcb_screen_iterator_t (*pfn_xcb_setup_roots_iterator)(const blippy_xcb_setup_t *setup);
typedef uint32_t (*pfn_xcb_generate_id)(blippy_xcb_connection_t *c);
typedef int (*pfn_xcb_flush)(blippy_xcb_connection_t *c);
typedef blippy_xcb_generic_error_t *(*pfn_xcb_request_check)(
    blippy_xcb_connection_t *c, blippy_xcb_void_cookie_t cookie);

typedef blippy_xcb_void_cookie_t (*pfn_xcb_shm_attach_checked)(
    blippy_xcb_connection_t *c, blippy_xcb_shm_seg_t shmseg, uint32_t shmid, uint8_t read_only);
typedef blippy_xcb_void_cookie_t (*pfn_xcb_shm_detach)(
    blippy_xcb_connection_t *c, blippy_xcb_shm_seg_t shmseg);
typedef blippy_xcb_shm_get_image_cookie_t (*pfn_xcb_shm_get_image)(
    blippy_xcb_connection_t *c, blippy_xcb_drawable_t drawable,
    int16_t x, int16_t y, uint16_t width, uint16_t height,
    uint32_t plane_mask, uint8_t format, blippy_xcb_shm_seg_t shmseg, uint32_t offset);
typedef blippy_xcb_shm_get_image_reply_t *(*pfn_xcb_shm_get_image_reply)(
    blippy_xcb_connection_t *c, blippy_xcb_shm_get_image_cookie_t cookie,
    blippy_xcb_generic_error_t **e);

/* XCB RandR optional probe */
typedef struct { unsigned int sequence; } blippy_xcb_randr_cookie_t;
typedef blippy_xcb_randr_cookie_t (*pfn_xcb_randr_get_screen_resources_current)(
    blippy_xcb_connection_t *c, blippy_xcb_window_t window);

/* PipeWire dynamic probe function pointers */
typedef void (*pfn_pw_init)(int *argc, char ***argv);
typedef void (*pfn_pw_deinit)(void);
typedef const char *(*pfn_pw_get_library_version)(void);

/* D-Bus dynamic probe function pointers */
typedef void *(*pfn_dbus_bus_get)(int type, void *error);
typedef void (*pfn_dbus_connection_unref)(void *conn);
typedef void (*pfn_dbus_error_init)(void *error);
typedef void (*pfn_dbus_error_free)(void *error);
typedef int (*pfn_dbus_error_is_set)(const void *error);

typedef struct {
    const char *name;
    const char *message;
    unsigned int dummy1 : 1;
    unsigned int dummy2 : 1;
    unsigned int dummy3 : 1;
    unsigned int dummy4 : 1;
    unsigned int dummy5 : 1;
    void *padding1;
} blippy_dbus_error_t;

#define BLIPPY_DBUS_BUS_SESSION 0
#define BLIPPY_XCB_IMAGE_FORMAT_Z_PIXMAP 2u

/* =========================================================================
 * NV12 software frame descriptor exposed via win_dxgi_tex_ptr()
 * ========================================================================= */
typedef struct {
    uint32_t magic;      /* 'NV12' = 0x3231564Eu */
    uint32_t width;
    uint32_t height;
    uint32_t stride_y;
    uint32_t stride_uv;
    uint8_t *plane_y;
    uint8_t *plane_uv;
} BlippyNv12Frame;

#define BLIPPY_NV12_MAGIC 0x3231564Eu

/* =========================================================================
 * Backend state
 * ========================================================================= */
typedef enum {
    CAP_BACKEND_NONE = 0,
    CAP_BACKEND_WAYLAND_PORTAL = 1,
    CAP_BACKEND_XCB_SHM = 2
} CapBackendKind;

typedef struct {
    pthread_mutex_t lock;
    CapBackendKind kind;
    int32_t is_open;
    int32_t is_nvidia;
    int32_t dirty;
    uint32_t src_w;
    uint32_t src_h;
    uint32_t width;
    uint32_t height;
    int64_t last_present_100ns;
    int64_t t0_ns;

    /* NV12 output planes */
    uint8_t *nv12_buf;
    size_t nv12_cap;
    BlippyNv12Frame nv12_frame;

    /* Wayland / PipeWire / D-Bus dynamic handles */
    void *lib_pw;
    void *lib_dbus;
    pfn_pw_init pw_init;
    pfn_pw_deinit pw_deinit;
    pfn_pw_get_library_version pw_ver;
    pfn_dbus_bus_get dbus_bus_get;
    pfn_dbus_connection_unref dbus_unref;
    pfn_dbus_error_init dbus_err_init;
    pfn_dbus_error_free dbus_err_free;
    pfn_dbus_error_is_set dbus_err_is_set;
    void *dbus_conn;
    int32_t pw_inited;

    /* X11 / XCB-SHM dynamic handles */
    void *lib_xcb;
    void *lib_xcb_shm;
    void *lib_xcb_randr;
    pfn_xcb_connect xcb_connect;
    pfn_xcb_disconnect xcb_disconnect;
    pfn_xcb_connection_has_error xcb_has_error;
    pfn_xcb_get_setup xcb_get_setup;
    pfn_xcb_setup_roots_iterator xcb_setup_roots_iterator;
    pfn_xcb_generate_id xcb_generate_id;
    pfn_xcb_flush xcb_flush;
    pfn_xcb_request_check xcb_request_check;
    pfn_xcb_shm_attach_checked xcb_shm_attach_checked;
    pfn_xcb_shm_detach xcb_shm_detach;
    pfn_xcb_shm_get_image xcb_shm_get_image;
    pfn_xcb_shm_get_image_reply xcb_shm_get_image_reply;
    pfn_xcb_randr_get_screen_resources_current xcb_randr_get_res;

    blippy_xcb_connection_t *xcb_conn;
    blippy_xcb_window_t root_win;
    blippy_xcb_shm_seg_t shm_seg;
    int shm_id;
    void *shm_addr;
    size_t shm_size;
    int shm_attached;
} LinuxCapState;

static LinuxCapState g_cap = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .shm_id = -1
};
static _Atomic uint32_t g_target_short = 0u;

/* =========================================================================
 * Helpers
 * ========================================================================= */
static int64_t cap_mono_now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static int64_t cap_session_now_100ns(void) {
    int64_t now = cap_mono_now_ns();
    if (g_cap.t0_ns == 0) {
        g_cap.t0_ns = now;
    }
    if (now <= g_cap.t0_ns) {
        return 0;
    }
    return (now - g_cap.t0_ns) / 100LL;
}

static void calc_scaled_dims(uint32_t src_w, uint32_t src_h, uint32_t target_short,
                             uint32_t *out_w, uint32_t *out_h) {
    uint32_t w = src_w & ~1u;
    uint32_t h = src_h & ~1u;
    if (target_short >= 240u) {
        uint32_t short_side = (w < h) ? w : h;
        if (short_side > target_short) {
            if (w <= h) {
                h = (uint32_t)(((uint64_t)h * (uint64_t)target_short) / (uint64_t)w);
                w = target_short;
            } else {
                w = (uint32_t)(((uint64_t)w * (uint64_t)target_short) / (uint64_t)h);
                h = target_short;
            }
            w &= ~1u;
            h &= ~1u;
        }
    }
    if (w < 2u) w = 2u;
    if (h < 2u) h = 2u;
    *out_w = w;
    *out_h = h;
}

static int32_t probe_nvidia_drm_vendor(void) {
    char path[96];
    char buf[32];
    for (int i = 0; i < 8; i++) {
        snprintf(path, sizeof(path), "/sys/class/drm/card%d/device/vendor", i);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        ssize_t n = read(fd, buf, sizeof(buf) - 1u);
        close(fd);
        if (n > 0) {
            buf[n] = '\0';
            if (strstr(buf, "0x10de") || strstr(buf, "0x10DE")) {
                return 1;
            }
        }
    }
    return 0;
}

static int alloc_nv12_planes(uint32_t w, uint32_t h) {
    size_t y_bytes = (size_t)w * (size_t)h;
    size_t uv_bytes = (size_t)w * (size_t)(h / 2u);
    size_t total = y_bytes + uv_bytes;
    if (total > g_cap.nv12_cap) {
        uint8_t *p = (uint8_t *)realloc(g_cap.nv12_buf, total);
        if (!p) return -1;
        g_cap.nv12_buf = p;
        g_cap.nv12_cap = total;
    }
    g_cap.nv12_frame.magic = BLIPPY_NV12_MAGIC;
    g_cap.nv12_frame.width = w;
    g_cap.nv12_frame.height = h;
    g_cap.nv12_frame.stride_y = w;
    g_cap.nv12_frame.stride_uv = w;
    g_cap.nv12_frame.plane_y = g_cap.nv12_buf;
    g_cap.nv12_frame.plane_uv = g_cap.nv12_buf + y_bytes;
    return 0;
}

static uint8_t clamp_u8(int32_t v) {
    if (v < 0) return 0u;
    if (v > 255) return 255u;
    return (uint8_t)v;
}

/* BT.709 limited-range BGRA/BGRX -> NV12 conversion with nearest-neighbor scaling */
static void convert_bgra_to_nv12(const uint8_t *src, uint32_t src_w, uint32_t src_h,
                                 uint32_t dst_w, uint32_t dst_h,
                                 uint8_t *y_plane, uint8_t *uv_plane) {
    const uint32_t src_stride = src_w * 4u;
    for (uint32_t dy = 0u; dy < dst_h; dy++) {
        uint32_t sy = (uint32_t)(((uint64_t)dy * (uint64_t)src_h) / (uint64_t)dst_h);
        const uint8_t *srow = src + (size_t)sy * (size_t)src_stride;
        uint8_t *yrow = y_plane + (size_t)dy * (size_t)dst_w;
        for (uint32_t dx = 0u; dx < dst_w; dx++) {
            uint32_t sx = (uint32_t)(((uint64_t)dx * (uint64_t)src_w) / (uint64_t)dst_w);
            const uint8_t *px = srow + (size_t)sx * 4u;
            int32_t b = px[0];
            int32_t g = px[1];
            int32_t r = px[2];
            int32_t y = ((47 * r + 157 * g + 16 * b + 128) >> 8) + 16;
            yrow[dx] = clamp_u8(y);
        }
    }
    for (uint32_t dy = 0u; dy < dst_h; dy += 2u) {
        uint32_t sy0 = (uint32_t)(((uint64_t)dy * (uint64_t)src_h) / (uint64_t)dst_h);
        uint32_t sy1 = (sy0 + 1u < src_h) ? (sy0 + 1u) : sy0;
        const uint8_t *srow0 = src + (size_t)sy0 * (size_t)src_stride;
        const uint8_t *srow1 = src + (size_t)sy1 * (size_t)src_stride;
        uint8_t *uvrow = uv_plane + (size_t)(dy / 2u) * (size_t)dst_w;
        for (uint32_t dx = 0u; dx < dst_w; dx += 2u) {
            uint32_t sx0 = (uint32_t)(((uint64_t)dx * (uint64_t)src_w) / (uint64_t)dst_w);
            uint32_t sx1 = (sx0 + 1u < src_w) ? (sx0 + 1u) : sx0;
            const uint8_t *p00 = srow0 + (size_t)sx0 * 4u;
            const uint8_t *p01 = srow0 + (size_t)sx1 * 4u;
            const uint8_t *p10 = srow1 + (size_t)sx0 * 4u;
            const uint8_t *p11 = srow1 + (size_t)sx1 * 4u;
            int32_t b = (p00[0] + p01[0] + p10[0] + p11[0] + 2) >> 2;
            int32_t g = (p00[1] + p01[1] + p10[1] + p11[1] + 2) >> 2;
            int32_t r = (p00[2] + p01[2] + p10[2] + p11[2] + 2) >> 2;
            int32_t u = ((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128;
            int32_t v = ((112 * r - 102 * g - 10 * b + 128) >> 8) + 128;
            uvrow[dx]      = clamp_u8(u);
            uvrow[dx + 1u] = clamp_u8(v);
        }
    }
}

/* =========================================================================
 * Wayland portal + PipeWire dynamic probe
 * ========================================================================= */
static int try_open_wayland_portal(void) {
    const char *wl = getenv("WAYLAND_DISPLAY");
    if (!wl || wl[0] == '\0') {
        return -1;
    }
    if (!g_cap.lib_dbus) {
        g_cap.lib_dbus = dlopen("libdbus-1.so.3", RTLD_LAZY | RTLD_LOCAL);
    }
    if (!g_cap.lib_pw) {
        g_cap.lib_pw = dlopen("libpipewire-0.3.so.0", RTLD_LAZY | RTLD_LOCAL);
    }
    if (!g_cap.lib_dbus || !g_cap.lib_pw) {
        return -2;
    }

    g_cap.dbus_bus_get    = (pfn_dbus_bus_get)dlsym(g_cap.lib_dbus, "dbus_bus_get");
    g_cap.dbus_unref      = (pfn_dbus_connection_unref)dlsym(g_cap.lib_dbus, "dbus_connection_unref");
    g_cap.dbus_err_init   = (pfn_dbus_error_init)dlsym(g_cap.lib_dbus, "dbus_error_init");
    g_cap.dbus_err_free   = (pfn_dbus_error_free)dlsym(g_cap.lib_dbus, "dbus_error_free");
    g_cap.dbus_err_is_set = (pfn_dbus_error_is_set)dlsym(g_cap.lib_dbus, "dbus_error_is_set");

    g_cap.pw_init   = (pfn_pw_init)dlsym(g_cap.lib_pw, "pw_init");
    g_cap.pw_deinit = (pfn_pw_deinit)dlsym(g_cap.lib_pw, "pw_deinit");
    g_cap.pw_ver    = (pfn_pw_get_library_version)dlsym(g_cap.lib_pw, "pw_get_library_version");

    if (!g_cap.dbus_bus_get || !g_cap.dbus_unref || !g_cap.dbus_err_init ||
        !g_cap.dbus_err_free || !g_cap.dbus_err_is_set ||
        !g_cap.pw_init || !g_cap.pw_deinit) {
        return -2;
    }

    blippy_dbus_error_t err;
    memset(&err, 0, sizeof(err));
    g_cap.dbus_err_init(&err);
    void *conn = g_cap.dbus_bus_get(BLIPPY_DBUS_BUS_SESSION, &err);
    int has_err = g_cap.dbus_err_is_set(&err);
    g_cap.dbus_err_free(&err);
    if (!conn || has_err) {
        if (conn) g_cap.dbus_unref(conn);
        return -3;
    }
    g_cap.dbus_conn = conn;

    /*
     * Interactive org.freedesktop.portal.ScreenCast CreateSession/SelectSources/Start
     * requires a user consent dialog via D-Bus signal loop. Until a portal session
     * is granted, fall back to XCB-SHM if XWayland/DISPLAY is available.
     */
    g_cap.pw_init(NULL, NULL);
    g_cap.pw_inited = 1;
    (void)g_cap.pw_ver;
    return -4; /* Portal runtime present; interactive stream not yet negotiated */
}

/* =========================================================================
 * X11 / XCB-SHM fallback capture
 * ========================================================================= */
static void close_xcb_shm_locked(void) {
    if (g_cap.shm_attached && g_cap.xcb_conn && g_cap.xcb_shm_detach) {
        (void)g_cap.xcb_shm_detach(g_cap.xcb_conn, g_cap.shm_seg);
        if (g_cap.xcb_flush) (void)g_cap.xcb_flush(g_cap.xcb_conn);
    }
    g_cap.shm_attached = 0;
    if (g_cap.shm_addr && g_cap.shm_addr != (void *)-1) {
        shmdt(g_cap.shm_addr);
    }
    g_cap.shm_addr = NULL;
    g_cap.shm_size = 0u;
    if (g_cap.shm_id >= 0) {
        shmctl(g_cap.shm_id, IPC_RMID, NULL);
        g_cap.shm_id = -1;
    }
    if (g_cap.xcb_conn && g_cap.xcb_disconnect) {
        g_cap.xcb_disconnect(g_cap.xcb_conn);
    }
    g_cap.xcb_conn = NULL;
    g_cap.root_win = 0u;
    g_cap.shm_seg = 0u;
}

static int try_open_xcb_shm(uint32_t *out_src_w, uint32_t *out_src_h) {
    const char *disp = getenv("DISPLAY");
    if (!disp || disp[0] == '\0') {
        return -1;
    }
    if (!g_cap.lib_xcb) {
        g_cap.lib_xcb = dlopen("libxcb.so.1", RTLD_LAZY | RTLD_LOCAL);
    }
    if (!g_cap.lib_xcb_shm) {
        g_cap.lib_xcb_shm = dlopen("libxcb-shm.so.0", RTLD_LAZY | RTLD_LOCAL);
    }
    if (!g_cap.lib_xcb_randr) {
        g_cap.lib_xcb_randr = dlopen("libxcb-randr.so.0", RTLD_LAZY | RTLD_LOCAL);
    }
    if (!g_cap.lib_xcb || !g_cap.lib_xcb_shm) {
        return -2;
    }

    g_cap.xcb_connect              = (pfn_xcb_connect)dlsym(g_cap.lib_xcb, "xcb_connect");
    g_cap.xcb_disconnect           = (pfn_xcb_disconnect)dlsym(g_cap.lib_xcb, "xcb_disconnect");
    g_cap.xcb_has_error            = (pfn_xcb_connection_has_error)dlsym(g_cap.lib_xcb, "xcb_connection_has_error");
    g_cap.xcb_get_setup            = (pfn_xcb_get_setup)dlsym(g_cap.lib_xcb, "xcb_get_setup");
    g_cap.xcb_setup_roots_iterator = (pfn_xcb_setup_roots_iterator)dlsym(g_cap.lib_xcb, "xcb_setup_roots_iterator");
    g_cap.xcb_generate_id          = (pfn_xcb_generate_id)dlsym(g_cap.lib_xcb, "xcb_generate_id");
    g_cap.xcb_flush                = (pfn_xcb_flush)dlsym(g_cap.lib_xcb, "xcb_flush");
    g_cap.xcb_request_check        = (pfn_xcb_request_check)dlsym(g_cap.lib_xcb, "xcb_request_check");

    g_cap.xcb_shm_attach_checked   = (pfn_xcb_shm_attach_checked)dlsym(g_cap.lib_xcb_shm, "xcb_shm_attach_checked");
    g_cap.xcb_shm_detach           = (pfn_xcb_shm_detach)dlsym(g_cap.lib_xcb_shm, "xcb_shm_detach");
    g_cap.xcb_shm_get_image        = (pfn_xcb_shm_get_image)dlsym(g_cap.lib_xcb_shm, "xcb_shm_get_image");
    g_cap.xcb_shm_get_image_reply  = (pfn_xcb_shm_get_image_reply)dlsym(g_cap.lib_xcb_shm, "xcb_shm_get_image_reply");

    if (g_cap.lib_xcb_randr) {
        g_cap.xcb_randr_get_res = (pfn_xcb_randr_get_screen_resources_current)dlsym(
            g_cap.lib_xcb_randr, "xcb_randr_get_screen_resources_current");
    }

    if (!g_cap.xcb_connect || !g_cap.xcb_disconnect || !g_cap.xcb_has_error ||
        !g_cap.xcb_get_setup || !g_cap.xcb_setup_roots_iterator || !g_cap.xcb_generate_id ||
        !g_cap.xcb_shm_attach_checked || !g_cap.xcb_shm_detach ||
        !g_cap.xcb_shm_get_image || !g_cap.xcb_shm_get_image_reply) {
        return -2;
    }

    int screen_num = 0;
    blippy_xcb_connection_t *conn = g_cap.xcb_connect(disp, &screen_num);
    if (!conn || g_cap.xcb_has_error(conn)) {
        if (conn) g_cap.xcb_disconnect(conn);
        return -3;
    }
    const blippy_xcb_setup_t *setup = g_cap.xcb_get_setup(conn);
    if (!setup) {
        g_cap.xcb_disconnect(conn);
        return -3;
    }
    blippy_xcb_screen_iterator_t it = g_cap.xcb_setup_roots_iterator(setup);
    if (!it.data || it.data->width_in_pixels < 2u || it.data->height_in_pixels < 2u) {
        g_cap.xcb_disconnect(conn);
        return -3;
    }

    uint32_t sw = (uint32_t)it.data->width_in_pixels & ~1u;
    uint32_t sh = (uint32_t)it.data->height_in_pixels & ~1u;
    size_t sz = (size_t)sw * (size_t)sh * 4u;

    int shmid = shmget(IPC_PRIVATE, sz, IPC_CREAT | 0600);
    if (shmid < 0) {
        g_cap.xcb_disconnect(conn);
        return -4;
    }
    void *addr = shmat(shmid, NULL, 0);
    if (addr == (void *)-1) {
        shmctl(shmid, IPC_RMID, NULL);
        g_cap.xcb_disconnect(conn);
        return -4;
    }

    blippy_xcb_shm_seg_t seg = g_cap.xcb_generate_id(conn);
    blippy_xcb_void_cookie_t ck = g_cap.xcb_shm_attach_checked(conn, seg, (uint32_t)shmid, 0u);
    if (g_cap.xcb_request_check) {
        blippy_xcb_generic_error_t *err = g_cap.xcb_request_check(conn, ck);
        if (err) {
            free(err);
            shmdt(addr);
            shmctl(shmid, IPC_RMID, NULL);
            g_cap.xcb_disconnect(conn);
            return -5;
        }
    }
    if (g_cap.xcb_flush) (void)g_cap.xcb_flush(conn);
    /* Mark for automatic cleanup once detached/exited. */
    shmctl(shmid, IPC_RMID, NULL);

    g_cap.xcb_conn = conn;
    g_cap.root_win = it.data->root;
    g_cap.shm_seg = seg;
    g_cap.shm_id = -1;
    g_cap.shm_addr = addr;
    g_cap.shm_size = sz;
    g_cap.shm_attached = 1;
    *out_src_w = sw;
    *out_src_h = sh;
    return 0;
}

/* =========================================================================
 * Public platform_api.h symbols (Display capture)
 * ========================================================================= */
void win_dxgi_set_target_short(uint32_t target_short) {
    atomic_store_explicit(&g_target_short, target_short, memory_order_release);
}

int32_t win_dxgi_open(uint32_t *out_w, uint32_t *out_h, int32_t *out_is_nvidia) {
    if (!out_w || !out_h || !out_is_nvidia) {
        return -1;
    }
    *out_w = 0u;
    *out_h = 0u;
    *out_is_nvidia = 0;

    pthread_mutex_lock(&g_cap.lock);
    if (g_cap.is_open) {
        *out_w = g_cap.width;
        *out_h = g_cap.height;
        *out_is_nvidia = g_cap.is_nvidia;
        pthread_mutex_unlock(&g_cap.lock);
        return 0;
    }

    g_cap.t0_ns = cap_mono_now_ns();
    g_cap.is_nvidia = probe_nvidia_drm_vendor();

    /* Probe Wayland portal + PipeWire first (does not block if absent). */
    (void)try_open_wayland_portal();

    uint32_t src_w = 0u;
    uint32_t src_h = 0u;
    if (try_open_xcb_shm(&src_w, &src_h) == 0) {
        uint32_t dst_w = src_w;
        uint32_t dst_h = src_h;
        uint32_t target = atomic_load_explicit(&g_target_short, memory_order_acquire);
        calc_scaled_dims(src_w, src_h, target, &dst_w, &dst_h);
        if (alloc_nv12_planes(dst_w, dst_h) != 0) {
            close_xcb_shm_locked();
            pthread_mutex_unlock(&g_cap.lock);
            return -5;
        }
        g_cap.kind = CAP_BACKEND_XCB_SHM;
        g_cap.src_w = src_w;
        g_cap.src_h = src_h;
        g_cap.width = dst_w;
        g_cap.height = dst_h;
        g_cap.dirty = 0;
        g_cap.last_present_100ns = 0;
        g_cap.is_open = 1;
        *out_w = dst_w;
        *out_h = dst_h;
        *out_is_nvidia = g_cap.is_nvidia;
        pthread_mutex_unlock(&g_cap.lock);
        return 0;
    }

    pthread_mutex_unlock(&g_cap.lock);
    return -2; /* No active Wayland portal stream or X11 DISPLAY available */
}

int32_t win_dxgi_poll_ex(uint32_t timeout_ms) {
    (void)timeout_ms;
    pthread_mutex_lock(&g_cap.lock);
    if (!g_cap.is_open || g_cap.kind != CAP_BACKEND_XCB_SHM || !g_cap.xcb_conn || !g_cap.shm_addr) {
        pthread_mutex_unlock(&g_cap.lock);
        return -1;
    }

    blippy_xcb_shm_get_image_cookie_t ck = g_cap.xcb_shm_get_image(
        g_cap.xcb_conn,
        (blippy_xcb_drawable_t)g_cap.root_win,
        0, 0,
        (uint16_t)g_cap.src_w, (uint16_t)g_cap.src_h,
        0xFFFFFFFFu,
        BLIPPY_XCB_IMAGE_FORMAT_Z_PIXMAP,
        g_cap.shm_seg,
        0u);

    blippy_xcb_generic_error_t *err = NULL;
    blippy_xcb_shm_get_image_reply_t *rep = g_cap.xcb_shm_get_image_reply(g_cap.xcb_conn, ck, &err);
    if (err || !rep) {
        free(err);
        free(rep);
        pthread_mutex_unlock(&g_cap.lock);
        return -2;
    }
    free(rep);

    convert_bgra_to_nv12(
        (const uint8_t *)g_cap.shm_addr,
        g_cap.src_w, g_cap.src_h,
        g_cap.width, g_cap.height,
        g_cap.nv12_frame.plane_y,
        g_cap.nv12_frame.plane_uv);

    g_cap.dirty = 1;
    g_cap.last_present_100ns = cap_session_now_100ns();
    pthread_mutex_unlock(&g_cap.lock);
    return 1;
}

int32_t win_dxgi_take_dirty(void) {
    pthread_mutex_lock(&g_cap.lock);
    int32_t d = g_cap.dirty;
    g_cap.dirty = 0;
    pthread_mutex_unlock(&g_cap.lock);
    return d;
}

int64_t win_dxgi_last_present_100ns(void) {
    pthread_mutex_lock(&g_cap.lock);
    int64_t v = (g_cap.last_present_100ns > 0) ? g_cap.last_present_100ns : cap_session_now_100ns();
    pthread_mutex_unlock(&g_cap.lock);
    return v;
}

uint64_t win_dxgi_device_ptr(void) {
    return 0u; /* No D3D11 device on Linux */
}

uint64_t win_dxgi_tex_ptr(void) {
    pthread_mutex_lock(&g_cap.lock);
    uint64_t ptr = (g_cap.is_open && g_cap.nv12_buf) ? (uint64_t)(uintptr_t)&g_cap.nv12_frame : 0u;
    pthread_mutex_unlock(&g_cap.lock);
    return ptr;
}

void win_dxgi_trim(void) {
    /* No GPU staging textures to trim in XCB-SHM software path. */
}

void win_dxgi_close(void) {
    pthread_mutex_lock(&g_cap.lock);
    close_xcb_shm_locked();

    if (g_cap.dbus_conn && g_cap.dbus_unref) {
        g_cap.dbus_unref(g_cap.dbus_conn);
    }
    g_cap.dbus_conn = NULL;
    if (g_cap.pw_inited && g_cap.pw_deinit) {
        g_cap.pw_deinit();
    }
    g_cap.pw_inited = 0;

    free(g_cap.nv12_buf);
    g_cap.nv12_buf = NULL;
    g_cap.nv12_cap = 0u;
    memset(&g_cap.nv12_frame, 0, sizeof(g_cap.nv12_frame));

    g_cap.kind = CAP_BACKEND_NONE;
    g_cap.is_open = 0;
    g_cap.dirty = 0;
    g_cap.src_w = 0u;
    g_cap.src_h = 0u;
    g_cap.width = 0u;
    g_cap.height = 0u;
    g_cap.last_present_100ns = 0;
    pthread_mutex_unlock(&g_cap.lock);
}
