#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_capture.h"
#include "tr_capture_backend.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "linux-dmabuf-unstable-v1-client-protocol.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"

#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

/* DRM FourCC codes */
#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ARGB8888 TR_FOURCC('A', 'R', '2', '4')
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')

#define TR_MAX_OUTPUTS 16
#define TR_SETTLE_STEPS 6
#define TR_BUF_SLOTS 3

#define TR_GBM_BO_USE_RENDERING (1U << 2)
#define TR_GBM_BO_USE_LINEAR    (1U << 4)

struct gbm_device;
struct gbm_bo;

typedef struct gbm_device *(*pfn_gbm_create_device)(int fd);
typedef void (*pfn_gbm_device_destroy)(struct gbm_device *gbm);
typedef struct gbm_bo *(*pfn_gbm_bo_create)(struct gbm_device *gbm, uint32_t width,
                                            uint32_t height, uint32_t format, uint32_t flags);
typedef void (*pfn_gbm_bo_destroy)(struct gbm_bo *bo);
typedef int (*pfn_gbm_bo_get_fd)(struct gbm_bo *bo);
typedef uint32_t (*pfn_gbm_bo_get_stride)(struct gbm_bo *bo);
typedef uint32_t (*pfn_gbm_bo_get_offset)(struct gbm_bo *bo, int plane);
typedef uint64_t (*pfn_gbm_bo_get_modifier)(struct gbm_bo *bo);

typedef struct {
    void                   *so;
    pfn_gbm_create_device   create_device;
    pfn_gbm_device_destroy  device_destroy;
    pfn_gbm_bo_create       bo_create;
    pfn_gbm_bo_destroy      bo_destroy;
    pfn_gbm_bo_get_fd       bo_get_fd;
    pfn_gbm_bo_get_stride   bo_get_stride;
    pfn_gbm_bo_get_offset   bo_get_offset;
    pfn_gbm_bo_get_modifier bo_get_modifier;
} gbm_libs_t;

static const int k_settle_intervals_ms[TR_SETTLE_STEPS] = {35, 50, 70, 95, 120, 150};
static atomic_uint_fast64_t g_next_dmabuf_id = 1;
static pthread_mutex_t g_cursor_hide_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_cursor_hide_refs = 0;

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)ts.tv_nsec / 1000LL;
}

static uint32_t wl_shm_to_drm_format(uint32_t wl_fmt) {
    switch (wl_fmt) {
        case WL_SHM_FORMAT_ARGB8888:
            return TR_DRM_FORMAT_ARGB8888;
        case WL_SHM_FORMAT_XRGB8888:
            return TR_DRM_FORMAT_XRGB8888;
        case WL_SHM_FORMAT_ABGR8888:
            return TR_DRM_FORMAT_ABGR8888;
        case WL_SHM_FORMAT_XBGR8888:
            return TR_DRM_FORMAT_XBGR8888;
        default:
            return wl_fmt;
    }
}

/* =========================================================================
 * hyprctl Subprocess Helper & JSON Monitor Parser
 * ========================================================================= */

static int run_hyprctl(char *const argv[], char **out_buf, size_t *out_len) {
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }

    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execvp("hyprctl", argv);
        _exit(127);
    }

    close(pipefd[1]);

    size_t cap = 4096;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        close(pipefd[0]);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        return -1;
    }

    for (;;) {
        if (len + 1024 >= cap) {
            if (cap >= 1024 * 1024) {
                break;
            }
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) {
                free(buf);
                close(pipefd[0]);
                int st = 0;
                while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
                return -1;
            }
            buf = nb;
        }
        ssize_t n = read(pipefd[0], buf + len, cap - len - 1);
        if (n > 0) {
            len += (size_t)n;
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
    close(pipefd[0]);
    buf[len] = '\0';

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

    if (out_buf) {
        *out_buf = buf;
    } else {
        free(buf);
    }
    if (out_len) {
        *out_len = len;
    }

    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static const char *skip_ws(const char *p) {
    while (*p && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
        p++;
    }
    return p;
}

static const char *parse_json_string(const char *p, char *dst, size_t cap) {
    if (*p != '"') {
        return NULL;
    }
    p++;
    size_t pos = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            char esc = *p++;
            switch (esc) {
                case '"':  c = '"'; break;
                case '\\': c = '\\'; break;
                case '/':  c = '/'; break;
                case 'n':  c = '\n'; break;
                case 'r':  c = '\r'; break;
                case 't':  c = '\t'; break;
                default:   c = esc; break;
            }
        }
        if (dst && cap > 0 && pos + 1 < cap) {
            dst[pos++] = c;
        }
    }
    if (dst && cap > 0) {
        dst[pos] = '\0';
    }
    return (*p == '"') ? (p + 1) : NULL;
}

static const char *skip_json_value(const char *p) {
    p = skip_ws(p);
    if (*p == '"') {
        return parse_json_string(p, NULL, 0);
    }
    if (*p == '{' || *p == '[') {
        char open = *p;
        char close_ch = (open == '{') ? '}' : ']';
        int depth = 1;
        p++;
        while (*p && depth > 0) {
            if (*p == '"') {
                p = parse_json_string(p, NULL, 0);
                if (!p) {
                    return NULL;
                }
                continue;
            }
            if (*p == open) {
                depth++;
            } else if (*p == close_ch) {
                depth--;
            }
            p++;
        }
        return (depth == 0) ? p : NULL;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p)) {
        p++;
    }
    return p;
}

static int hypr_list_displays(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) {
        return -1;
    }

    char *argv[] = {"hyprctl", "-j", "monitors", NULL};
    char *json = NULL;
    size_t json_len = 0;
    if (run_hyprctl(argv, &json, &json_len) != 0 || !json) {
        free(json);
        return -1;
    }

    int count = 0;
    bool any_primary = false;
    const char *p = skip_ws(json);
    if (*p != '[') {
        free(json);
        return -1;
    }
    p++;

    while (*p && count < max_out) {
        p = skip_ws(p);
        if (*p == ']') {
            break;
        }
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p != '{') {
            break;
        }
        p++;

        tr_display_t disp;
        memset(&disp, 0, sizeof(disp));
        disp.scale = 1.0f;
        char mon_name[64] = {0};
        char mon_desc[128] = {0};
        bool disabled = false;

        while (*p) {
            p = skip_ws(p);
            if (*p == '}') {
                p++;
                break;
            }
            if (*p == ',') {
                p++;
                continue;
            }

            char key[64] = {0};
            p = parse_json_string(p, key, sizeof(key));
            if (!p) {
                break;
            }
            p = skip_ws(p);
            if (*p != ':') {
                break;
            }
            p = skip_ws(p + 1);

            if (strcmp(key, "name") == 0 && *p == '"') {
                p = parse_json_string(p, mon_name, sizeof(mon_name));
            } else if (strcmp(key, "description") == 0 && *p == '"') {
                p = parse_json_string(p, mon_desc, sizeof(mon_desc));
            } else if (strcmp(key, "x") == 0) {
                char *end = NULL;
                disp.x = (int32_t)strtol(p, &end, 10);
                p = end;
            } else if (strcmp(key, "y") == 0) {
                char *end = NULL;
                disp.y = (int32_t)strtol(p, &end, 10);
                p = end;
            } else if (strcmp(key, "width") == 0) {
                char *end = NULL;
                disp.width = (int32_t)strtol(p, &end, 10);
                p = end;
            } else if (strcmp(key, "height") == 0) {
                char *end = NULL;
                disp.height = (int32_t)strtol(p, &end, 10);
                p = end;
            } else if (strcmp(key, "refreshRate") == 0) {
                char *end = NULL;
                double hz = strtod(p, &end);
                disp.refresh_hz = (int32_t)lround(hz);
                p = end;
            } else if (strcmp(key, "scale") == 0) {
                char *end = NULL;
                disp.scale = (float)strtod(p, &end);
                p = end;
            } else if (strcmp(key, "focused") == 0) {
                if (strncmp(p, "true", 4) == 0) {
                    disp.primary = true;
                    p += 4;
                } else if (strncmp(p, "false", 5) == 0) {
                    disp.primary = false;
                    p += 5;
                } else {
                    p = skip_json_value(p);
                }
            } else if (strcmp(key, "disabled") == 0) {
                if (strncmp(p, "true", 4) == 0) {
                    disabled = true;
                    p += 4;
                } else if (strncmp(p, "false", 5) == 0) {
                    disabled = false;
                    p += 5;
                } else {
                    p = skip_json_value(p);
                }
            } else {
                p = skip_json_value(p);
            }

            if (!p) {
                break;
            }
        }

        if (!disabled && mon_name[0] != '\0' && disp.width > 0 && disp.height > 0) {
            snprintf(disp.id, sizeof(disp.id), "%s", mon_name);
            snprintf(disp.name, sizeof(disp.name), "%s",
                     mon_desc[0] ? mon_desc : mon_name);
            disp.headless = (strcmp(mon_name, "TAILREMOTE") == 0);
            if (disp.primary) {
                any_primary = true;
            }
            out[count++] = disp;
        }
    }

    if (count > 0 && !any_primary) {
        out[0].primary = true;
    }

    free(json);
    return count;
}

