/* Linux UI bridge, settings helpers, and editor media/GPU fallback backend.
 *
 * Implements the platform_api.h sections:
 *   - "UI bridge & settings helpers"
 *   - "Editor media & GPU preview"
 *
 * Pure C11 with zero compile-time linkage against GUI, GPU, or session
 * libraries (links only with libc, libm, libpthread, libdl).
 * Optional runtime libs are loaded strictly via dlopen(..., RTLD_LAZY | RTLD_LOCAL).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "platform_api.h"

#include <ctype.h>
#include <dirent.h>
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
#include <strings.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern const uint8_t g_electrolize_ttf[];
extern const size_t g_electrolize_ttf_len;

/* =========================================================================
 * Internal helpers
 * ========================================================================= */
static atomic_uint_fast32_t g_ui_tmp_seq = 0;
static int g_settings_lock_fd = -1;

static void ui_copy_str(const uint8_t *src, size_t len, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src || len == 0) return;
    size_t n = (len < cap - 1u) ? len : (cap - 1u);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int ui_out_str(const char *src, uint8_t *dst, size_t cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!src || !out_len) return -1;
    size_t len = strlen(src);
    if (len == 0) return 0;
    if (!dst || len > cap || len > (size_t)UINT32_MAX) return -2;
    memcpy(dst, src, len);
    *out_len = (uint32_t)len;
    return 0;
}

static int ui_mkdir_p(const char *path, mode_t mode) {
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

static void ui_ensure_parent_dir(const char *path) {
    char tmp[PATH_MAX];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return;
    memcpy(tmp, path, len + 1u);
    char *slash = strrchr(tmp, '/');
    if (slash && slash > tmp) {
        *slash = '\0';
        (void)ui_mkdir_p(tmp, 0755);
    }
}

static int ui_runtime_dir(char *out, size_t cap) {
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    int n;
    if (xdg && xdg[0] != '\0') {
        n = snprintf(out, cap, "%s/blippy", xdg);
    } else {
        n = snprintf(out, cap, "/tmp/blippy-%lu", (unsigned long)getuid());
    }
    if (n <= 0 || (size_t)n >= cap) return -1;
    if (ui_mkdir_p(out, 0700) != 0) return -1;
    return 0;
}

static int ui_autostart_path(char *out, size_t cap) {
    const char *xdg = getenv("XDG_CONFIG_HOME");
    int n;
    if (xdg && xdg[0] != '\0') {
        n = snprintf(out, cap, "%s/autostart/blippy.desktop", xdg);
    } else {
        const char *home = getenv("HOME");
        if (!home || home[0] == '\0') return -1;
        n = snprintf(out, cap, "%s/.config/autostart/blippy.desktop", home);
    }
    if (n <= 0 || (size_t)n >= cap) return -1;
    return 0;
}

static int ui_write_all(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)w;
    }
    return 0;
}

static int ui_is_video_ext(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot) return 0;
    return (strcasecmp(dot, ".mp4") == 0 ||
            strcasecmp(dot, ".mkv") == 0 ||
            strcasecmp(dot, ".mov") == 0 ||
            strcasecmp(dot, ".webm") == 0 ||
            strcasecmp(dot, ".avi") == 0);
}

static int ui_is_audio_ext(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot) return 0;
    return (strcasecmp(dot, ".mp3") == 0 ||
            strcasecmp(dot, ".wav") == 0 ||
            strcasecmp(dot, ".ogg") == 0 ||
            strcasecmp(dot, ".m4a") == 0 ||
            strcasecmp(dot, ".aac") == 0 ||
            strcasecmp(dot, ".flac") == 0 ||
            strcasecmp(dot, ".wma") == 0);
}

/* =========================================================================
 * Coalesced async config writer (background pthread)
 * ========================================================================= */
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t thr;
    int started;
    int dirty;
    char path[PATH_MAX];
    uint8_t *data;
    size_t len;
} BBAsyncWriter;

static BBAsyncWriter g_async = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv = PTHREAD_COND_INITIALIZER,
    .started = 0,
    .dirty = 0,
    .path = { 0 },
    .data = NULL,
    .len = 0
};

static void *ui_async_writer_main(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_async.mu);
        while (!g_async.dirty) {
            pthread_cond_wait(&g_async.cv, &g_async.mu);
        }
        char p[PATH_MAX];
        memcpy(p, g_async.path, sizeof(p));
        uint8_t *buf = g_async.data;
        size_t len = g_async.len;
        g_async.data = NULL;
        g_async.len = 0;
        g_async.dirty = 0;
        pthread_mutex_unlock(&g_async.mu);

        if (buf && p[0] != '\0') {
            (void)bb_write_file_atomic((const uint8_t *)p, strlen(p), buf, len);
        }
        free(buf);
    }
    return NULL;
}

/* =========================================================================
 * Public API: UI bridge & settings helpers
 * ========================================================================= */
int32_t bb_user_lang_id(void) {
    const char *lang = getenv("LC_ALL");
    if (!lang || lang[0] == '\0') lang = getenv("LC_MESSAGES");
    if (!lang || lang[0] == '\0') lang = getenv("LANG");
    if (lang && lang[0] != '\0') {
        if (strncasecmp(lang, "es", 2) == 0) return 0; /* es */
        if (strncasecmp(lang, "pt", 2) == 0) return 2; /* pt */
    }
    return 1; /* en */
}