static int hypr_ensure_headless(int width, int height, int fps, float scale,
                               char *out_name, size_t out_cap) {
    if (width <= 0)  width = 1920;
    if (height <= 0) height = 1080;
    if (fps <= 0)    fps = 60;
    if (scale <= 0.0f) scale = 1.0f;

    const char *mon_name = "TAILREMOTE";
    tr_display_t list[TR_MAX_OUTPUTS];
    int n = hypr_list_displays(list, TR_MAX_OUTPUTS);
    bool exists = false;
    for (int i = 0; i < n; i++) {
        if (strcmp(list[i].id, mon_name) == 0) {
            exists = true;
            break;
        }
    }

    if (!exists) {
        char *create_argv[] = {"hyprctl", "output", "create", "headless", "TAILREMOTE", NULL};
        if (run_hyprctl(create_argv, NULL, NULL) != 0) {
            fprintf(stderr, "[capture] hyprctl output create headless TAILREMOTE failed\n");
            return -1;
        }
    }

    char rule[128];
    snprintf(rule, sizeof(rule), "%s,%dx%d@%d,auto,%.2f",
             mon_name, width, height, fps, (double)scale);
    char *mode_argv[] = {"hyprctl", "keyword", "monitor", rule, NULL};
    char *mode_out = NULL;
    size_t mode_out_len = 0;
    int mode_rc = run_hyprctl(mode_argv, &mode_out, &mode_out_len);
    bool need_lua = (mode_rc != 0) ||
                    (mode_out && strstr(mode_out, "unknown request") != NULL);
    free(mode_out);

    if (need_lua) {
        char lua_expr[256];
        snprintf(lua_expr, sizeof(lua_expr),
                 "hl.monitor({output = \"%s\", mode = \"%dx%d@%d\", position = \"auto\", scale = %.2f})",
                 mon_name, width, height, fps, (double)scale);
        char *eval_argv[] = {"hyprctl", "eval", lua_expr, NULL};
        if (run_hyprctl(eval_argv, NULL, NULL) != 0) {
            fprintf(stderr, "[capture] hyprctl eval '%s' failed\n", lua_expr);
            return -1;
        }
    }

    /* Wait up to 1s for Hyprland to publish the headless output with the requested mode */
    for (int attempt = 0; attempt < 20; attempt++) {
        n = hypr_list_displays(list, TR_MAX_OUTPUTS);
        for (int i = 0; i < n; i++) {
            float ds = list[i].scale - scale;
            if (strcmp(list[i].id, mon_name) == 0 &&
                list[i].width == width && list[i].height == height &&
                ds > -0.05f && ds < 0.05f) {
                if (out_name && out_cap > 0) {
                    snprintf(out_name, out_cap, "%s", mon_name);
                }
                return 0;
            }
        }
        usleep(50000);
    }

    fprintf(stderr, "[capture] timed out waiting for %s %dx%d@%.2f\n",
            mon_name, width, height, (double)scale);
    return -1;
}

static int hypr_remove_headless(const char *name) {
    const char *target = (name && name[0]) ? name : "TAILREMOTE";
    char target_copy[64];
    snprintf(target_copy, sizeof(target_copy), "%s", target);
    char *argv[] = {"hyprctl", "output", "remove", target_copy, NULL};
    return run_hyprctl(argv, NULL, NULL);
}

static bool is_headless_display_id(const char *display_id) {
    return display_id && strcmp(display_id, "TAILREMOTE") == 0;
}

static void hypr_set_cursor_invisible(bool invisible) {
    char *kw_argv[] = {"hyprctl", "keyword", "cursor:invisible",
                       invisible ? "true" : "false", NULL};
    char *kw_out = NULL;
    size_t kw_out_len = 0;
    int kw_rc = run_hyprctl(kw_argv, &kw_out, &kw_out_len);
    bool need_lua = (kw_rc != 0) ||
                    (kw_out && strstr(kw_out, "unknown request") != NULL);
    free(kw_out);

    if (need_lua) {
        char *eval_argv[] = {
            "hyprctl", "eval",
            invisible ? "hl.config({cursor = {invisible = true}})"
                      : "hl.config({cursor = {invisible = false}})",
            NULL
        };
        (void)run_hyprctl(eval_argv, NULL, NULL);
    }
}

/* =========================================================================
 * Wayland zwlr_screencopy_manager_v1 Double-Buffered SHM Capture
 * ========================================================================= */

typedef struct {
    struct wl_output *output;
    uint32_t          global_name;
    char              name[64];
    int               refresh_hz;
} wl_output_entry_t;

typedef struct {
    int               fd;
    uint8_t          *data;
    size_t            size;
    uint32_t          width;
    uint32_t          height;
    uint32_t          stride;
    uint32_t          wl_format;
    uint32_t          drm_format;
    struct wl_buffer *wl_buf;
} shm_buf_t;

typedef struct {
    struct gbm_bo    *bo;
    int               fd;
    uint32_t          width;
    uint32_t          height;
    uint32_t          stride;
    uint32_t          offset;
    uint32_t          drm_format;
    uint64_t          modifier;
    uint64_t          id;
    struct wl_buffer *wl_buf;
} dmabuf_buf_t;

struct tr_capture {
    char         display_id[64];
    int          target_fps;
    tr_frame_cb  on_frame;
    tr_cursor_cb on_cursor;
    void        *userdata;

    pthread_t    thread;
    bool         started;
    atomic_bool  active;
    atomic_bool  is_headless;
    bool         cursor_hidden_acquired;
    atomic_bool  stop_req;
    atomic_bool  settle_req;
    atomic_bool  show_cursor;
    atomic_bool  cursor_dirty;
    atomic_bool  dmabuf_disabled;
    int          wake_fd;

    /* Wayland objects (capture thread only) */
    struct wl_display                  *dpy;
    struct wl_registry                 *registry;
    struct wl_compositor               *compositor;
    struct zwp_idle_inhibit_manager_v1 *idle_inhibit_mgr;
    struct wl_surface                  *idle_surface;
    struct zwp_idle_inhibitor_v1       *idle_inhibitor;
    struct wl_shm                      *shm;
    struct zwp_linux_dmabuf_v1         *linux_dmabuf;
    uint32_t                            dmabuf_ver;
    struct zwlr_screencopy_manager_v1  *screencopy_mgr;
    uint32_t                            screencopy_ver;

    gbm_libs_t         gbm;
    int                drm_fd;
    struct gbm_device *gbm_dev;

    wl_output_entry_t outputs[TR_MAX_OUTPUTS];
    int               output_count;
    struct wl_output *target_output;
    int               monitor_hz;

    shm_buf_t    bufs[TR_BUF_SLOTS];
    dmabuf_buf_t dmabufs[TR_BUF_SLOTS];
    uint8_t     *flip_bufs[TR_BUF_SLOTS];
    size_t       flip_caps[TR_BUF_SLOTS];
    int          capture_idx;
    bool         active_is_dmabuf;

    pthread_t       worker_thread;
    bool            worker_started;
    pthread_mutex_t mb_mu;
    pthread_cond_t  mb_cv;
    bool            mb_stop;
    bool            mb_has_frame;
    bool            mb_has_new;
    bool            mb_is_settle;
    bool            mb_is_dmabuf;
    bool            mb_was_flipped;
    int             mb_idx;
    int             worker_idx;
    int64_t         mb_pts_us;

    struct zwlr_screencopy_frame_v1 *active_frame;
    bool     use_damage_next;
    bool     got_shm_info;
    uint32_t shm_fmt;
    uint32_t shm_w;
    uint32_t shm_h;
    uint32_t shm_stride;
    bool     got_dmabuf_info;
    uint32_t dmabuf_fmt;
    uint32_t dmabuf_w;
    uint32_t dmabuf_h;
    uint32_t frame_flags;
    bool     frame_done;
    bool     frame_failed;
};

static void shm_buf_destroy(shm_buf_t *b) {
    if (b->wl_buf) {
        wl_buffer_destroy(b->wl_buf);
        b->wl_buf = NULL;
    }
    if (b->data && b->data != MAP_FAILED) {
        munmap(b->data, b->size);
        b->data = NULL;
    }
    if (b->fd >= 0) {
        close(b->fd);
        b->fd = -1;
    }
    b->size       = 0;
    b->width      = 0;
    b->height     = 0;
    b->stride     = 0;
    b->wl_format  = 0;
    b->drm_format = 0;
}

static int shm_buf_ensure(struct wl_shm *shm, shm_buf_t *b,
                          uint32_t w, uint32_t h, uint32_t stride, uint32_t wl_fmt) {
    if (b->wl_buf && b->width == w && b->height == h &&
        b->stride == stride && b->wl_format == wl_fmt) {
        return 0;
    }

    shm_buf_destroy(b);

    size_t size = (size_t)stride * (size_t)h;
    if (size == 0) {
        return -1;
    }

    int fd = memfd_create("tailremote-shm", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (ftruncate(fd, (off_t)size) != 0) {
        close(fd);
        return -1;
    }

    uint8_t *data = (uint8_t *)mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        close(fd);
        return -1;
    }

    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
    if (!pool) {
        munmap(data, size);
        close(fd);
        return -1;
    }

    struct wl_buffer *wl_buf = wl_shm_pool_create_buffer(
        pool, 0, (int32_t)w, (int32_t)h, (int32_t)stride, wl_fmt);
    wl_shm_pool_destroy(pool);

    if (!wl_buf) {
        munmap(data, size);
        close(fd);
        return -1;
    }

    b->fd         = fd;
    b->data       = data;
    b->size       = size;
    b->width      = w;
    b->height     = h;
    b->stride     = stride;
    b->wl_format  = wl_fmt;
    b->drm_format = wl_shm_to_drm_format(wl_fmt);
    b->wl_buf     = wl_buf;
    return 0;
}

static bool is_supported_dmabuf_format(uint32_t fmt) {
    return fmt == TR_DRM_FORMAT_ARGB8888 || fmt == TR_DRM_FORMAT_XRGB8888 ||
           fmt == TR_DRM_FORMAT_ABGR8888 || fmt == TR_DRM_FORMAT_XBGR8888;
}

static bool drm_render_node_is_nvidia(int render_idx) {
    char sysfs_path[128];
    snprintf(sysfs_path, sizeof(sysfs_path),
             "/sys/class/drm/renderD%d/device/vendor", render_idx);
    FILE *f = fopen(sysfs_path, "r");
    if (!f) {
        return false;
    }
    char buf[32];
    bool is_nv = false;
    if (fgets(buf, sizeof(buf), f)) {
        if (strtoul(buf, NULL, 0) == 0x10deUL) {
            is_nv = true;
        }
    }
    fclose(f);
    return is_nv;
}