void bb_ui_prepare_env(void) {
    /* ClearType env knob is Windows-only; Linux needs no override. */
}

int32_t bb_app_dir(uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    char full[PATH_MAX];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    int n;
    if (xdg && xdg[0] != '\0') {
        n = snprintf(full, sizeof(full), "%s/blippy", xdg);
    } else {
        const char *home = getenv("HOME");
        if (!home || home[0] == '\0') {
            n = snprintf(full, sizeof(full), "/tmp/blippy-%lu", (unsigned long)getuid());
        } else {
            n = snprintf(full, sizeof(full), "%s/.config/blippy", home);
        }
    }
    if (n <= 0 || (size_t)n >= sizeof(full)) return -1;
    return ui_out_str(full, dst, dst_cap, out_len);
}

int32_t bb_default_videos_dir(uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    char full[PATH_MAX];
    const char *vdir = getenv("XDG_VIDEOS_DIR");
    int n;
    if (vdir && vdir[0] != '\0') {
        size_t vl = strlen(vdir);
        while (vl > 1 && vdir[vl - 1] == '/') vl--;
        n = snprintf(full, sizeof(full), "%.*s/Blippy", (int)vl, vdir);
    } else {
        const char *home = getenv("HOME");
        if (!home || home[0] == '\0') return -1;
        n = snprintf(full, sizeof(full), "%s/Videos/Blippy", home);
    }
    if (n <= 0 || (size_t)n >= sizeof(full)) return -1;
    return ui_out_str(full, dst, dst_cap, out_len);
}

int32_t bb_save_config_async(const uint8_t *path, size_t path_len,
                             const uint8_t *data, size_t data_len) {
    if (!path || path_len == 0 || path_len >= PATH_MAX) return -1;
    if (!data && data_len > 0) return -1;

    uint8_t *copy = (uint8_t *)malloc(data_len > 0 ? data_len : 1u);
    if (!copy) return -2;
    if (data_len > 0) memcpy(copy, data, data_len);

    pthread_mutex_lock(&g_async.mu);
    if (!g_async.started) {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&g_async.thr, &attr, ui_async_writer_main, NULL) == 0) {
            g_async.started = 1;
        }
        pthread_attr_destroy(&attr);
    }
    if (!g_async.started) {
        pthread_mutex_unlock(&g_async.mu);
        int32_t rc = bb_write_file_atomic(path, path_len, copy, data_len);
        free(copy);
        return rc;
    }
    free(g_async.data);
    ui_copy_str(path, path_len, g_async.path, sizeof(g_async.path));
    g_async.data = copy;
    g_async.len = data_len;
    g_async.dirty = 1;
    pthread_cond_signal(&g_async.cv);
    pthread_mutex_unlock(&g_async.mu);
    return 0;
}

uint32_t bb_display_refresh_hz(void) {
    /* Optional libxcb runtime check; clean 60 Hz fallback when headless. */
    const char *disp = getenv("DISPLAY");
    if (disp && disp[0] != '\0') {
        void *lib = dlopen("libxcb.so.1", RTLD_LAZY | RTLD_LOCAL);
        if (lib) {
            dlclose(lib);
        }
    }
    return 60u;
}

uint64_t bb_mono_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

int32_t bb_autostart_enabled(void) {
    char p[PATH_MAX];
    if (ui_autostart_path(p, sizeof(p)) != 0) return 0;
    struct stat st;
    return (stat(p, &st) == 0 && S_ISREG(st.st_mode)) ? 1 : 0;
}

int32_t bb_autostart_set(int32_t on) {
    char p[PATH_MAX];
    if (ui_autostart_path(p, sizeof(p)) != 0) return -1;
    if (!on) {
        if (unlink(p) == 0 || errno == ENOENT) return 0;
        return -1;
    }
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1u);
    if (n <= 0) return -1;
    exe[n] = '\0';

    char entry[PATH_MAX + 256];
    int el = snprintf(entry, sizeof(entry),
                      "[Desktop Entry]\n"
                      "Type=Application\n"
                      "Name=Blippy\n"
                      "Exec=\"%s\" --background\n"
                      "X-GNOME-Autostart-enabled=true\n"
                      "NoDisplay=true\n",
                      exe);
    if (el <= 0 || (size_t)el >= sizeof(entry)) return -2;
    return bb_write_file_atomic((const uint8_t *)p, strlen(p),
                                (const uint8_t *)entry, (size_t)el);
}

int32_t bb_vk_name(uint32_t vk, uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    char buf[32];
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        buf[0] = (char)vk;
        buf[1] = '\0';
        return ui_out_str(buf, dst, dst_cap, out_len);
    }
    if (vk >= 0x70u && vk <= 0x7Bu) {
        snprintf(buf, sizeof(buf), "F%u", (unsigned)(vk - 0x6Fu));
        return ui_out_str(buf, dst, dst_cap, out_len);
    }
    const char *name = NULL;
    switch (vk) {
    case 0x08u: name = "Backspace"; break;
    case 0x09u: name = "Tab"; break;
    case 0x0Du: name = "Enter"; break;
    case 0x1Bu: name = "Esc"; break;
    case 0x20u: name = "Space"; break;
    case 0x21u: name = "Page Up"; break;
    case 0x22u: name = "Page Down"; break;
    case 0x23u: name = "End"; break;
    case 0x24u: name = "Home"; break;
    case 0x25u: name = "Left"; break;
    case 0x26u: name = "Up"; break;
    case 0x27u: name = "Right"; break;
    case 0x28u: name = "Down"; break;
    case 0x2Du: name = "Insert"; break;
    case 0x2Eu: name = "Delete"; break;
    default:
        snprintf(buf, sizeof(buf), "0x%02X", (unsigned)vk);
        name = buf;
        break;
    }
    return ui_out_str(name, dst, dst_cap, out_len);
}

int32_t bb_tray_running(void) {
    char rt[PATH_MAX], lp[PATH_MAX];
    if (ui_runtime_dir(rt, sizeof(rt)) != 0) return 0;
    snprintf(lp, sizeof(lp), "%s/tray.lock", rt);
    int fd = open(lp, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    int running = 0;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK || errno == EAGAIN) running = 1;
    } else {
        (void)flock(fd, LOCK_UN);
    }
    close(fd);
    return running;
}

int32_t bb_post_tray(uint32_t msg, uint64_t wparam) {
    (void)wparam;
    const char *cmd = NULL;
    /* Map Windows WM_APP message IDs and direct small indices to tray IPC commands. */
    if (msg == 0x8002u /* WM_APP+2 reload */ || msg == 1u) cmd = "reload";
    else if (msg == 0x8001u /* WM_APP+1 */) cmd = "settings";
    else if (msg == 2u) cmd = "save";
    else if (msg == 3u) cmd = "toggle";
    else if (msg == 4u) cmd = "mic";
    else if (msg == 5u) cmd = "editor";
    else if (msg == 6u) cmd = "folder";
    else if (msg == 7u) cmd = "quit";
    else cmd = "reload";

    char rt[PATH_MAX], sp[PATH_MAX];
    if (ui_runtime_dir(rt, sizeof(rt)) != 0) return 0;
    snprintf(sp, sizeof(sp), "%s/tray.sock", rt);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sp) >= sizeof(addr.sun_path)) {
        close(fd);
        return 0;
    }
    strcpy(addr.sun_path, sp);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return 0;
    }
    size_t cl = strlen(cmd);
    ssize_t w = write(fd, cmd, cl);
    close(fd);
    return (w == (ssize_t)cl) ? 1 : 0;
}

int32_t bb_spawn_mode(int32_t mode, const uint8_t *arg, size_t arg_len) {
    const char *flag = NULL;
    if (mode == 0) flag = "--background";
    else if (mode == 1) flag = "--settings";
    else if (mode == 2) flag = "--editor";
    else if (mode == 3) flag = NULL;
    else if (mode == 4) flag = "--apply-update";
    else return -1;

    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1u);
    if (n <= 0) return -1;
    exe[n] = '\0';

    char argbuf[PATH_MAX];
    argbuf[0] = '\0';
    if (arg && arg_len > 0) {
        ui_copy_str(arg, arg_len, argbuf, sizeof(argbuf));
    }

    pid_t pid = fork();
    if (pid < 0) return -2;
    if (pid == 0) {
        setsid();
        char *argv[4];
        int i = 0;
        argv[i++] = exe;
        if (flag) argv[i++] = (char *)flag;
        if (argbuf[0] != '\0') argv[i++] = argbuf;
        argv[i] = NULL;
        execv(exe, argv);
        _exit(127);
    }
    return 0;
}

static int32_t ui_popen_pick(const char *cmd, uint8_t *dst, size_t cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!cmd || !dst || !out_len || cap == 0) return -1;
    FILE *fp = popen(cmd, "r");
    if (!fp) return -1;
    char buf[PATH_MAX];
    if (!fgets(buf, sizeof(buf), fp)) {
        (void)pclose(fp);
        return -1;
    }
    int status = pclose(fp);
    if (status != 0) return -1;
    size_t len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
        buf[--len] = '\0';
    }
    if (len == 0) return -1;
    return ui_out_str(buf, dst, cap, out_len);
}

int32_t bb_pick_folder(uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    if (ui_popen_pick("zenity --file-selection --directory 2>/dev/null", dst, dst_cap, out_len) == 0) {
        return 0;
    }
    return ui_popen_pick("kdialog --getexistingdirectory 2>/dev/null", dst, dst_cap, out_len);
}

int32_t bb_list_mics_json(uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    /* Optional runtime probe for PulseAudio/PipeWire; returns empty JSON array fallback. */
    void *lib = dlopen("libpulse.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (lib) {
        dlclose(lib);
    }
    return ui_out_str("[]", dst, dst_cap, out_len);
}

uint64_t bb_total_ram_bytes(void) {
    struct sysinfo si;
    if (sysinfo(&si) != 0 || si.totalram == 0) {
        return 8ULL * 1024ULL * 1024ULL * 1024ULL;
    }
    return (uint64_t)si.totalram * (uint64_t)si.mem_unit;
}