static bool gbm_init_device(tr_capture_t *cap) {
    memset(&cap->gbm, 0, sizeof(cap->gbm));
    cap->drm_fd = -1;
    cap->gbm_dev = NULL;

    cap->gbm.so = dlopen("libgbm.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!cap->gbm.so) {
        return false;
    }
    cap->gbm.create_device   = (pfn_gbm_create_device)dlsym(cap->gbm.so, "gbm_create_device");
    cap->gbm.device_destroy  = (pfn_gbm_device_destroy)dlsym(cap->gbm.so, "gbm_device_destroy");
    cap->gbm.bo_create       = (pfn_gbm_bo_create)dlsym(cap->gbm.so, "gbm_bo_create");
    cap->gbm.bo_destroy      = (pfn_gbm_bo_destroy)dlsym(cap->gbm.so, "gbm_bo_destroy");
    cap->gbm.bo_get_fd       = (pfn_gbm_bo_get_fd)dlsym(cap->gbm.so, "gbm_bo_get_fd");
    cap->gbm.bo_get_stride   = (pfn_gbm_bo_get_stride)dlsym(cap->gbm.so, "gbm_bo_get_stride");
    cap->gbm.bo_get_offset   = (pfn_gbm_bo_get_offset)dlsym(cap->gbm.so, "gbm_bo_get_offset");
    cap->gbm.bo_get_modifier = (pfn_gbm_bo_get_modifier)dlsym(cap->gbm.so, "gbm_bo_get_modifier");

    if (!cap->gbm.create_device || !cap->gbm.device_destroy ||
        !cap->gbm.bo_create || !cap->gbm.bo_destroy ||
        !cap->gbm.bo_get_fd || !cap->gbm.bo_get_stride) {
        dlclose(cap->gbm.so);
        memset(&cap->gbm, 0, sizeof(cap->gbm));
        return false;
    }

    for (int idx = 128; idx <= 135; idx++) {
        if (drm_render_node_is_nvidia(idx)) {
            continue;
        }
        char dev_path[64];
        snprintf(dev_path, sizeof(dev_path), "/dev/dri/renderD%d", idx);
        int fd = open(dev_path, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        struct gbm_device *dev = cap->gbm.create_device(fd);
        if (dev) {
            cap->drm_fd  = fd;
            cap->gbm_dev = dev;
            return true;
        }
        close(fd);
    }

    dlclose(cap->gbm.so);
    memset(&cap->gbm, 0, sizeof(cap->gbm));
    return false;
}

static void dmabuf_buf_destroy(tr_capture_t *cap, dmabuf_buf_t *b) {
    if (b->wl_buf) {
        wl_buffer_destroy(b->wl_buf);
        b->wl_buf = NULL;
    }
    if (b->fd >= 0) {
        close(b->fd);
        b->fd = -1;
    }
    if (b->bo && cap->gbm.bo_destroy) {
        cap->gbm.bo_destroy(b->bo);
        b->bo = NULL;
    }
    b->width      = 0;
    b->height     = 0;
    b->stride     = 0;
    b->offset     = 0;
    b->drm_format = 0;
    b->modifier   = 0;
    b->id         = 0;
}

typedef struct {
    struct wl_buffer *wl_buf;
    bool              done;
    bool              failed;
} dmabuf_create_state_t;

static void dmabuf_params_created(void *data, struct zwp_linux_buffer_params_v1 *params,
                                  struct wl_buffer *buffer) {
    (void)params;
    dmabuf_create_state_t *st = (dmabuf_create_state_t *)data;
    st->wl_buf = buffer;
    st->done   = true;
}

static void dmabuf_params_failed(void *data, struct zwp_linux_buffer_params_v1 *params) {
    (void)params;
    dmabuf_create_state_t *st = (dmabuf_create_state_t *)data;
    st->failed = true;
    st->done   = true;
}

static const struct zwp_linux_buffer_params_v1_listener k_dmabuf_params_listener = {
    .created = dmabuf_params_created,
    .failed  = dmabuf_params_failed,
};

static int dmabuf_buf_ensure(tr_capture_t *cap, dmabuf_buf_t *b,
                             uint32_t w, uint32_t h, uint32_t drm_fmt) {
    if (b->wl_buf && b->width == w && b->height == h && b->drm_format == drm_fmt) {
        return 0;
    }

    dmabuf_buf_destroy(cap, b);

    if (!cap->gbm_dev || !cap->linux_dmabuf || cap->dmabuf_ver < 1 || w == 0 || h == 0) {
        return -1;
    }

    struct gbm_bo *bo = cap->gbm.bo_create(cap->gbm_dev, w, h, drm_fmt,
                                           TR_GBM_BO_USE_RENDERING | TR_GBM_BO_USE_LINEAR);
    if (!bo) {
        return -1;
    }

    int fd = cap->gbm.bo_get_fd(bo);
    if (fd < 0) {
        cap->gbm.bo_destroy(bo);
        return -1;
    }

    uint32_t stride = cap->gbm.bo_get_stride(bo);
    uint32_t offset = cap->gbm.bo_get_offset ? cap->gbm.bo_get_offset(bo, 0) : 0;
    uint64_t mod    = cap->gbm.bo_get_modifier ? cap->gbm.bo_get_modifier(bo) : 0;

    struct wl_event_queue *q = wl_display_create_queue(cap->dpy);
    if (!q) {
        close(fd);
        cap->gbm.bo_destroy(bo);
        return -1;
    }

    struct zwp_linux_buffer_params_v1 *params =
        zwp_linux_dmabuf_v1_create_params(cap->linux_dmabuf);
    if (!params) {
        wl_event_queue_destroy(q);
        close(fd);
        cap->gbm.bo_destroy(bo);
        return -1;
    }

    dmabuf_create_state_t st;
    memset(&st, 0, sizeof(st));
    wl_proxy_set_queue((struct wl_proxy *)params, q);
    zwp_linux_buffer_params_v1_add_listener(params, &k_dmabuf_params_listener, &st);
    zwp_linux_buffer_params_v1_add(params, fd, 0, offset, stride,
                                   (uint32_t)(mod >> 32),
                                   (uint32_t)(mod & 0xFFFFFFFFU));
    zwp_linux_buffer_params_v1_create(params, (int32_t)w, (int32_t)h, drm_fmt, 0);
    wl_display_roundtrip_queue(cap->dpy, q);
    zwp_linux_buffer_params_v1_destroy(params);

    if (st.wl_buf) {
        wl_proxy_set_queue((struct wl_proxy *)st.wl_buf, NULL);
    }
    wl_event_queue_destroy(q);

    if (!st.done || st.failed || !st.wl_buf) {
        if (st.wl_buf) {
            wl_buffer_destroy(st.wl_buf);
        }
        close(fd);
        cap->gbm.bo_destroy(bo);
        return -1;
    }

    b->bo         = bo;
    b->fd         = fd;
    b->width      = w;
    b->height     = h;
    b->stride     = stride;
    b->offset     = offset;
    b->drm_format = drm_fmt;
    b->modifier   = mod;
    b->id         = (uint64_t)atomic_fetch_add(&g_next_dmabuf_id, 1);
    b->wl_buf     = st.wl_buf;
    return 0;
}

/* wl_output listener (v4 provides output name directly) */
static void output_handle_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                                   int32_t pw, int32_t ph, int32_t subpixel,
                                   const char *make, const char *model, int32_t transform) {
    (void)data; (void)o; (void)x; (void)y; (void)pw; (void)ph;
    (void)subpixel; (void)make; (void)model; (void)transform;
}
static void output_handle_mode(void *data, struct wl_output *o, uint32_t flags,
                               int32_t w, int32_t h, int32_t refresh) {
    (void)o; (void)w; (void)h;
    wl_output_entry_t *entry = (wl_output_entry_t *)data;
    if ((flags & WL_OUTPUT_MODE_CURRENT) && refresh > 0) {
        entry->refresh_hz = (refresh + 500) / 1000;
    }
}
static void output_handle_done(void *data, struct wl_output *o) {
    (void)data; (void)o;
}
static void output_handle_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)data; (void)o; (void)factor;
}
static void output_handle_name(void *data, struct wl_output *o, const char *name) {
    (void)o;
    wl_output_entry_t *entry = (wl_output_entry_t *)data;
    if (name) {
        snprintf(entry->name, sizeof(entry->name), "%s", name);
    }
}
static void output_handle_description(void *data, struct wl_output *o, const char *desc) {
    (void)data; (void)o; (void)desc;
}

static const struct wl_output_listener k_output_listener = {
    .geometry    = output_handle_geometry,
    .mode        = output_handle_mode,
    .done        = output_handle_done,
    .scale       = output_handle_scale,
    .name        = output_handle_name,
    .description = output_handle_description,
};

/* wl_registry listener */
static void registry_handle_global(void *data, struct wl_registry *reg,
                                   uint32_t name, const char *iface, uint32_t version) {
    tr_capture_t *cap = (tr_capture_t *)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        uint32_t bind_ver = version < 4 ? version : 4;
        cap->compositor = (struct wl_compositor *)
            wl_registry_bind(reg, name, &wl_compositor_interface, bind_ver);
    } else if (strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name) == 0) {
        cap->idle_inhibit_mgr = (struct zwp_idle_inhibit_manager_v1 *)
            wl_registry_bind(reg, name, &zwp_idle_inhibit_manager_v1_interface, 1);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        cap->shm = (struct wl_shm *)wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0) {
        uint32_t bind_ver = version < 3 ? version : 3;
        cap->linux_dmabuf = (struct zwp_linux_dmabuf_v1 *)
            wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, bind_ver);
        cap->dmabuf_ver = bind_ver;
    } else if (strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0) {
        uint32_t bind_ver = version < 3 ? version : 3;
        cap->screencopy_mgr = (struct zwlr_screencopy_manager_v1 *)
            wl_registry_bind(reg, name, &zwlr_screencopy_manager_v1_interface, bind_ver);
        cap->screencopy_ver = bind_ver;
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        if (cap->output_count < TR_MAX_OUTPUTS) {
            uint32_t bind_ver = version < 4 ? version : 4;
            wl_output_entry_t *e = &cap->outputs[cap->output_count++];
            memset(e, 0, sizeof(*e));
            e->global_name = name;
            e->output = (struct wl_output *)
                wl_registry_bind(reg, name, &wl_output_interface, bind_ver);
            wl_output_add_listener(e->output, &k_output_listener, e);
        }
    }
}

static void registry_handle_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener k_registry_listener = {
    .global        = registry_handle_global,
    .global_remove = registry_handle_global_remove,
};