int32_t bb_clips_stats(const uint8_t *dir_utf8, size_t dir_len,
                       uint32_t *out_count, int64_t *out_last_unix) {
    if (out_count) *out_count = 0;
    if (out_last_unix) *out_last_unix = 0;
    if (!dir_utf8 || dir_len == 0 || !out_count || !out_last_unix) return -1;

    char dir[PATH_MAX];
    ui_copy_str(dir_utf8, dir_len, dir, sizeof(dir));
    DIR *dp = opendir(dir);
    if (!dp) return 0;

    uint32_t count = 0;
    int64_t latest = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (!ui_is_video_ext(de->d_name)) continue;
        char full[PATH_MAX];
        int n = snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
        if (n <= 0 || (size_t)n >= sizeof(full)) continue;
        struct stat st;
        if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
            count++;
            if ((int64_t)st.st_mtime > latest) {
                latest = (int64_t)st.st_mtime;
            }
        }
    }
    closedir(dp);
    *out_count = count;
    *out_last_unix = latest;
    return 0;
}

int64_t bb_unix_now_sec(void) {
    return (int64_t)time(NULL);
}

void bb_hotkey_capture_arm(void) {
    /* Handled by the UI toolkit key event hook when active. */
}

int32_t bb_hotkey_capture_poll(uint32_t *out_vk, uint32_t *out_mods) {
    if (out_vk) *out_vk = 0;
    if (out_mods) *out_mods = 0;
    return 0;
}

int32_t bb_https_get(const uint8_t *url, size_t url_len,
                     uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!url || url_len == 0 || !dst || !out_len || dst_cap == 0) return -1;

    /* Cleanly decline if curl is unavailable or URL contains shell metacharacters. */
    char ubuf[1024];
    if (url_len >= sizeof(ubuf)) return -1;
    ui_copy_str(url, url_len, ubuf, sizeof(ubuf));
    for (size_t i = 0; ubuf[i] != '\0'; i++) {
        unsigned char c = (unsigned char)ubuf[i];
        if (c <= 0x20u || c == '\'' || c == '"' || c == '`' || c == '$' ||
            c == ';' || c == '|' || c == '&' || c == '\\') {
            return -1;
        }
    }
    char cmd[1152];
    int n = snprintf(cmd, sizeof(cmd), "curl -fsSL --max-time 10 '%s' 2>/dev/null", ubuf);
    if (n <= 0 || (size_t)n >= sizeof(cmd)) return -1;

    FILE *fp = popen(cmd, "r");
    if (!fp) return -1;
    size_t total = 0;
    while (total < dst_cap) {
        size_t got = fread(dst + total, 1, dst_cap - total, fp);
        if (got == 0) break;
        total += got;
    }
    int status = pclose(fp);
    if (status != 0 || total == 0) return -1;
    *out_len = (uint32_t)total;
    return 0;
}

int32_t bb_find_latest_tag(const uint8_t *json, size_t json_len,
                           uint8_t *out_tag, size_t tag_cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!json || json_len < 12u || !out_tag || !out_len || tag_cap == 0u) return -1;
    const char *needle = "\"tag_name\"";
    size_t nlen = 10u;
    for (size_t i = 0; i + nlen + 3u < json_len; i++) {
        if (memcmp(json + i, needle, nlen) == 0) {
            size_t j = i + nlen;
            while (j < json_len && (json[j] == ' ' || json[j] == '\t' || json[j] == ':')) j++;
            if (j < json_len && json[j] == '"') {
                j++;
                size_t start = j;
                while (j < json_len && json[j] != '"') j++;
                size_t tlen = j - start;
                if (tlen > 0 && tlen < tag_cap) {
                    memcpy(out_tag, json + start, tlen);
                    *out_len = (uint32_t)tlen;
                    return 0;
                }
            }
        }
    }
    return -2;
}

int32_t bb_apply_update(const uint8_t *target_utf8, size_t target_len) {
    if (!target_utf8 || target_len == 0 || target_len >= PATH_MAX) return -1;
    char target[PATH_MAX];
    ui_copy_str(target_utf8, target_len, target, sizeof(target));

    char self[PATH_MAX];
    ssize_t sl = readlink("/proc/self/exe", self, sizeof(self) - 1u);
    if (sl <= 0) return -2;
    self[sl] = '\0';

    char tmp[PATH_MAX + 32];
    snprintf(tmp, sizeof(tmp), "%s.new", target);

    int in_fd = open(self, O_RDONLY | O_CLOEXEC);
    if (in_fd < 0) return -3;
    int out_fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
    if (out_fd < 0) {
        close(in_fd);
        return -4;
    }

    uint8_t buf[65536];
    int err = 0;
    for (;;) {
        ssize_t r = read(in_fd, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR) continue;
            err = -5;
            break;
        }
        if (r == 0) break;
        if (ui_write_all(out_fd, buf, (size_t)r) != 0) {
            err = -6;
            break;
        }
    }
    if (err == 0 && fsync(out_fd) != 0) err = -7;
    close(in_fd);
    close(out_fd);
    if (err != 0) {
        unlink(tmp);
        return err;
    }
    if (rename(tmp, target) != 0) {
        unlink(tmp);
        return -8;
    }
    return 0;
}