/* zwlr_screencopy_frame_v1 listener */
static void submit_frame_copy(tr_capture_t *cap) {
    if (!cap->active_frame) {
        return;
    }

    if (!atomic_load(&cap->dmabuf_disabled) &&
        cap->linux_dmabuf && cap->dmabuf_ver >= 1 &&
        cap->gbm_dev && cap->got_dmabuf_info) {
        dmabuf_buf_t *db = &cap->dmabufs[cap->capture_idx];
        if (dmabuf_buf_ensure(cap, db, cap->dmabuf_w, cap->dmabuf_h, cap->dmabuf_fmt) == 0) {
            cap->active_is_dmabuf = true;
            if (cap->use_damage_next && cap->screencopy_ver >= 2) {
                zwlr_screencopy_frame_v1_copy_with_damage(cap->active_frame, db->wl_buf);
            } else {
                zwlr_screencopy_frame_v1_copy(cap->active_frame, db->wl_buf);
            }
            return;
        }
    }

    if (!cap->got_shm_info || !cap->shm) {
        zwlr_screencopy_frame_v1_destroy(cap->active_frame);
        cap->active_frame = NULL;
        cap->frame_failed = true;
        return;
    }

    cap->active_is_dmabuf = false;
    shm_buf_t *buf = &cap->bufs[cap->capture_idx];
    if (shm_buf_ensure(cap->shm, buf, cap->shm_w, cap->shm_h,
                       cap->shm_stride, cap->shm_fmt) != 0) {
        zwlr_screencopy_frame_v1_destroy(cap->active_frame);
        cap->active_frame = NULL;
        cap->frame_failed = true;
        return;
    }

    if (cap->use_damage_next && cap->screencopy_ver >= 2) {
        zwlr_screencopy_frame_v1_copy_with_damage(cap->active_frame, buf->wl_buf);
    } else {
        zwlr_screencopy_frame_v1_copy(cap->active_frame, buf->wl_buf);
    }
}

static void frame_handle_buffer(void *data, struct zwlr_screencopy_frame_v1 *frame,
                                uint32_t format, uint32_t width, uint32_t height, uint32_t stride) {
    (void)frame;
    tr_capture_t *cap = (tr_capture_t *)data;
    cap->got_shm_info = true;
    cap->shm_fmt      = format;
    cap->shm_w        = width;
    cap->shm_h        = height;
    cap->shm_stride   = stride;

    if (cap->screencopy_ver < 3) {
        submit_frame_copy(cap);
    }
}

static void frame_handle_flags(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t flags) {
    (void)frame;
    tr_capture_t *cap = (tr_capture_t *)data;
    cap->frame_flags = flags;
}

static void frame_handle_ready(void *data, struct zwlr_screencopy_frame_v1 *frame,
                               uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec) {
    (void)tv_sec_hi; (void)tv_sec_lo; (void)tv_nsec;
    tr_capture_t *cap = (tr_capture_t *)data;
    if (cap->active_frame == frame) {
        zwlr_screencopy_frame_v1_destroy(cap->active_frame);
        cap->active_frame = NULL;
    }
    cap->frame_done = true;
}

static void frame_handle_failed(void *data, struct zwlr_screencopy_frame_v1 *frame) {
    tr_capture_t *cap = (tr_capture_t *)data;
    if (cap->active_frame == frame) {
        zwlr_screencopy_frame_v1_destroy(cap->active_frame);
        cap->active_frame = NULL;
    }
    cap->frame_failed = true;
}

static void frame_handle_damage(void *data, struct zwlr_screencopy_frame_v1 *frame,
                                uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    (void)data; (void)frame; (void)x; (void)y; (void)w; (void)h;
}

static void frame_handle_linux_dmabuf(void *data, struct zwlr_screencopy_frame_v1 *frame,
                                      uint32_t format, uint32_t width, uint32_t height) {
    (void)frame;
    tr_capture_t *cap = (tr_capture_t *)data;
    if (!cap->got_dmabuf_info && is_supported_dmabuf_format(format)) {
        cap->got_dmabuf_info = true;
        cap->dmabuf_fmt      = format;
        cap->dmabuf_w        = width;
        cap->dmabuf_h        = height;
    }
}

static void frame_handle_buffer_done(void *data, struct zwlr_screencopy_frame_v1 *frame) {
    (void)frame;
    tr_capture_t *cap = (tr_capture_t *)data;
    submit_frame_copy(cap);
}

static const struct zwlr_screencopy_frame_v1_listener k_frame_listener = {
    .buffer       = frame_handle_buffer,
    .flags        = frame_handle_flags,
    .ready        = frame_handle_ready,
    .failed       = frame_handle_failed,
    .damage       = frame_handle_damage,
    .linux_dmabuf = frame_handle_linux_dmabuf,
    .buffer_done  = frame_handle_buffer_done,
};

static void start_capture_frame(tr_capture_t *cap) {
    if (cap->active_frame || !cap->screencopy_mgr || !cap->target_output) {
        return;
    }
    cap->got_shm_info     = false;
    cap->got_dmabuf_info  = false;
    cap->active_is_dmabuf = false;
    cap->frame_flags      = 0;
    cap->frame_done       = false;
    cap->frame_failed     = false;

    cap->active_frame = zwlr_screencopy_manager_v1_capture_output(
        cap->screencopy_mgr, atomic_load(&cap->show_cursor) ? 1 : 0, cap->target_output);
    if (cap->active_frame) {
        zwlr_screencopy_frame_v1_add_listener(cap->active_frame, &k_frame_listener, cap);
    }
}

static void emit_slot(tr_capture_t *cap, int slot_idx, bool is_dmabuf,
                      bool was_flipped, bool is_settle, int64_t pts_us) {
    if (!cap->on_frame || slot_idx < 0 || slot_idx >= TR_BUF_SLOTS) {
        return;
    }

    tr_frame_t f;
    memset(&f, 0, sizeof(f));

    if (is_dmabuf) {
        dmabuf_buf_t *db = &cap->dmabufs[slot_idx];
        if (db->fd < 0 || db->width == 0 || db->height == 0) {
            return;
        }
        f.width        = db->width;
        f.height       = db->height;
        f.stride       = db->stride;
        f.drm_format   = db->drm_format;
        f.drm_modifier = db->modifier;
        f.dmabuf_id    = db->id;
        f.dmabuf_fd    = db->fd;
        f.shm_data     = NULL;
        f.shm_size     = 0;
        f.pts_us       = pts_us;
        f.is_dmabuf    = true;
        f.is_settle    = is_settle;
        f.y_invert     = was_flipped;
    } else {
        shm_buf_t *buf = &cap->bufs[slot_idx];
        if (!buf->data || buf->size == 0) {
            return;
        }
        const uint8_t *pixels = buf->data;
        if (was_flipped && cap->flip_bufs[slot_idx] && cap->flip_caps[slot_idx] >= buf->size) {
            pixels = cap->flip_bufs[slot_idx];
        }
        f.width        = buf->width;
        f.height       = buf->height;
        f.stride       = buf->stride;
        f.drm_format   = buf->drm_format;
        f.drm_modifier = 0;
        f.dmabuf_fd    = -1;
        f.shm_data     = pixels;
        f.shm_size     = buf->size;
        f.pts_us       = pts_us;
        f.is_dmabuf    = false;
        f.is_settle    = is_settle;
        f.y_invert     = false;
    }

    cap->on_frame(&f, cap->userdata);
}

static void *encode_worker_main(void *arg) {
    tr_capture_t *cap = (tr_capture_t *)arg;
    pthread_mutex_lock(&cap->mb_mu);
    for (;;) {
        while (!cap->mb_stop && !cap->mb_has_new) {
            pthread_cond_wait(&cap->mb_cv, &cap->mb_mu);
        }
        if (cap->mb_stop) {
            break;
        }
        int     idx         = cap->mb_idx;
        bool    is_dmabuf   = cap->mb_is_dmabuf;
        bool    was_flipped = cap->mb_was_flipped;
        bool    is_settle   = cap->mb_is_settle;
        int64_t pts_us      = cap->mb_pts_us;
        cap->mb_has_new     = false;
        cap->worker_idx     = idx;
        pthread_mutex_unlock(&cap->mb_mu);

        emit_slot(cap, idx, is_dmabuf, was_flipped, is_settle, pts_us);

        pthread_mutex_lock(&cap->mb_mu);
        cap->worker_idx = -1;
        pthread_cond_broadcast(&cap->mb_cv);
    }
    cap->worker_idx = -1;
    pthread_mutex_unlock(&cap->mb_mu);
    return NULL;
}