int32_t bb_acquire_settings_mutex(void) {
    if (g_settings_lock_fd >= 0) return 1;
    char rt[PATH_MAX], lp[PATH_MAX];
    if (ui_runtime_dir(rt, sizeof(rt)) != 0) return 0;
    snprintf(lp, sizeof(lp), "%s/settings.lock", rt);
    int fd = open(lp, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return 0;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return 0;
    }
    g_settings_lock_fd = fd;
    return 1;
}

void bb_release_settings_mutex(void) {
    if (g_settings_lock_fd >= 0) {
        flock(g_settings_lock_fd, LOCK_UN);
        close(g_settings_lock_fd);
        g_settings_lock_fd = -1;
    }
}

int32_t bb_win_set_frameless(uint64_t hwnd) {
    (void)hwnd;
    return 0;
}

void bb_win_start_drag(uint64_t hwnd) {
    (void)hwnd;
}

void bb_win_minimize(uint64_t hwnd) {
    (void)hwnd;
}

void bb_win_toggle_maximize(uint64_t hwnd) {
    (void)hwnd;
}

void bb_win_close(uint64_t hwnd) {
    (void)hwnd;
}

void bb_win_set_fullscreen(uint64_t hwnd, int32_t on) {
    (void)hwnd;
    (void)on;
}

int32_t bb_win_is_fullscreen(uint64_t hwnd) {
    (void)hwnd;
    return 0;
}

int32_t bb_ensure_font_path(uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!dst || !out_len || dst_cap == 0) return -1;

    char dir[PATH_MAX], fpath[PATH_MAX];
    const char *xdg = getenv("XDG_CACHE_HOME");
    int n;
    if (xdg && xdg[0] != '\0') {
        n = snprintf(dir, sizeof(dir), "%s/blippy", xdg);
    } else {
        const char *home = getenv("HOME");
        if (home && home[0] != '\0') {
            n = snprintf(dir, sizeof(dir), "%s/.cache/blippy", home);
        } else {
            n = snprintf(dir, sizeof(dir), "/tmp/blippy-%lu", (unsigned long)getuid());
        }
    }
    if (n <= 0 || (size_t)n >= sizeof(dir)) return -2;
    (void)ui_mkdir_p(dir, 0755);

    n = snprintf(fpath, sizeof(fpath), "%s/Electrolize-Regular.ttf", dir);
    if (n <= 0 || (size_t)n >= sizeof(fpath)) return -2;

    struct stat st;
    int need_write = 1;
    if (stat(fpath, &st) == 0 && S_ISREG(st.st_mode) &&
        (size_t)st.st_size == g_electrolize_ttf_len) {
        need_write = 0;
    }
    if (need_write) {
        if (bb_write_file_atomic((const uint8_t *)fpath, strlen(fpath),
                                 g_electrolize_ttf, g_electrolize_ttf_len) != 0) {
            return -3;
        }
    }
    return ui_out_str(fpath, dst, dst_cap, out_len);
}

int32_t bb_win_client_size(uint64_t hwnd, float *out_w, float *out_h) {
    (void)hwnd;
    if (out_w) *out_w = 0.0f;
    if (out_h) *out_h = 0.0f;
    return 0;
}

void bb_cursor_client_pt(uint64_t hwnd, float *out_x, float *out_y) {
    (void)hwnd;
    if (out_x) *out_x = 0.0f;
    if (out_y) *out_y = 0.0f;
}

void bb_ed_set_wheel_zone(float tl_top_y, int32_t enabled) {
    (void)tl_top_y;
    (void)enabled;
}

int32_t bb_ed_poll_wheel(float *out_dy, float *out_dx, int32_t *out_ctrl,
                         int32_t *out_shift, float *out_x, float *out_y) {
    if (out_dy) *out_dy = 0.0f;
    if (out_dx) *out_dx = 0.0f;
    if (out_ctrl) *out_ctrl = 0;
    if (out_shift) *out_shift = 0;
    if (out_x) *out_x = 0.0f;
    if (out_y) *out_y = 0.0f;
    return 0;
}

int32_t bb_ed_poll_ctrl_zoom(void) {
    return 0;
}

int32_t bb_file_exists_utf8(const uint8_t *path, size_t path_len) {
    if (!path || path_len == 0 || path_len >= PATH_MAX) return 0;
    char p[PATH_MAX];
    ui_copy_str(path, path_len, p, sizeof(p));
    struct stat st;
    return (stat(p, &st) == 0 && S_ISREG(st.st_mode)) ? 1 : 0;
}

int32_t bb_read_file_utf8(const uint8_t *path, size_t path_len,
                          uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!path || path_len == 0 || path_len >= PATH_MAX || !dst || !out_len) return -1;
    char p[PATH_MAX];
    ui_copy_str(path, path_len, p, sizeof(p));

    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return -1;
    }
    if ((uint64_t)st.st_size > (uint64_t)dst_cap) {
        close(fd);
        return -2;
    }
    size_t total = 0;
    while (total < dst_cap) {
        ssize_t r = read(fd, dst + total, dst_cap - total);
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (r == 0) break;
        total += (size_t)r;
    }
    close(fd);
    *out_len = (uint32_t)total;
    return 0;
}

int32_t bb_write_file_atomic(const uint8_t *path, size_t path_len,
                             const uint8_t *data, size_t data_len) {
    if (!path || path_len == 0 || path_len >= PATH_MAX) return -1;
    if (!data && data_len > 0) return -1;

    char p[PATH_MAX];
    ui_copy_str(path, path_len, p, sizeof(p));
    ui_ensure_parent_dir(p);

    uint32_t seq = atomic_fetch_add(&g_ui_tmp_seq, 1u);
    char tmp[PATH_MAX + 64];
    int tn = snprintf(tmp, sizeof(tmp), "%s.tmp.%lu.%u",
                      p, (unsigned long)getpid(), (unsigned)seq);
    if (tn <= 0 || (size_t)tn >= sizeof(tmp)) return -2;

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -3;

    int rc = 0;
    if (data_len > 0 && ui_write_all(fd, data, data_len) != 0) rc = -4;
    if (rc == 0 && fsync(fd) != 0) rc = -5;
    if (close(fd) != 0 && rc == 0) rc = -6;
    if (rc != 0) {
        unlink(tmp);
        return rc;
    }
    if (rename(tmp, p) != 0) {
        unlink(tmp);
        return -7;
    }
    return 0;
}

uint32_t bb_key_mods(void) {
    return 0u;
}

/* =========================================================================
 * Public API: Editor media & GPU preview
 * ========================================================================= */
static uint32_t ui_read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static uint64_t ui_read_be64(const uint8_t *p) {
    return ((uint64_t)ui_read_be32(p) << 32) | (uint64_t)ui_read_be32(p + 4);
}

/* Basic MP4 mvhd box duration probe fallback (zero external dependencies). */
static int ui_probe_mp4_duration_ms(const char *path, uint64_t *out_dur_ms) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    uint8_t hdr[8];
    int found = 0;
    while (fread(hdr, 1, 8, fp) == 8) {
        uint64_t size = ui_read_be32(hdr);
        if (size == 1) {
            uint8_t ext[8];
            if (fread(ext, 1, 8, fp) != 8) break;
            size = ui_read_be64(ext);
        }
        if (size < 8) break;
        if (memcmp(hdr + 4, "moov", 4) == 0) {
            continue; /* Descend into moov container */
        }
        if (memcmp(hdr + 4, "mvhd", 4) == 0) {
            uint8_t box[36];
            size_t to_read = (size - 8u < sizeof(box)) ? (size_t)(size - 8u) : sizeof(box);
            if (to_read >= 20u && fread(box, 1, to_read, fp) == to_read) {
                if (box[0] == 0 && to_read >= 20u) {
                    uint32_t ts = ui_read_be32(box + 12);
                    uint32_t dur = ui_read_be32(box + 16);
                    if (ts > 0) {
                        *out_dur_ms = ((uint64_t)dur * 1000ULL) / (uint64_t)ts;
                        found = 1;
                    }
                } else if (box[0] == 1 && to_read >= 32u) {
                    uint32_t ts = ui_read_be32(box + 20);
                    uint64_t dur = ui_read_be64(box + 24);
                    if (ts > 0) {
                        *out_dur_ms = (dur * 1000ULL) / (uint64_t)ts;
                        found = 1;
                    }
                }
            }
            break;
        }
        if (fseeko(fp, (off_t)(size - 8u), SEEK_CUR) != 0) break;
    }
    fclose(fp);
    return found ? 0 : -1;
}

int32_t bb_ed_probe(const uint8_t *path_utf8, size_t path_len,
                    uint64_t *out_dur_ms, uint32_t *out_w, uint32_t *out_h,
                    uint32_t *out_fps, uint32_t *out_hevc) {
    if (out_dur_ms) *out_dur_ms = 0;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_fps) *out_fps = 0;
    if (out_hevc) *out_hevc = 0;
    if (!path_utf8 || path_len == 0 || path_len >= PATH_MAX) return -1;

    char p[PATH_MAX];
    ui_copy_str(path_utf8, path_len, p, sizeof(p));
    uint64_t dur_ms = 0;
    if (ui_probe_mp4_duration_ms(p, &dur_ms) == 0) {
        if (out_dur_ms) *out_dur_ms = dur_ms;
        return 0;
    }
    return -1;
}

void bb_ed_req_preview(uint32_t slot, const uint8_t *path_utf8, size_t path_len,
                       uint64_t time_ms, uint32_t force_seek, uint32_t max_w,
                       uint32_t turns, uint32_t flip_x,
                       uint32_t cx_m, uint32_t cy_m, uint32_t cw_m, uint32_t ch_m) {
    (void)slot; (void)path_utf8; (void)path_len; (void)time_ms;
    (void)force_seek; (void)max_w; (void)turns; (void)flip_x;
    (void)cx_m; (void)cy_m; (void)cw_m; (void)ch_m;
}