static void stop_encode_worker(tr_capture_t *cap) {
    if (!cap->worker_started) {
        return;
    }
    pthread_mutex_lock(&cap->mb_mu);
    cap->mb_stop = true;
    pthread_cond_broadcast(&cap->mb_cv);
    pthread_mutex_unlock(&cap->mb_mu);
    pthread_join(cap->worker_thread, NULL);
    cap->worker_started = false;
}

static void tr_hypr_headless_cursor_hide_acquire_locked(tr_capture_t *cap) {
    if (!cap->cursor_hidden_acquired) {
        cap->cursor_hidden_acquired = true;
        if (g_cursor_hide_refs++ == 0) {
            hypr_set_cursor_invisible(true);
        }
    }
}

static void tr_hypr_headless_cursor_hide_release_locked(tr_capture_t *cap) {
    if (cap->cursor_hidden_acquired) {
        cap->cursor_hidden_acquired = false;
        if (g_cursor_hide_refs > 0 && --g_cursor_hide_refs == 0) {
            hypr_set_cursor_invisible(false);
        }
    }
}

static void tr_hypr_headless_cursor_hide_release(tr_capture_t *cap) {
    if (!cap) {
        return;
    }
    pthread_mutex_lock(&g_cursor_hide_mu);
    tr_hypr_headless_cursor_hide_release_locked(cap);
    pthread_mutex_unlock(&g_cursor_hide_mu);
}

static void sync_headless_cursor_hide(tr_capture_t *cap) {
    if (!cap) {
        return;
    }
    pthread_mutex_lock(&g_cursor_hide_mu);
    bool want_hide = atomic_load(&cap->active) &&
                     atomic_load(&cap->is_headless) &&
                     !atomic_load(&cap->show_cursor);
    if (want_hide) {
        tr_hypr_headless_cursor_hide_acquire_locked(cap);
    } else {
        tr_hypr_headless_cursor_hide_release_locked(cap);
    }
    pthread_mutex_unlock(&g_cursor_hide_mu);
}

static struct wl_output *select_target_output(tr_capture_t *cap) {
    if (cap->output_count <= 0) {
        return NULL;
    }

    char want[64] = {0};
    if (cap->display_id[0] != '\0') {
        snprintf(want, sizeof(want), "%s", cap->display_id);
    } else {
        tr_display_t list[TR_MAX_OUTPUTS];
        int n = hypr_list_displays(list, TR_MAX_OUTPUTS);
        for (int i = 0; i < n; i++) {
            if (list[i].primary) {
                snprintf(want, sizeof(want), "%s", list[i].id);
                break;
            }
        }
    }

    if (want[0] != '\0') {
        for (int i = 0; i < cap->output_count; i++) {
            if (strcmp(cap->outputs[i].name, want) == 0) {
                cap->monitor_hz = cap->outputs[i].refresh_hz;
                atomic_store(&cap->is_headless, is_headless_display_id(cap->outputs[i].name));
                return cap->outputs[i].output;
            }
        }
    }
    cap->monitor_hz = cap->outputs[0].refresh_hz;
    atomic_store(&cap->is_headless, is_headless_display_id(cap->outputs[0].name));
    return cap->outputs[0].output;
}

static void cleanup_wayland(tr_capture_t *cap) {
    if (cap->active_frame) {
        zwlr_screencopy_frame_v1_destroy(cap->active_frame);
        cap->active_frame = NULL;
    }
    for (int i = 0; i < TR_BUF_SLOTS; i++) {
        shm_buf_destroy(&cap->bufs[i]);
        dmabuf_buf_destroy(cap, &cap->dmabufs[i]);
        free(cap->flip_bufs[i]);
        cap->flip_bufs[i] = NULL;
        cap->flip_caps[i] = 0;
    }

    if (cap->gbm_dev && cap->gbm.device_destroy) {
        cap->gbm.device_destroy(cap->gbm_dev);
        cap->gbm_dev = NULL;
    }
    if (cap->drm_fd >= 0) {
        close(cap->drm_fd);
        cap->drm_fd = -1;
    }
    if (cap->gbm.so) {
        dlclose(cap->gbm.so);
        memset(&cap->gbm, 0, sizeof(cap->gbm));
    }

    for (int i = 0; i < cap->output_count; i++) {
        if (cap->outputs[i].output) {
            wl_output_destroy(cap->outputs[i].output);
            cap->outputs[i].output = NULL;
        }
    }
    cap->output_count  = 0;
    cap->target_output = NULL;
    cap->monitor_hz    = 0;

    if (cap->idle_inhibitor) {
        zwp_idle_inhibitor_v1_destroy(cap->idle_inhibitor);
        cap->idle_inhibitor = NULL;
    }
    if (cap->idle_surface) {
        wl_surface_destroy(cap->idle_surface);
        cap->idle_surface = NULL;
    }
    if (cap->idle_inhibit_mgr) {
        zwp_idle_inhibit_manager_v1_destroy(cap->idle_inhibit_mgr);
        cap->idle_inhibit_mgr = NULL;
    }
    if (cap->compositor) {
        wl_compositor_destroy(cap->compositor);
        cap->compositor = NULL;
    }
    if (cap->screencopy_mgr) {
        zwlr_screencopy_manager_v1_destroy(cap->screencopy_mgr);
        cap->screencopy_mgr = NULL;
    }
    if (cap->linux_dmabuf) {
        zwp_linux_dmabuf_v1_destroy(cap->linux_dmabuf);
        cap->linux_dmabuf = NULL;
    }
    if (cap->shm) {
        wl_shm_destroy(cap->shm);
        cap->shm = NULL;
    }
    if (cap->registry) {
        wl_registry_destroy(cap->registry);
        cap->registry = NULL;
    }
    if (cap->dpy) {
        wl_display_disconnect(cap->dpy);
        cap->dpy = NULL;
    }
}

static void *capture_thread_main(void *arg) {
    tr_capture_t *cap = (tr_capture_t *)arg;

    cap->dpy = wl_display_connect(NULL);
    if (!cap->dpy) {
        fprintf(stderr, "[capture] wl_display_connect failed\n");
        atomic_store(&cap->active, false);
        tr_hypr_headless_cursor_hide_release(cap);
        return NULL;
    }

    cap->registry = wl_display_get_registry(cap->dpy);
    wl_registry_add_listener(cap->registry, &k_registry_listener, cap);
    wl_display_roundtrip(cap->dpy); /* globals */
    wl_display_roundtrip(cap->dpy); /* wl_output.name and mode events */

    if (!cap->shm || !cap->screencopy_mgr) {
        fprintf(stderr, "[capture] compositor missing wl_shm or zwlr_screencopy_manager_v1\n");
        cleanup_wayland(cap);
        atomic_store(&cap->active, false);
        tr_hypr_headless_cursor_hide_release(cap);
        return NULL;
    }

    cap->target_output = select_target_output(cap);
    if (!cap->target_output) {
        fprintf(stderr, "[capture] no Wayland outputs available\n");
        cleanup_wayland(cap);
        atomic_store(&cap->active, false);
        tr_hypr_headless_cursor_hide_release(cap);
        return NULL;
    }
    sync_headless_cursor_hide(cap);

    if (cap->compositor && cap->idle_inhibit_mgr) {
        cap->idle_surface = wl_compositor_create_surface(cap->compositor);
        if (cap->idle_surface) {
            cap->idle_inhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(
                cap->idle_inhibit_mgr, cap->idle_surface);
            wl_display_flush(cap->dpy);
        }
    }

    if (cap->linux_dmabuf && cap->dmabuf_ver >= 1 && !atomic_load(&cap->dmabuf_disabled)) {
        (void)gbm_init_device(cap);
    }

    pthread_mutex_lock(&cap->mb_mu);
    cap->mb_stop        = false;
    cap->mb_has_frame   = false;
    cap->mb_has_new     = false;
    cap->mb_is_settle   = false;
    cap->mb_is_dmabuf   = false;
    cap->mb_was_flipped = false;
    cap->mb_idx         = -1;
    cap->worker_idx     = -1;
    cap->mb_pts_us      = 0;
    pthread_mutex_unlock(&cap->mb_mu);

    if (pthread_create(&cap->worker_thread, NULL, encode_worker_main, cap) != 0) {
        cleanup_wayland(cap);
        atomic_store(&cap->active, false);
        tr_hypr_headless_cursor_hide_release(cap);
        return NULL;
    }
    cap->worker_started = true;

    int fps = cap->target_fps > 0 ? cap->target_fps : 60;
    int64_t frame_interval_us = 1000000LL / (int64_t)fps;
    int64_t next_capture_us   = 0;
    int64_t last_ready_us     = 0;
    int64_t last_emit_us      = 0;
    int     settle_remaining  = 0;
    bool    has_any_frame     = false;

    cap->capture_idx     = 0;
    cap->use_damage_next = false;

    start_capture_frame(cap);

    int wl_fd = wl_display_get_fd(cap->dpy);

    while (!atomic_load(&cap->stop_req)) {
        while (wl_display_prepare_read(cap->dpy) != 0) {
            if (wl_display_dispatch_pending(cap->dpy) < 0) {
                goto exit_loop;
            }
        }
        if (wl_display_flush(cap->dpy) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(cap->dpy);
            break;
        }

        int64_t now = mono_us();
        int64_t next_wake_us = now + 250000LL;

        if (cap->frame_done || cap->frame_failed) {
            next_wake_us = now;
        }
        if (!cap->active_frame && next_capture_us < next_wake_us) {
            next_wake_us = next_capture_us;
        }
        if (settle_remaining > 0 && has_any_frame) {
            int idx = TR_SETTLE_STEPS - settle_remaining;
            if (idx < 0) idx = 0;
            if (idx >= TR_SETTLE_STEPS) idx = TR_SETTLE_STEPS - 1;
            int64_t settle_due = last_emit_us + (int64_t)k_settle_intervals_ms[idx] * 1000LL;
            if (settle_due < next_wake_us) {
                next_wake_us = settle_due;
            }
        }

        int timeout_ms = 0;
        if (next_wake_us > now) {
            int64_t delta_ms = (next_wake_us - now + 999LL) / 1000LL;
            timeout_ms = (delta_ms > 250) ? 250 : (int)delta_ms;
        }

        struct pollfd pfds[2];
        pfds[0].fd      = wl_fd;
        pfds[0].events  = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd      = cap->wake_fd;
        pfds[1].events  = POLLIN;
        pfds[1].revents = 0;

        int prc = poll(pfds, 2, timeout_ms);
        if (prc > 0 && (pfds[0].revents & POLLIN)) {
            if (wl_display_read_events(cap->dpy) < 0 ||
                wl_display_dispatch_pending(cap->dpy) < 0) {
                break;
            }
        } else {
            wl_display_cancel_read(cap->dpy);
            if (prc < 0 && errno != EINTR) {
                break;
            }
        }

        if (pfds[0].revents & (POLLERR | POLLHUP)) {
            break;
        }

        if (prc > 0 && (pfds[1].revents & POLLIN)) {
            uint64_t v = 0;
            ssize_t ign = read(cap->wake_fd, &v, sizeof(v));
            (void)ign;
        }

        if (atomic_load(&cap->stop_req)) {
            break;
        }

        if (atomic_exchange(&cap->cursor_dirty, false)) {
            if (cap->active_frame) {
                zwlr_screencopy_frame_v1_destroy(cap->active_frame);
                cap->active_frame = NULL;
            }
            cap->frame_done      = false;
            cap->frame_failed    = false;
            cap->use_damage_next = false;
            start_capture_frame(cap);
            wl_display_flush(cap->dpy);
        }

        if (atomic_exchange(&cap->settle_req, false)) {
            settle_remaining = TR_SETTLE_STEPS;
            last_emit_us     = mono_us() - (int64_t)k_settle_intervals_ms[0] * 1000LL;
        }

        if (cap->frame_done) {
            cap->frame_done = false;
            int64_t t_ready = mono_us();
            int     done_idx = cap->capture_idx;

            bool flipped = (cap->frame_flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT) != 0;
            if (!cap->active_is_dmabuf && flipped) {
                shm_buf_t *buf = &cap->bufs[done_idx];
                if (buf->data && buf->size > 0) {
                    if (cap->flip_caps[done_idx] < buf->size) {
                        uint8_t *nb = (uint8_t *)realloc(cap->flip_bufs[done_idx], buf->size);
                        if (nb) {
                            cap->flip_bufs[done_idx] = nb;
                            cap->flip_caps[done_idx] = buf->size;
                        }
                    }
                    if (cap->flip_bufs[done_idx] && cap->flip_caps[done_idx] >= buf->size) {
                        for (uint32_t y = 0; y < buf->height; y++) {
                            memcpy(cap->flip_bufs[done_idx] + (size_t)y * buf->stride,
                                   buf->data + (size_t)(buf->height - 1U - y) * buf->stride,
                                   buf->stride);
                        }
                    } else {
                        flipped = false;
                    }
                }
            }

            pthread_mutex_lock(&cap->mb_mu);
            cap->mb_idx         = done_idx;
            cap->mb_is_dmabuf   = cap->active_is_dmabuf;
            cap->mb_was_flipped = flipped;
            cap->mb_pts_us      = t_ready;
            cap->mb_has_frame   = true;
            cap->mb_has_new     = true;
            cap->mb_is_settle   = false;
            int next_idx = done_idx;
            for (int i = 0; i < TR_BUF_SLOTS; i++) {
                if (i != cap->mb_idx && i != cap->worker_idx) {
                    next_idx = i;
                    break;
                }
            }
            cap->capture_idx = next_idx;
            pthread_cond_signal(&cap->mb_cv);
            pthread_mutex_unlock(&cap->mb_mu);

            has_any_frame        = true;
            cap->use_damage_next = (cap->screencopy_ver >= 2);

            bool need_pace = (cap->monitor_hz > 0 && fps < cap->monitor_hz);
            bool pace_ok   = !need_pace || (last_ready_us == 0) ||
                             (t_ready - last_ready_us >= frame_interval_us - 2000LL);
            last_ready_us = t_ready;
            if (pace_ok && !atomic_load(&cap->stop_req)) {
                start_capture_frame(cap);
                wl_display_flush(cap->dpy);
                next_capture_us = t_ready;
            } else {
                next_capture_us = t_ready + frame_interval_us - 2000LL;
            }

            last_emit_us     = t_ready;
            settle_remaining = TR_SETTLE_STEPS;
        } else if (cap->frame_failed) {
            cap->frame_failed    = false;
            cap->use_damage_next = false;
            if (cap->active_is_dmabuf) {
                cap->active_is_dmabuf = false;
                atomic_store(&cap->dmabuf_disabled, true);
                pthread_mutex_lock(&cap->mb_mu);
                cap->mb_has_new   = false;
                cap->mb_has_frame = false;
                cap->mb_idx       = -1;
                while (cap->worker_idx >= 0 && !cap->mb_stop) {
                    pthread_cond_wait(&cap->mb_cv, &cap->mb_mu);
                }
                pthread_mutex_unlock(&cap->mb_mu);
                has_any_frame = false;
                for (int i = 0; i < TR_BUF_SLOTS; i++) {
                    dmabuf_buf_destroy(cap, &cap->dmabufs[i]);
                }
                next_capture_us = mono_us();
            } else {
                next_capture_us = mono_us() + 50000LL;
            }
        }

        int64_t t_now = mono_us();
        if (!cap->active_frame && !cap->frame_done && !cap->frame_failed && t_now >= next_capture_us) {
            start_capture_frame(cap);
            wl_display_flush(cap->dpy);
        }

        if (settle_remaining > 0 && has_any_frame) {
            int idx = TR_SETTLE_STEPS - settle_remaining;
            if (idx < 0) idx = 0;
            if (idx >= TR_SETTLE_STEPS) idx = TR_SETTLE_STEPS - 1;
            if (t_now >= last_emit_us + (int64_t)k_settle_intervals_ms[idx] * 1000LL) {
                pthread_mutex_lock(&cap->mb_mu);
                if (cap->mb_has_frame && !cap->mb_has_new && cap->worker_idx < 0) {
                    cap->mb_is_settle = true;
                    cap->mb_pts_us    = t_now;
                    cap->mb_has_new   = true;
                    pthread_cond_signal(&cap->mb_cv);
                }
                pthread_mutex_unlock(&cap->mb_mu);
                settle_remaining--;
                last_emit_us = t_now;
            }
        }
    }

exit_loop:
    stop_encode_worker(cap);
    cleanup_wayland(cap);
    atomic_store(&cap->active, false);
    tr_hypr_headless_cursor_hide_release(cap);
    return NULL;
}