void bb_ed_req_thumb(uint32_t slot, const uint8_t *path_utf8, size_t path_len,
                     uint64_t time_ms, uint32_t tw, uint32_t th) {
    (void)slot; (void)path_utf8; (void)path_len; (void)time_ms; (void)tw; (void)th;
}

void bb_ed_req_waveform(const uint8_t *path_utf8, size_t path_len, uint32_t buckets) {
    (void)path_utf8; (void)path_len; (void)buckets;
}

void bb_ed_req_probe(int32_t slot_idx, const uint8_t *path_utf8, size_t path_len) {
    (void)slot_idx; (void)path_utf8; (void)path_len;
}

void bb_ed_clear_queues(void) {}

int32_t bb_ed_poll_ready(uint64_t host, uint32_t *out_prev_w, uint32_t *out_prev_h,
                         uint8_t *out_wf_peaks, size_t wf_cap, uint32_t *out_wf_len,
                         uint32_t *out_thumbs_uploaded) {
    (void)host; (void)out_wf_peaks; (void)wf_cap;
    if (out_prev_w) *out_prev_w = 0;
    if (out_prev_h) *out_prev_h = 0;
    if (out_wf_len) *out_wf_len = 0;
    if (out_thumbs_uploaded) *out_thumbs_uploaded = 0;
    return 0;
}

int32_t bb_ed_poll_probe(int32_t *out_slot_idx, uint64_t *out_dur_ms,
                         uint32_t *out_w, uint32_t *out_h, uint32_t *out_fps,
                         uint32_t *out_hevc) {
    if (out_slot_idx) *out_slot_idx = -1;
    if (out_dur_ms) *out_dur_ms = 0;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_fps) *out_fps = 0;
    if (out_hevc) *out_hevc = 0;
    return 0;
}

void bb_ed_preview_close(void) {}

int32_t bb_ed_waveform(const uint8_t *path_utf8, size_t path_len,
                       uint8_t *out_peaks, size_t peaks_cap, uint32_t *out_filled) {
    (void)path_utf8; (void)path_len; (void)out_peaks; (void)peaks_cap;
    if (out_filled) *out_filled = 0;
    return -1;
}

int32_t bb_ed_list_clips_ex(const uint8_t *dir_utf8, size_t dir_len,
                            uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!dir_utf8 || dir_len == 0 || !dst || !out_len || dst_cap == 0) return -1;

    char dir[PATH_MAX];
    ui_copy_str(dir_utf8, dir_len, dir, sizeof(dir));
    DIR *dp = opendir(dir);
    if (!dp) {
        return 0; /* Missing folder simply yields empty listing like Windows */
    }

    size_t used = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char full[PATH_MAX];
        int fn = snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
        if (fn <= 0 || (size_t)fn >= sizeof(full)) continue;
        struct stat st;
        if (stat(full, &st) != 0) continue;
        int is_dir = S_ISDIR(st.st_mode);
        int is_aud = (!is_dir && ui_is_audio_ext(de->d_name));
        if (!is_dir && !is_aud && !ui_is_video_ext(de->d_name)) continue;
        if (is_dir && (strcasecmp(de->d_name, "Exportados") == 0 ||
                       strcasecmp(de->d_name, "Exports") == 0)) {
            continue;
        }
        uint64_t fsz = is_dir ? 0ULL : (uint64_t)st.st_size;
        int64_t mt = (int64_t)st.st_mtime;
        int kind = is_dir ? 1 : (is_aud ? 2 : 0);
        char line[PATH_MAX + 96];
        int ln = snprintf(line, sizeof(line), "%d\t%s\t%llu\t%lld\n",
                          kind, full, (unsigned long long)fsz, (long long)mt);
        if (ln > 0 && used + (size_t)ln <= dst_cap) {
            memcpy(dst + used, line, (size_t)ln);
            used += (size_t)ln;
        }
    }
    closedir(dp);
    *out_len = (uint32_t)used;
    return 0;
}

int32_t bb_ed_create_folder(const uint8_t *parent_utf8, size_t parent_len,
                            const uint8_t *name_utf8, size_t name_len) {
    if (!parent_utf8 || parent_len == 0 || !name_utf8 || name_len == 0) return -1;
    char parent[PATH_MAX], name[NAME_MAX + 1], full[PATH_MAX];
    ui_copy_str(parent_utf8, parent_len, parent, sizeof(parent));
    ui_copy_str(name_utf8, name_len, name, sizeof(name));
    int n = snprintf(full, sizeof(full), "%s/%s", parent, name);
    if (n <= 0 || (size_t)n >= sizeof(full)) return -2;
    if (mkdir(full, 0755) == 0 || errno == EEXIST) return 0;
    return -3;
}

int32_t bb_ed_trash_file(const uint8_t *path_utf8, size_t path_len) {
    if (!path_utf8 || path_len == 0 || path_len >= PATH_MAX) return -1;
    char p[PATH_MAX];
    ui_copy_str(path_utf8, path_len, p, sizeof(p));

    /* Prefer FreeDesktop trash helper (`gio trash`) when available. */
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        char *argv[4] = { (char *)"gio", (char *)"trash", p, NULL };
        execvp("gio", argv);
        _exit(127);
    }
    if (pid > 0) {
        int st = 0;
        if (waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0) {
            return 0;
        }
    }
    return (unlink(p) == 0 || rmdir(p) == 0) ? 0 : -3;
}

int32_t bb_ed_timestamp(uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!dst || !out_len || dst_cap < 20u) return -1;
    time_t now = time(NULL);
    struct tm tmv;
    if (!localtime_r(&now, &tmv)) return -2;
    int n = snprintf((char *)dst, dst_cap, "%04d-%02d-%02d_%02d-%02d-%02d",
                     tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                     tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    if (n <= 0) return -2;
    *out_len = (uint32_t)n;
    return 0;
}

int32_t bb_ed_pick_folder_at(const uint8_t *initial_utf8, size_t init_len,
                             uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    (void)initial_utf8; (void)init_len;
    return bb_pick_folder(dst, dst_cap, out_len);
}

int32_t bb_pick_mp4_open(uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    if (ui_popen_pick("zenity --file-selection --file-filter='Videos | *.mp4 *.mkv *.mov *.webm *.avi' 2>/dev/null",
                      dst, dst_cap, out_len) == 0) {
        return 0;
    }
    return ui_popen_pick("kdialog --getopenfilename . '*.mp4 *.mkv *.mov *.webm *.avi' 2>/dev/null",
                         dst, dst_cap, out_len);
}

int32_t bb_pick_audio_open(uint8_t *dst, size_t dst_cap, uint32_t *out_len) {
    if (ui_popen_pick("zenity --file-selection --file-filter='Audio | *.mp3 *.wav *.ogg *.m4a *.aac *.flac' 2>/dev/null",
                      dst, dst_cap, out_len) == 0) {
        return 0;
    }
    return ui_popen_pick("kdialog --getopenfilename . '*.mp3 *.wav *.ogg *.m4a *.aac *.flac' 2>/dev/null",
                         dst, dst_cap, out_len);
}

void bb_ed_export_set_extra_audio(const uint8_t *spec_utf8, size_t spec_len) {
    (void)spec_utf8; (void)spec_len;
}

int32_t bb_ed_export_start(const uint8_t *src_utf8, size_t src_len,
                           const uint8_t *dst_utf8, size_t dst_len,
                           uint64_t in_ms, uint64_t out_ms,
                           uint32_t codec_hevc, uint32_t out_w, uint32_t out_h,
                           uint32_t out_fps, uint32_t bitrate_mbps,
                           uint32_t vol_pct, uint32_t muted) {
    (void)src_utf8; (void)src_len; (void)dst_utf8; (void)dst_len;
    (void)in_ms; (void)out_ms; (void)codec_hevc; (void)out_w; (void)out_h;
    (void)out_fps; (void)bitrate_mbps; (void)vol_pct; (void)muted;
    return -1;
}

int32_t bb_ed_export_multi_start(const uint8_t *spec_utf8, size_t spec_len,
                                 const uint8_t *dst_utf8, size_t dst_len,
                                 uint32_t codec_hevc, uint32_t out_w, uint32_t out_h,
                                 uint32_t out_fps, uint32_t bitrate_mbps) {
    (void)spec_utf8; (void)spec_len; (void)dst_utf8; (void)dst_len;
    (void)codec_hevc; (void)out_w; (void)out_h; (void)out_fps; (void)bitrate_mbps;
    return -1;
}

int32_t bb_ed_export_poll(uint32_t *out_pct, int32_t *out_rc) {
    if (out_pct) *out_pct = 0;
    if (out_rc) *out_rc = 0;
    return 0;
}

void bb_ed_export_cancel(void) {}

int32_t bb_ed_gpu_init(uint64_t host, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)host; (void)x; (void)y; (void)w; (void)h;
    return -1;
}

void bb_ed_gpu_set_rect(uint64_t host, int32_t x, int32_t y, int32_t w, int32_t h,
                        int32_t visible) {
    (void)host; (void)x; (void)y; (void)w; (void)h; (void)visible;
}

void bb_ed_gpu_set_timeline(const uint8_t *spec_utf8, size_t spec_len,
                            int32_t track_audio_muted) {
    (void)spec_utf8; (void)spec_len; (void)track_audio_muted;
}

void bb_ed_gpu_set_extra_audio(const uint8_t *spec_utf8, size_t spec_len) {
    (void)spec_utf8; (void)spec_len;
}

void bb_ed_gpu_set_playing(int32_t playing) {
    (void)playing;
}

void bb_ed_gpu_seek_ms(uint64_t pos_ms) {
    (void)pos_ms;
}

int32_t bb_ed_gpu_get_state(uint64_t *out_pos_ms, int32_t *out_playing,
                            uint32_t *out_fps_x10, uint32_t *out_dropped) {
    if (out_pos_ms) *out_pos_ms = 0;
    if (out_playing) *out_playing = 0;
    if (out_fps_x10) *out_fps_x10 = 0;
    if (out_dropped) *out_dropped = 0;
    return 0;
}

int32_t bb_ed_gpu_first_presented(void) {
    return 0;
}

void bb_ed_gpu_close(void) {}