static void wake_capture_thread(tr_capture_t *cap) {
    if (cap && cap->wake_fd >= 0) {
        uint64_t one = 1;
        ssize_t ign = write(cap->wake_fd, &one, sizeof(one));
        (void)ign;
    }
}

static tr_capture_t *hypr_create(const char *display_id, int target_fps,
                                tr_frame_cb on_frame, tr_cursor_cb on_cursor,
                                void *userdata) {
    if (!on_frame) {
        return NULL;
    }

    tr_capture_t *cap = (tr_capture_t *)calloc(1, sizeof(*cap));
    if (!cap) {
        return NULL;
    }
    for (int i = 0; i < TR_BUF_SLOTS; i++) {
        cap->bufs[i].fd    = -1;
        cap->dmabufs[i].fd = -1;
    }
    cap->drm_fd        = -1;
    cap->mb_idx        = -1;
    cap->worker_idx    = -1;
    pthread_mutex_init(&cap->mb_mu, NULL);
    pthread_cond_init(&cap->mb_cv, NULL);
    cap->wake_fd       = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (cap->wake_fd < 0) {
        pthread_cond_destroy(&cap->mb_cv);
        pthread_mutex_destroy(&cap->mb_mu);
        free(cap);
        return NULL;
    }

    if (display_id && display_id[0] != '\0') {
        snprintf(cap->display_id, sizeof(cap->display_id), "%s", display_id);
    }
    cap->target_fps = target_fps > 0 ? target_fps : 60;
    cap->on_frame   = on_frame;
    cap->on_cursor  = on_cursor;
    cap->userdata   = userdata;
    atomic_init(&cap->active, false);
    atomic_init(&cap->is_headless, is_headless_display_id(cap->display_id));
    cap->cursor_hidden_acquired = false;
    atomic_init(&cap->stop_req, false);
    atomic_init(&cap->settle_req, false);
    atomic_init(&cap->show_cursor, false);
    atomic_init(&cap->cursor_dirty, false);
    atomic_init(&cap->dmabuf_disabled, false);
    return cap;
}

static bool json_has_dpms_off(const char *json) {
    const char *p = json;
    while ((p = strstr(p, "\"dpmsStatus\"")) != NULL) {
        p += 12;
        p = skip_ws(p);
        if (*p != ':') {
            continue;
        }
        p = skip_ws(p + 1);
        if (strncmp(p, "false", 5) == 0 && !isalnum((unsigned char)p[5]) && p[5] != '_') {
            return true;
        }
        if (*p == '0' && !isdigit((unsigned char)p[1])) {
            return true;
        }
    }
    return false;
}

static void wake_hyprland_dpms(void) {
    char *argv_mon[] = {"hyprctl", "-j", "monitors", NULL};
    char *json = NULL;
    if (run_hyprctl(argv_mon, &json, NULL) == 0 && json) {
        bool any_off = json_has_dpms_off(json);
        free(json);
        if (!any_off) {
            return;
        }
    } else {
        free(json);
    }

    char *argv_lua[] = {"hyprctl", "dispatch", "hl.dsp.dpms(\"on\")", NULL};
    if (run_hyprctl(argv_lua, NULL, NULL) == 0) {
        return;
    }
    char *argv_legacy[] = {"hyprctl", "dispatch", "dpms", "on", NULL};
    (void)run_hyprctl(argv_legacy, NULL, NULL);
}

static int hypr_start(tr_capture_t *cap) {
    if (!cap || cap->started) {
        return -1;
    }
    wake_hyprland_dpms();
    atomic_store(&cap->stop_req, false);
    atomic_store(&cap->active, true);
    if (pthread_create(&cap->thread, NULL, capture_thread_main, cap) != 0) {
        atomic_store(&cap->active, false);
        return -1;
    }
    cap->started = true;
    sync_headless_cursor_hide(cap);
    return 0;
}

static void hypr_stop(tr_capture_t *cap) {
    if (!cap || !cap->started) {
        return;
    }
    atomic_store(&cap->stop_req, true);
    atomic_store(&cap->active, false);
    wake_capture_thread(cap);
    pthread_join(cap->thread, NULL);
    cap->started = false;
    tr_hypr_headless_cursor_hide_release(cap);
}

static void hypr_set_show_cursor(tr_capture_t *cap, bool show) {
    if (!cap) {
        return;
    }
    bool changed = (atomic_exchange(&cap->show_cursor, show) != show);
    sync_headless_cursor_hide(cap);
    if (changed) {
        atomic_store(&cap->cursor_dirty, true);
        wake_capture_thread(cap);
    }
}

static void hypr_actual_display_id(tr_capture_t *cap, char *out, size_t out_size) {
    /* Hyprland honors the requested target; display_id is set at create. */
    if (!cap || !out || out_size == 0) {
        return;
    }
    snprintf(out, out_size, "%s", cap->display_id);
}

static void hypr_disable_dmabuf(tr_capture_t *cap) {
    if (!cap) {
        return;
    }
    if (!atomic_exchange(&cap->dmabuf_disabled, true)) {
        atomic_store(&cap->cursor_dirty, true);
        wake_capture_thread(cap);
    }
}

static void hypr_request_settle(tr_capture_t *cap) {
    if (!cap) {
        return;
    }
    atomic_store(&cap->settle_req, true);
    wake_capture_thread(cap);
}

static void hypr_destroy(tr_capture_t *cap) {
    if (!cap) {
        return;
    }
    hypr_stop(cap);
    tr_hypr_headless_cursor_hide_release(cap);
    if (cap->wake_fd >= 0) {
        close(cap->wake_fd);
        cap->wake_fd = -1;
    }
    pthread_cond_destroy(&cap->mb_cv);
    pthread_mutex_destroy(&cap->mb_mu);
    free(cap);
}

const tr_capture_backend_t tr_capture_backend_hypr = {
    .name            = "hypr",
    .list_displays   = hypr_list_displays,
    .ensure_headless = hypr_ensure_headless,
    .remove_headless = hypr_remove_headless,
    .create          = hypr_create,
    .start           = hypr_start,
    .stop            = hypr_stop,
    .set_show_cursor = hypr_set_show_cursor,
    .disable_dmabuf  = hypr_disable_dmabuf,
    .actual_display_id = hypr_actual_display_id,
    .request_settle  = hypr_request_settle,
    .destroy         = hypr_destroy,
};
