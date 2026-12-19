#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/*
 * xdg-desktop-portal ScreenCast capture backend (KDE Plasma 6 / Wayland).
 *
 * Flow:
 *   1. Wayland wl_output + zxdg_output_v1 -> display list.
 *   2. DBus ScreenCast portal: CreateSession / SelectSources / Start.
 *   3. OpenPipeWireRemote -> PipeWire stream. Buffers may be DMA-BUF
 *      (zero-copy, when the host enabled it for a VA-API session) or MemFd.
 *   4. Rotating slots fed by the PipeWire process callback: MemFd copies
 *      into owned SHM, DMA-BUF buffers are held (not queued) in their slot
 *      until encoding finishes. The capture thread paces frames to
 *      target_fps, emulates Hyprland's post-change settle replays and
 *      forwards frames to the encoder callback.
 *
 * The compositor owns output selection: the portal has no "pick output X"
 * option and a restore token silently restores whichever monitor it was
 * minted for. Tokens are therefore cached per display; requesting a
 * display with no cached token shows the dialog once, then that display
 * reconnects silently. display_id identifies the stream afterwards.
 */

#include "tr_capture.h"
#include "tr_capture_backend.h"
#include "xdg-output-unstable-v1-client-protocol.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include <pipewire/pipewire.h>
#include <pipewire/thread-loop.h>

#include <spa/buffer/buffer.h>
#include <spa/buffer/meta.h>
#include <spa/param/buffers.h>
#include <spa/param/format.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/video/raw-utils.h>
#include <spa/param/video/raw.h>
#include <spa/pod/builder.h>
#include <spa/pod/vararg.h>

/* DRM FourCC codes */
#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ARGB8888 TR_FOURCC('A', 'R', '2', '4')
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')

/* DRM format modifiers offered when DMA-BUF capture is wanted (VA-API
 * sessions). Vendor 0x01 is INTEL (drm_fourcc.h fourcc_mod_code). Linear is
 * the default choice; the tiled variants are single-plane modifiers the
 * Intel VA-API driver can import. CCS modifiers are deliberately not
 * offered: tr_frame_t carries a single plane. */
#define TR_DRM_MOD_LINEAR            0ULL
#define TR_DRM_MOD_INTEL_X_TILED     (((uint64_t)0x01ULL << 56) | 1ULL)
#define TR_DRM_MOD_INTEL_Y_TILED     (((uint64_t)0x01ULL << 56) | 2ULL)
#define TR_DRM_MOD_INVALID           (~0ULL)

#define TR_MAX_OUTPUTS 16
#define TR_SETTLE_STEPS 6
#define TR_BUF_SLOTS 3

#define PORTAL_DEST         "org.freedesktop.portal.Desktop"
#define PORTAL_PATH         "/org/freedesktop/portal/desktop"
#define PORTAL_IFACE        "org.freedesktop.portal.ScreenCast"
#define PORTAL_REQ_IFACE    "org.freedesktop.portal.Request"
#define PORTAL_SESSION_IFACE "org.freedesktop.portal.Session"

#define PORTAL_SOURCE_MONITOR 1u
#define PORTAL_SOURCE_VIRTUAL 4u
#define PORTAL_CURSOR_HIDDEN 1u
#define PORTAL_CURSOR_EMBEDDED 2u

#define SLOT_FREE 0
#define SLOT_WRITING 1
#define SLOT_READY 2
#define SLOT_READING 3

static const int k_settle_intervals_ms[TR_SETTLE_STEPS] = {35, 50, 70, 95, 120, 150};

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)ts.tv_nsec / 1000LL;
}

/* KWin names portal-created virtual outputs "Virtual-…" (a real wl_output
 * while the VIRTUAL ScreenCast session lives). */
static bool portal_is_virtual_id(const char *id) {
    return id && strncmp(id, "Virtual-", 8) == 0;
}

/* =========================================================================
 * Display enumeration: wl_output + zxdg_output_manager_v1
 * ========================================================================= */

typedef struct {
    struct wl_output      *wl_output;
    struct zxdg_output_v1 *xdg_output;
    char                   name[128];
    char                   desc[128];
    int32_t                x;
    int32_t                y;
    int32_t                logical_w;
    int32_t                logical_h;
    int32_t                phys_w;
    int32_t                phys_h;
    int32_t                refresh_mhz;
    int32_t                scale;
} wl_output_entry_t;

typedef struct {
    struct wl_display             *dpy;
    struct wl_registry            *registry;
    struct zxdg_output_manager_v1 *xdg_mgr;
    wl_output_entry_t              outputs[TR_MAX_OUTPUTS];
    int                            count;
} enum_ctx_t;

static void on_output_geometry(void *data, struct wl_output *wl_output,
                               int32_t x, int32_t y, int32_t physical_width,
                               int32_t physical_height, int32_t subpixel,
                               const char *make, const char *model, int32_t transform) {
    (void)wl_output;
    (void)physical_width;
    (void)physical_height;
    (void)subpixel;
    (void)make;
    (void)model;
    (void)transform;
    wl_output_entry_t *o = (wl_output_entry_t *)data;
    o->x = x;
    o->y = y;
}

static void on_output_mode(void *data, struct wl_output *wl_output,
                           uint32_t flags, int32_t width, int32_t height, int32_t refresh) {
    (void)wl_output;
    wl_output_entry_t *o = (wl_output_entry_t *)data;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        o->phys_w      = width;
        o->phys_h      = height;
        o->refresh_mhz = refresh;
    }
}

static void on_output_done(void *data, struct wl_output *wl_output) {
    (void)data;
    (void)wl_output;
}

static void on_output_scale(void *data, struct wl_output *wl_output, int32_t factor) {
    (void)wl_output;
    wl_output_entry_t *o = (wl_output_entry_t *)data;
    if (factor > 0) {
        o->scale = factor;
    }
}

static void on_output_name(void *data, struct wl_output *wl_output, const char *name) {
    (void)wl_output;
    wl_output_entry_t *o = (wl_output_entry_t *)data;
    if (name) {
        snprintf(o->name, sizeof(o->name), "%s", name);
    }
}

static void on_output_description(void *data, struct wl_output *wl_output, const char *description) {
    (void)wl_output;
    wl_output_entry_t *o = (wl_output_entry_t *)data;
    if (description) {
        snprintf(o->desc, sizeof(o->desc), "%s", description);
    }
}

static const struct wl_output_listener k_output_listener = {
    .geometry    = on_output_geometry,
    .mode        = on_output_mode,
    .done        = on_output_done,
    .scale       = on_output_scale,
    .name        = on_output_name,
    .description = on_output_description,
};

static void on_xdg_output_logical_position(void *data, struct zxdg_output_v1 *xdg_output,
                                           int32_t x, int32_t y) {
    (void)xdg_output;
    wl_output_entry_t *o = (wl_output_entry_t *)data;
    o->x = x;
    o->y = y;
}

static void on_xdg_output_logical_size(void *data, struct zxdg_output_v1 *xdg_output,
                                       int32_t width, int32_t height) {
    (void)xdg_output;
    wl_output_entry_t *o = (wl_output_entry_t *)data;
    o->logical_w = width;
    o->logical_h = height;
}

static void on_xdg_output_done(void *data, struct zxdg_output_v1 *xdg_output) {
    (void)data;
    (void)xdg_output;
}

static void on_xdg_output_name(void *data, struct zxdg_output_v1 *xdg_output, const char *name) {
    (void)xdg_output;
    wl_output_entry_t *o = (wl_output_entry_t *)data;
    if (name && o->name[0] == '\0') {
        snprintf(o->name, sizeof(o->name), "%s", name);
    }
}

static void on_xdg_output_description(void *data, struct zxdg_output_v1 *xdg_output,
                                      const char *description) {
    (void)xdg_output;
    wl_output_entry_t *o = (wl_output_entry_t *)data;
    if (description && o->desc[0] == '\0') {
        snprintf(o->desc, sizeof(o->desc), "%s", description);
    }
}

static const struct zxdg_output_v1_listener k_xdg_output_listener = {
    .logical_position = on_xdg_output_logical_position,
    .logical_size     = on_xdg_output_logical_size,
    .done             = on_xdg_output_done,
    .name             = on_xdg_output_name,
    .description      = on_xdg_output_description,
};

static void on_registry_global(void *data, struct wl_registry *registry, uint32_t name,
                               const char *interface, uint32_t version) {
    enum_ctx_t *ctx = (enum_ctx_t *)data;

    if (strcmp(interface, wl_output_interface.name) == 0) {
        if (ctx->count >= TR_MAX_OUTPUTS) {
            return;
        }
        uint32_t bind_ver = version < 4 ? version : 4;
        struct wl_output *out = (struct wl_output *)wl_registry_bind(
            registry, name, &wl_output_interface, bind_ver);
        if (!out) {
            return;
        }
        wl_output_entry_t *e = &ctx->outputs[ctx->count];
        memset(e, 0, sizeof(*e));
        e->wl_output = out;
        e->scale     = 1;
        wl_output_add_listener(out, &k_output_listener, e);
        ctx->count++;
    } else if (strcmp(interface, zxdg_output_manager_v1_interface.name) == 0) {
        uint32_t bind_ver = version < 3 ? version : 3;
        ctx->xdg_mgr = (struct zxdg_output_manager_v1 *)wl_registry_bind(
            registry, name, &zxdg_output_manager_v1_interface, bind_ver);
    }
}

static void on_registry_global_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener k_registry_listener = {
    .global        = on_registry_global,
    .global_remove = on_registry_global_remove,
};

static void enum_ctx_teardown(enum_ctx_t *ctx) {
    for (int i = 0; i < ctx->count; i++) {
        wl_output_entry_t *e = &ctx->outputs[i];
        if (e->xdg_output) {
            zxdg_output_v1_destroy(e->xdg_output);
            e->xdg_output = NULL;
        }
        if (e->wl_output) {
            wl_output_destroy(e->wl_output);
            e->wl_output = NULL;
        }
    }
    if (ctx->xdg_mgr) {
        zxdg_output_manager_v1_destroy(ctx->xdg_mgr);
        ctx->xdg_mgr = NULL;
    }
    if (ctx->registry) {
        wl_registry_destroy(ctx->registry);
        ctx->registry = NULL;
    }
    if (ctx->dpy) {
        wl_display_disconnect(ctx->dpy);
        ctx->dpy = NULL;
    }
}

/* Enumerate outputs on a private Wayland connection. Returns count or < 0. */
static int portal_enum_outputs(tr_display_t *out, int max_out) {
    enum_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));

    ctx.dpy = wl_display_connect(NULL);
    if (!ctx.dpy) {
        return -1;
    }
    ctx.registry = wl_display_get_registry(ctx.dpy);
    if (!ctx.registry) {
        enum_ctx_teardown(&ctx);
        return -1;
    }
    wl_registry_add_listener(ctx.registry, &k_registry_listener, &ctx);
    if (wl_display_roundtrip(ctx.dpy) < 0) {
        enum_ctx_teardown(&ctx);
        return -1;
    }

    if (ctx.xdg_mgr) {
        for (int i = 0; i < ctx.count; i++) {
            wl_output_entry_t *e = &ctx.outputs[i];
            e->xdg_output = zxdg_output_manager_v1_get_xdg_output(ctx.xdg_mgr, e->wl_output);
            if (e->xdg_output) {
                zxdg_output_v1_add_listener(e->xdg_output, &k_xdg_output_listener, e);
            }
        }
        if (wl_display_roundtrip(ctx.dpy) < 0) {
            enum_ctx_teardown(&ctx);
            return -1;
        }
        if (wl_display_roundtrip(ctx.dpy) < 0) {
            enum_ctx_teardown(&ctx);
            return -1;
        }
    }

    int n = 0;
    for (int i = 0; i < ctx.count && n < max_out; i++) {
        wl_output_entry_t *e = &ctx.outputs[i];
        int32_t w = e->logical_w > 0 ? e->logical_w : e->phys_w;
        int32_t h = e->logical_h > 0 ? e->logical_h : e->phys_h;
        if (w <= 0 || h <= 0) {
            continue;
        }
        tr_display_t *d = &out[n];
        memset(d, 0, sizeof(*d));
        if (e->name[0]) {
            snprintf(d->id, sizeof(d->id), "%s", e->name);
        } else {
            snprintf(d->id, sizeof(d->id), "output-%d", i);
        }
        snprintf(d->name, sizeof(d->name), "%s", e->desc[0] ? e->desc : d->id);
        d->x          = e->x;
        d->y          = e->y;
        d->width      = w;
        d->height     = h;
        d->scale      = e->scale > 0 ? (float)e->scale : 1.0f;
        d->refresh_hz = e->refresh_mhz > 0 ? (e->refresh_mhz + 500) / 1000 : 60;
        d->primary    = (n == 0);
        d->headless   = portal_is_virtual_id(d->id);
        n++;
    }

    enum_ctx_teardown(&ctx);
    return n;
}

static pthread_mutex_t g_disp_mu = PTHREAD_MUTEX_INITIALIZER;
static tr_display_t    g_disp_cache[TR_MAX_OUTPUTS];
static int             g_disp_cache_count;
static int64_t         g_disp_cache_us;

static int portal_list_displays(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) {
        return -1;
    }

    int64_t now = mono_us();
    pthread_mutex_lock(&g_disp_mu);
    if (g_disp_cache_count > 0 && now - g_disp_cache_us < 1000000LL) {
        int n = g_disp_cache_count < max_out ? g_disp_cache_count : max_out;
        memcpy(out, g_disp_cache, (size_t)n * sizeof(*out));
        pthread_mutex_unlock(&g_disp_mu);
        return n;
    }
    pthread_mutex_unlock(&g_disp_mu);

    tr_display_t tmp[TR_MAX_OUTPUTS];
    int n = portal_enum_outputs(tmp, TR_MAX_OUTPUTS);
    if (n < 0) {
        pthread_mutex_lock(&g_disp_mu);
        n = g_disp_cache_count;
        if (n > 0) {
            int c = n < max_out ? n : max_out;
            memcpy(out, g_disp_cache, (size_t)c * sizeof(*out));
            n = c;
        }
        pthread_mutex_unlock(&g_disp_mu);
        return n > 0 ? n : -1;
    }

    pthread_mutex_lock(&g_disp_mu);
    memcpy(g_disp_cache, tmp, (size_t)n * sizeof(tmp[0]));
    g_disp_cache_count = n;
    g_disp_cache_us    = now;
    pthread_mutex_unlock(&g_disp_mu);

    int c = n < max_out ? n : max_out;
    memcpy(out, tmp, (size_t)c * sizeof(tmp[0]));
    return c;
}

/* =========================================================================
 * Portal D-Bus session
 * ========================================================================= */

struct tr_capture;

typedef struct {
    sd_bus           *bus;
    sd_bus_slot      *resp_slot;
    atomic_bool      *stop_ref;

    char              session_handle[512];
    char              restore_token[512];
    bool              restore_token_sent;
    char              req_path[512];

    bool              resp_done;
    uint32_t          resp_code;

    /* Parsed Response results */
    char              res_session[512];
    char              res_restore[512];
    bool              res_has_stream;
    uint32_t          res_node;
    uint32_t          res_w;
    uint32_t          res_h;
    int32_t           res_x;
    int32_t           res_y;

    int               pw_fd;

    uint32_t          inhibit_cookie;
    bool              inhibited;
} portal_session_t;

/* Read a string variant. Returns true when the key matched. */
static bool variant_read_string(sd_bus_message *m, const char *key, const char *want,
                                char *out, size_t cap) {
    if (strcmp(key, want) != 0) {
        return false;
    }
    const char *contents = NULL;
    char type = 0;
    if (sd_bus_message_peek_type(m, &type, &contents) < 0 || type != 's') {
        return false;
    }
    const char *val = NULL;
    if (sd_bus_message_read(m, "s", &val) >= 0 && val) {
        snprintf(out, cap, "%s", val);
    }
    return true;
}

static void parse_stream_props(portal_session_t *ps, sd_bus_message *m) {
    int r = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}");
    if (r < 0) {
        return;
    }
    while (sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv") > 0) {
        const char *key = NULL;
        if (sd_bus_message_read(m, "s", &key) < 0) {
            sd_bus_message_exit_container(m);
            break;
        }
        if (sd_bus_message_enter_container(m, SD_BUS_TYPE_VARIANT, NULL) > 0) {
            const char *contents = NULL;
            char type = 0;
            bool consumed = false;
            if (sd_bus_message_peek_type(m, &type, &contents) >= 0 && key) {
                if (strcmp(key, "size") == 0 && type == 'r') {
                    int32_t w = 0;
                    int32_t h = 0;
                    if (sd_bus_message_read(m, "(ii)", &w, &h) >= 0 && w > 0 && h > 0) {
                        ps->res_w = (uint32_t)w;
                        ps->res_h = (uint32_t)h;
                    }
                    consumed = true;
                } else if (strcmp(key, "position") == 0 && type == 'r') {
                    int32_t x = 0;
                    int32_t y = 0;
                    if (sd_bus_message_read(m, "(ii)", &x, &y) >= 0) {
                        ps->res_x = x;
                        ps->res_y = y;
                    }
                    consumed = true;
                }
            }
            if (!consumed) {
                (void)sd_bus_message_skip(m, NULL);
            }
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);
}

static void parse_streams(portal_session_t *ps, sd_bus_message *m) {
    if (sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "(ua{sv})") < 0) {
        return;
    }
    while (sd_bus_message_enter_container(m, SD_BUS_TYPE_STRUCT, "ua{sv}") > 0) {
        uint32_t node = 0;
        if (sd_bus_message_read(m, "u", &node) < 0) {
            sd_bus_message_exit_container(m);
            break;
        }
        if (!ps->res_has_stream) {
            ps->res_node      = node;
            ps->res_has_stream = true;
        }
        parse_stream_props(ps, m);
        sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);
}

static void parse_response_results(portal_session_t *ps, sd_bus_message *m) {
    int r = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}");
    if (r < 0) {
        return;
    }
    while (sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv") > 0) {
        const char *key = NULL;
        if (sd_bus_message_read(m, "s", &key) < 0) {
            sd_bus_message_exit_container(m);
            break;
        }
        if (sd_bus_message_enter_container(m, SD_BUS_TYPE_VARIANT, NULL) > 0) {
            const char *contents = NULL;
            char type = 0;
            bool consumed = false;
            if (sd_bus_message_peek_type(m, &type, &contents) >= 0 && key) {
                if (variant_read_string(m, key, "session_handle",
                                        ps->res_session, sizeof(ps->res_session))) {
                    consumed = true;
                } else if (variant_read_string(m, key, "restore_token",
                                               ps->res_restore, sizeof(ps->res_restore))) {
                    consumed = true;
                } else if (strcmp(key, "streams") == 0 && type == 'a') {
                    parse_streams(ps, m);
                    consumed = true;
                }
            }
            if (!consumed) {
                (void)sd_bus_message_skip(m, NULL);
            }
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);
}

static int on_portal_response(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)ret_error;
    portal_session_t *ps = (portal_session_t *)userdata;
    uint32_t code = 2;
    ps->res_session[0] = '\0';
    ps->res_restore[0] = '\0';
    ps->res_has_stream = false;
    ps->res_node       = 0;
    ps->res_w          = 0;
    ps->res_h          = 0;
    ps->res_x          = 0;
    ps->res_y          = 0;
    if (sd_bus_message_read(m, "u", &code) >= 0 && code == 0) {
        parse_response_results(ps, m);
    }
    ps->resp_code = code;
    ps->resp_done = true;
    return 0;
}

static void build_request_path(portal_session_t *ps, const char *token,
                               char *out, size_t cap) {
    const char *uniq = NULL;
    (void)sd_bus_get_unique_name(ps->bus, &uniq);
    char clean[128];
    size_t j = 0;
    if (uniq) {
        for (size_t i = 0; uniq[i] && j + 1 < sizeof(clean); i++) {
            char c = uniq[i];
            if (c == ':') {
                continue;
            }
            if (c == '.') {
                c = '_';
            }
            clean[j++] = c;
        }
    }
    clean[j] = '\0';
    snprintf(out, cap, "/org/freedesktop/portal/desktop/request/%s/%s", clean, token);
}

static int portal_request_begin(portal_session_t *ps, char *token, size_t token_cap) {
    static atomic_uint req_counter;
    unsigned id = atomic_fetch_add(&req_counter, 1);
    snprintf(token, token_cap, "tr%u_%u", (unsigned)getpid(), id);
    build_request_path(ps, token, ps->req_path, sizeof(ps->req_path));

    ps->resp_done = false;
    ps->resp_code = 2;
    if (ps->resp_slot) {
        sd_bus_slot_unref(ps->resp_slot);
        ps->resp_slot = NULL;
    }
    int r = sd_bus_match_signal(ps->bus, &ps->resp_slot, PORTAL_DEST, ps->req_path,
                                PORTAL_REQ_IFACE, "Response",
                                on_portal_response, ps);
    if (r < 0) {
        fprintf(stderr, "[portal] match Response failed: %s\n", strerror(-r));
        return -1;
    }
    return 0;
}

/* Wait for the subscription Response signal. Returns policy code (0,1,2) or
 * -1 on bus error, -2 when capture stop was requested. */
static int portal_request_wait(portal_session_t *ps) {
    int rc = -1;
    for (;;) {
        if (ps->resp_done) {
            rc = (int)ps->resp_code;
            break;
        }
        if (ps->stop_ref && atomic_load(ps->stop_ref)) {
            rc = -2;
            break;
        }
        int r = sd_bus_process(ps->bus, NULL);
        if (r < 0) {
            fprintf(stderr, "[portal] bus process failed: %s\n", strerror(-r));
            break;
        }
        if (ps->resp_done) {
            rc = (int)ps->resp_code;
            break;
        }
        if (r > 0) {
            continue;
        }
        r = sd_bus_wait(ps->bus, 200000);
        if (r < 0 && errno != EINTR) {
            fprintf(stderr, "[portal] bus wait failed: %s\n", strerror(errno));
            break;
        }
    }
    if (ps->resp_slot) {
        sd_bus_slot_unref(ps->resp_slot);
        ps->resp_slot = NULL;
    }
    return rc;
}

static int portal_method(portal_session_t *ps, const char *iface, const char *member,
                         const char *signature, ...) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    va_list ap;
    va_start(ap, signature);
    int r = sd_bus_call_methodv(ps->bus, PORTAL_DEST, PORTAL_PATH, iface, member,
                                &err, &reply, signature, ap);
    va_end(ap);
    if (r < 0) {
        fprintf(stderr, "[portal] %s failed: %s\n", member,
                err.message ? err.message : strerror(-r));
    }
    sd_bus_error_free(&err);
    if (reply) {
        sd_bus_message_unref(reply);
    }
    return r < 0 ? -1 : 0;
}

static void restore_token_path(char *out, size_t cap) {
    const char *state = getenv("XDG_STATE_HOME");
    if (state && state[0]) {
        snprintf(out, cap, "%s/tailremote/portal-restore-token", state);
        return;
    }
    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(out, cap, "%s/.local/state/tailremote/portal-restore-token", home);
        return;
    }
    out[0] = '\0';
}

static void load_token_file(const char *path, char *out, size_t cap) {
    out[0] = '\0';
    if (!path || !path[0]) {
        return;
    }
    FILE *f = fopen(path, "r");
    if (!f) {
        return;
    }
    char buf[512];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    size_t len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' ||
                       buf[len - 1] == ' ' || buf[len - 1] == '\t')) {
        buf[--len] = '\0';
    }
    if (len > 0) {
        snprintf(out, cap, "%s", buf);
    }
}

static void mkdir_p(char *path) {
    for (char *p = path + 1; *p; p++) {
        if (*p != '/') {
            continue;
        }
        *p = '\0';
        (void)mkdir(path, 0700);
        *p = '/';
    }
    (void)mkdir(path, 0700);
}

static void save_token_file(const char *path, const char *token) {
    if (!path || !path[0] || !token || !token[0]) {
        return;
    }
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (!slash) {
        return;
    }
    *slash = '\0';
    mkdir_p(dir);

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return;
    }
    size_t len = strlen(token);
    ssize_t ign = write(fd, token, len);
    (void)ign;
    close(fd);
}

/* Restore tokens are opaque: one silently restores whichever monitor it
 * was minted for, and SelectSources offers no way to say "output X".
 * Tokens are therefore cached per display (portal-restore-token.<id>);
 * the legacy single token is only reused when its sidecar
 * (portal-restore-token.display) names the requested display. Asking for
 * an uncached display falls through to the compositor dialog once, after
 * which that display reconnects silently. */
static void restore_token_display_path(char *out, size_t cap) {
    char path[PATH_MAX];
    restore_token_path(path, sizeof(path));
    snprintf(out, cap, "%s.display", path);
}

static void per_display_token_path(const char *display_id, char *out, size_t cap) {
    char   path[PATH_MAX];
    char   safe[64];
    size_t j = 0;
    restore_token_path(path, sizeof(path));
    for (size_t i = 0; display_id && display_id[i] && j < sizeof(safe) - 1; i++) {
        char c = display_id[i];
        safe[j++] = (isalnum((unsigned char)c) || c == '.' || c == '_' || c == '-') ? c : '_';
    }
    safe[j] = '\0';
    if (j == 0 || strcmp(safe, ".") == 0 || strcmp(safe, "..") == 0) {
        snprintf(safe, sizeof(safe), "unknown");
    }
    snprintf(out, cap, "%s.%s", path, safe);
}

static void load_restore_token(char *out, size_t cap) {
    char path[PATH_MAX];
    restore_token_path(path, sizeof(path));
    load_token_file(path, out, cap);
}

static void save_restore_token(const char *token) {
    char path[PATH_MAX];
    restore_token_path(path, sizeof(path));
    save_token_file(path, token);
}

/* Record which display the legacy single-file token belongs to. */
static void save_restore_token_display(const char *display_id) {
    char path[PATH_MAX];
    restore_token_display_path(path, sizeof(path));
    save_token_file(path, display_id);
}

static void load_restore_token_display(char *out, size_t cap) {
    char path[PATH_MAX];
    restore_token_display_path(path, sizeof(path));
    load_token_file(path, out, cap);
}

static void save_per_display_restore_token(const char *display_id, const char *token) {
    char path[PATH_MAX];
    if (!display_id || !display_id[0] || !token || !token[0]) {
        return;
    }
    per_display_token_path(display_id, path, sizeof(path));
    save_token_file(path, token);
}

/* Pick the restore token for `requested` (may be NULL/""). An empty
 * result means no usable cached token: let the portal show its dialog. */
static void load_restore_token_for(const char *requested, char *out, size_t cap) {
    out[0] = '\0';
    if (!requested || !requested[0]) {
        load_restore_token(out, cap);
        return;
    }
    char path[PATH_MAX];
    per_display_token_path(requested, path, sizeof(path));
    load_token_file(path, out, cap);
    if (out[0]) {
        fprintf(stderr, "[portal] using restore token cached for %s\n", requested);
        return;
    }
    char known[64];
    load_restore_token_display(known, sizeof(known));
    if (known[0]) {
        if (strcmp(known, requested) == 0) {
            load_restore_token(out, cap);
            if (out[0]) {
                fprintf(stderr, "[portal] using restore token cached for %s\n", requested);
            }
        } else {
            fprintf(stderr, "[portal] restore token is for %s, not requested %s; "
                            "prompting for fresh selection\n",
                    known, requested);
        }
        return;
    }
    /* Legacy token minted before per-display caching: the monitor it
     * restores is unknown, and trusting it would silently stream the
     * wrong output. Prompt once; stream identification then caches the
     * result under the display the user actually picked. */
    char legacy[512];
    load_restore_token(legacy, sizeof(legacy));
    if (legacy[0]) {
        fprintf(stderr, "[portal] saved restore token has no known display; "
                        "prompting for fresh selection (requested %s)\n",
                requested);
    }
}

/* Unlink cached token file(s) holding `token` (rejected by the portal). */
static void discard_restore_token(const char *token, const char *requested) {
    char path[PATH_MAX];
    char cur[512];
    if (!token || !token[0]) {
        return;
    }
    restore_token_path(path, sizeof(path));
    load_token_file(path, cur, sizeof(cur));
    if (strcmp(cur, token) == 0) {
        char dpath[PATH_MAX];
        unlink(path);
        restore_token_display_path(dpath, sizeof(dpath));
        unlink(dpath);
        fprintf(stderr, "[portal] discarded rejected restore token\n");
    }
    if (requested && requested[0]) {
        per_display_token_path(requested, path, sizeof(path));
        load_token_file(path, cur, sizeof(cur));
        if (strcmp(cur, token) == 0) {
            unlink(path);
            fprintf(stderr, "[portal] discarded rejected restore token for %s\n", requested);
        }
    }
}

static int portal_create_session(portal_session_t *ps) {
    char token[64];
    char stoken[64];
    /* Unique per session: the long-lived virtual-display keeper session
     * coexists with per-capture sessions in this process. */
    static atomic_uint g_session_seq;
    unsigned seq = atomic_fetch_add(&g_session_seq, 1u) + 1u;
    snprintf(stoken, sizeof(stoken), "tailremote_%u_%u", (unsigned)getpid(), seq);
    if (portal_request_begin(ps, token, sizeof(token)) != 0) {
        return -1;
    }
    if (portal_method(ps, PORTAL_IFACE, "CreateSession", "a{sv}", 2,
                      "handle_token", "s", token,
                      "session_handle_token", "s", stoken) != 0) {
        return -1;
    }
    int code = portal_request_wait(ps);
    if (code < 0) {
        return -4; /* wait interrupted (stop requested) or bus error */
    }
    if (code != 0) {
        fprintf(stderr, "[portal] CreateSession denied (code %d)\n", code);
        return code == 1 ? -3 : -1;
    }
    if (ps->res_session[0] == '\0') {
        fprintf(stderr, "[portal] CreateSession returned no session handle\n");
        return -1;
    }
    snprintf(ps->session_handle, sizeof(ps->session_handle), "%s", ps->res_session);
    return 0;
}

static int portal_select_sources(portal_session_t *ps, bool show_cursor) {
    char token[64];
    uint32_t cursor_mode = show_cursor ? PORTAL_CURSOR_EMBEDDED : PORTAL_CURSOR_HIDDEN;

    if (portal_request_begin(ps, token, sizeof(token)) != 0) {
        return -1;
    }

    int r;
    if (ps->restore_token[0]) {
        ps->restore_token_sent = true;
        r = portal_method(ps, PORTAL_IFACE, "SelectSources", "oa{sv}",
                          ps->session_handle, 6,
                          "handle_token", "s", token,
                          "types", "u", (uint32_t)PORTAL_SOURCE_MONITOR,
                          "multiple", "b", (int)0,
                          "cursor_mode", "u", cursor_mode,
                          "persist_mode", "u", (uint32_t)2,
                          "restore_token", "s", ps->restore_token);
    } else {
        r = portal_method(ps, PORTAL_IFACE, "SelectSources", "oa{sv}",
                          ps->session_handle, 5,
                          "handle_token", "s", token,
                          "types", "u", (uint32_t)PORTAL_SOURCE_MONITOR,
                          "multiple", "b", (int)0,
                          "cursor_mode", "u", cursor_mode,
                          "persist_mode", "u", (uint32_t)2);
    }
    if (r != 0) {
        return -1;
    }
    int code = portal_request_wait(ps);
    if (code < 0) {
        return -4; /* wait interrupted (stop requested) or bus error */
    }
    if (code != 0) {
        fprintf(stderr, "[portal] SelectSources denied (code %d)\n", code);
        return code == 1 ? -3 : -1;
    }
    return 0;
}

/* VIRTUAL source: KWin creates a real output (1920x1080, appended to the
 * layout) for the lifetime of the session. No dialog, no restore token;
 * resolution is not selectable through the portal. The cursor is always
 * embedded because the session is shared by every capture on the virtual
 * display, so per-capture cursor-mode restarts cannot apply. */
static int portal_select_sources_virtual(portal_session_t *ps) {
    char token[64];
    if (portal_request_begin(ps, token, sizeof(token)) != 0) {
        return -1;
    }
    int r = portal_method(ps, PORTAL_IFACE, "SelectSources", "oa{sv}",
                          ps->session_handle, 5,
                          "handle_token", "s", token,
                          "types", "u", (uint32_t)PORTAL_SOURCE_VIRTUAL,
                          "multiple", "b", (int)0,
                          "cursor_mode", "u", (uint32_t)PORTAL_CURSOR_EMBEDDED,
                          "persist_mode", "u", (uint32_t)0);
    if (r != 0) {
        return -1;
    }
    int code = portal_request_wait(ps);
    if (code < 0) {
        return -4;
    }
    if (code != 0) {
        fprintf(stderr, "[portal] SelectSources(VIRTUAL) denied (code %d)\n", code);
        return code == 1 ? -3 : -1;
    }
    return 0;
}

static int portal_start(portal_session_t *ps, bool save_restore) {
    char token[64];
    if (portal_request_begin(ps, token, sizeof(token)) != 0) {
        return -1;
    }
    if (portal_method(ps, PORTAL_IFACE, "Start", "osa{sv}",
                      ps->session_handle, "", 1,
                      "handle_token", "s", token) != 0) {
        return -1;
    }
    int code = portal_request_wait(ps);
    if (code < 0) {
        return -4; /* wait interrupted (stop requested) or bus error */
    }
    if (code == 1) {
        fprintf(stderr, "[portal] Start cancelled by user\n");
        return -3;
    }
    if (code != 0) {
        fprintf(stderr, "[portal] Start failed (code %d)\n", code);
        return -1;
    }
    if (!ps->res_has_stream) {
        fprintf(stderr, "[portal] Start returned no streams\n");
        return -1;
    }
    if (save_restore && ps->res_restore[0]) {
        save_restore_token(ps->res_restore);
        fprintf(stderr, "[portal] restore token saved (%zu bytes)\n",
                strlen(ps->res_restore));
    } else if (save_restore) {
        fprintf(stderr, "[portal] WARNING: no restore_token returned; "
                        "subsequent connections will re-prompt\n");
    }
    return 0;
}

static int portal_open_remote_fd(sd_bus *bus, const char *session_handle, int *fd_out) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(bus, PORTAL_DEST, PORTAL_PATH, PORTAL_IFACE,
                               "OpenPipeWireRemote", &err, &reply, "oa{sv}",
                               session_handle, 0);
    if (r < 0) {
        fprintf(stderr, "[portal] OpenPipeWireRemote failed: %s\n",
                err.message ? err.message : strerror(-r));
        sd_bus_error_free(&err);
        return -1;
    }
    sd_bus_error_free(&err);

    int32_t fd = -1;
    if (sd_bus_message_read(reply, "h", &fd) < 0 || fd < 0) {
        fprintf(stderr, "[portal] OpenPipeWireRemote returned no fd\n");
        sd_bus_message_unref(reply);
        return -1;
    }
    int dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    sd_bus_message_unref(reply);
    if (dup_fd < 0) {
        return -1;
    }
    *fd_out = dup_fd;
    return 0;
}

static int portal_open_remote(portal_session_t *ps) {
    return portal_open_remote_fd(ps->bus, ps->session_handle, &ps->pw_fd);
}

static void portal_inhibit(portal_session_t *ps) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(ps->bus, "org.freedesktop.ScreenSaver", "/ScreenSaver",
                               "org.freedesktop.ScreenSaver", "Inhibit", &err, &reply,
                               "ss", "tailremote", "Screen sharing active");
    if (r >= 0) {
        uint32_t cookie = 0;
        if (sd_bus_message_read(reply, "u", &cookie) >= 0) {
            ps->inhibit_cookie = cookie;
            ps->inhibited      = true;
        }
    }
    sd_bus_error_free(&err);
    if (reply) {
        sd_bus_message_unref(reply);
    }
}

static void portal_uninhibit(portal_session_t *ps) {
    if (!ps->inhibited || !ps->bus) {
        return;
    }
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    (void)sd_bus_call_method(ps->bus, "org.freedesktop.ScreenSaver", "/ScreenSaver",
                             "org.freedesktop.ScreenSaver", "UnInhibit", &err, &reply,
                             "u", ps->inhibit_cookie);
    sd_bus_error_free(&err);
    if (reply) {
        sd_bus_message_unref(reply);
    }
    ps->inhibited      = false;
    ps->inhibit_cookie = 0;
}

static void portal_close(portal_session_t *ps) {
    if (ps->resp_slot) {
        sd_bus_slot_unref(ps->resp_slot);
        ps->resp_slot = NULL;
    }
    portal_uninhibit(ps);
    if (ps->bus && ps->session_handle[0]) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        (void)sd_bus_call_method(ps->bus, PORTAL_DEST, ps->session_handle,
                                 PORTAL_SESSION_IFACE, "Close", &err, &reply, NULL);
        sd_bus_error_free(&err);
        if (reply) {
            sd_bus_message_unref(reply);
        }
    }
    ps->session_handle[0] = '\0';
    if (ps->pw_fd >= 0) {
        close(ps->pw_fd);
        ps->pw_fd = -1;
    }
    if (ps->bus) {
        sd_bus_flush_close_unref(ps->bus);
        ps->bus = NULL;
    }
}

static int portal_open_session(portal_session_t *ps, atomic_bool *stop_ref, bool show_cursor,
                               const char *requested_display, bool skip_restore_once) {
    memset(ps, 0, sizeof(*ps));
    ps->pw_fd    = -1;
    ps->stop_ref = stop_ref;

    int r = sd_bus_open_user(&ps->bus);
    if (r < 0) {
        fprintf(stderr, "[portal] user bus unavailable: %s\n", strerror(-r));
        ps->bus = NULL;
        return -1;
    }

    if (skip_restore_once) {
        fprintf(stderr, "[portal] retrying without restore token\n");
    } else {
        load_restore_token_for(requested_display, ps->restore_token,
                               sizeof(ps->restore_token));
    }

    int rc = portal_create_session(ps);
    if (rc != 0) {
        goto fail;
    }
    rc = portal_select_sources(ps, show_cursor);
    if (rc != 0) {
        goto fail;
    }
    rc = portal_start(ps, true);
    if (rc != 0) {
        goto fail;
    }
    rc = portal_open_remote(ps);
    if (rc != 0) {
        goto fail;
    }
    portal_inhibit(ps);
    return 0;

fail:
    portal_close(ps);
    return rc;
}

/* =========================================================================
 * Virtual display keeper
 *
 * KWin's VIRTUAL ScreenCast source creates a real wl_output that exists
 * only while its session lives, and windows/content land on that output.
 * A capture session therefore cannot start its own VIRTUAL session (it
 * would stream a second, empty output); instead one long-lived keeper
 * session owns the virtual output and each capture on the virtual display
 * fans out from the keeper's PipeWire node via its own
 * OpenPipeWireRemote call. Closing the keeper session removes the output.
 * ========================================================================= */

static pthread_mutex_t g_keeper_mu = PTHREAD_MUTEX_INITIALIZER;
static portal_session_t g_keeper_ps;
static bool             g_keeper_active;
static char             g_keeper_output[64];
static uint32_t         g_keeper_node;
static uint32_t         g_keeper_w;
static uint32_t         g_keeper_h;
static atomic_bool      g_keeper_stop; /* never set: keeper waits are not stoppable */

static void keeper_invalidate_disp_cache(void) {
    pthread_mutex_lock(&g_disp_mu);
    g_disp_cache_count = 0;
    g_disp_cache_us    = 0;
    pthread_mutex_unlock(&g_disp_mu);
}

/* Wake outputs that DPMS/idle turned off. KWin owns
 * org.freedesktop.ScreenSaver; SimulateUserActivity resets its idle
 * timer, which powers outputs back on before the first frames arrive. */
static void portal_wake_displays(void) {
    sd_bus *bus = NULL;
    if (sd_bus_open_user(&bus) < 0 || !bus) {
        return;
    }
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(bus, "org.freedesktop.ScreenSaver", "/ScreenSaver",
                               "org.freedesktop.ScreenSaver", "SimulateUserActivity",
                               &err, &reply, NULL);
    if (r < 0) {
        fprintf(stderr, "[portal] display wake failed: %s\n",
                err.message ? err.message : strerror(-r));
    }
    sd_bus_error_free(&err);
    if (reply) {
        sd_bus_message_unref(reply);
    }
    sd_bus_flush_close_unref(bus);
}

/* Caller holds g_keeper_mu. Requested geometry is advisory only: KWin
 * fixes VIRTUAL outputs at the size reported by Start (1920x1080). */
static int keeper_ensure_locked(int req_w, int req_h) {
    if (g_keeper_active) {
        return 0;
    }

    tr_display_t before[TR_MAX_OUTPUTS];
    int nb = portal_enum_outputs(before, TR_MAX_OUTPUTS);
    if (nb < 0) {
        nb = 0;
    }

    memset(&g_keeper_ps, 0, sizeof(g_keeper_ps));
    g_keeper_ps.pw_fd    = -1;
    g_keeper_ps.stop_ref = &g_keeper_stop;

    int rc = sd_bus_open_user(&g_keeper_ps.bus);
    if (rc < 0) {
        fprintf(stderr, "[portal] virtual keeper: user bus unavailable: %s\n",
                strerror(-rc));
        g_keeper_ps.bus = NULL;
        return -1;
    }

    rc = portal_create_session(&g_keeper_ps);
    if (rc == 0) {
        rc = portal_select_sources_virtual(&g_keeper_ps);
    }
    if (rc == 0) {
        rc = portal_start(&g_keeper_ps, false);
    }
    if (rc != 0) {
        fprintf(stderr, "[portal] virtual keeper session failed (rc %d)\n", rc);
        portal_close(&g_keeper_ps);
        return -1;
    }
    portal_inhibit(&g_keeper_ps);
    g_keeper_node = g_keeper_ps.res_node;
    g_keeper_w    = g_keeper_ps.res_w;
    g_keeper_h    = g_keeper_ps.res_h;

    /* The new wl_output appears asynchronously; poll for a Virtual-*
     * output that was not in the pre-session snapshot. */
    char out_name[64] = {0};
    for (int i = 0; i < 30 && !out_name[0]; i++) {
        tr_display_t now[TR_MAX_OUTPUTS];
        int n = portal_enum_outputs(now, TR_MAX_OUTPUTS);
        for (int j = 0; j < n && !out_name[0]; j++) {
            if (!portal_is_virtual_id(now[j].id)) {
                continue;
            }
            bool seen_before = false;
            for (int k = 0; k < nb; k++) {
                if (strcmp(now[j].id, before[k].id) == 0) {
                    seen_before = true;
                    break;
                }
            }
            if (!seen_before) {
                snprintf(out_name, sizeof(out_name), "%s", now[j].id);
            }
        }
        if (!out_name[0]) {
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 100000000L};
            nanosleep(&ts, NULL);
        }
    }
    if (!out_name[0]) {
        fprintf(stderr, "[portal] virtual session started but no new Virtual-* "
                        "output appeared\n");
        portal_close(&g_keeper_ps);
        return -1;
    }

    snprintf(g_keeper_output, sizeof(g_keeper_output), "%s", out_name);
    g_keeper_active = true;
    keeper_invalidate_disp_cache();
    if ((uint32_t)req_w != g_keeper_w || (uint32_t)req_h != g_keeper_h) {
        fprintf(stderr, "[portal] virtual display %s is %ux%u (KWin fixed; "
                        "requested %dx%d)\n",
                g_keeper_output, g_keeper_w, g_keeper_h, req_w, req_h);
    } else {
        fprintf(stderr, "[portal] virtual display %s (%ux%u) ready\n",
                g_keeper_output, g_keeper_w, g_keeper_h);
    }
    return 0;
}

/* =========================================================================
 * PipeWire stream (MemFd buffers)
 * ========================================================================= */

typedef struct {
    uint8_t *data;          /* owned SHM copy (MemFd mode) */
    size_t   cap;
    uint32_t w;
    uint32_t h;
    uint32_t stride;
    uint32_t drm_format;
    uint64_t drm_modifier;  /* DMA-BUF mode */
    uint64_t dmabuf_id;     /* stable per held buffer, VA-API cache key */
    int      dmabuf_fd;     /* dup'd fd owned by this slot, -1 when none */
    struct pw_buffer *pw_buf; /* held PipeWire buffer (DMA-BUF mode only) */
    bool     is_dmabuf;
    uint64_t seq;
    int      state;
} pslot_t;

typedef struct tr_capture {
    char         display_id[64];
    char         actual_display_id[64];
    int          target_fps;
    tr_frame_cb  on_frame;
    void        *userdata;

    pthread_t     thread;
    bool          thread_started;
    atomic_bool   started;
    atomic_bool   active;
    atomic_bool   stop_req;
    atomic_bool   settle_req;
    atomic_bool   show_cursor;
    atomic_bool   restart_req;
    /* One-shot: previous bring-up sent a restore token and it was
     * rejected, so the retry must prompt instead of replaying it. */
    atomic_bool   restore_token_skip_once;
    /* DMA-BUF capture: negotiated at stream setup when wanted (host enables
     * it only for VA-API sessions; NVENC cannot import the compositor's
     * buffers on hybrid hosts). Cleared permanently by
     * tr_capture_disable_dmabuf, which restarts the stream MemFd-only. */
    atomic_bool   dmabuf_wanted;
    atomic_bool   dmabuf_disabled;

    portal_session_t ps;
    bool             session_open;

    struct pw_thread_loop *pw_loop;
    struct pw_context     *pw_ctx;
    struct pw_core        *pw_core;
    struct pw_stream      *pw_stream;
    struct spa_hook        pw_hook;
    bool                   pw_started;

    uint32_t fmt_w;
    uint32_t fmt_h;
    uint32_t fmt_stride;
    uint32_t drm_fmt;
    uint64_t fmt_modifier;
    bool     format_ready;
    bool     dmabuf_logged;

    /* Stream diagnostics (tr_capture_get_stats); reset when the stream opens. */
    atomic_uint_fast64_t st_buffers;
    atomic_uint_fast64_t st_delivered;
    atomic_uint_fast64_t st_empty;
    atomic_uint_fast64_t st_corrupt;
    atomic_uint_fast64_t st_other;
    atomic_int           st_pw_state;

    pslot_t         slots[TR_BUF_SLOTS];
    pthread_mutex_t frame_mu;
    pthread_cond_t  frame_cv;
    uint64_t        seq_counter;
    int             cached_slot;
} tr_capture_t;

static pthread_once_t g_pw_once = PTHREAD_ONCE_INIT;

static void pw_init_once(void) {
    pw_init(NULL, NULL);
}

static uint32_t spa_format_to_drm(enum spa_video_format fmt) {
    switch (fmt) {
        case SPA_VIDEO_FORMAT_BGRx:
            return TR_DRM_FORMAT_XRGB8888;
        case SPA_VIDEO_FORMAT_BGRA:
            return TR_DRM_FORMAT_ARGB8888;
        case SPA_VIDEO_FORMAT_RGBx:
            return TR_DRM_FORMAT_XBGR8888;
        case SPA_VIDEO_FORMAT_RGBA:
            return TR_DRM_FORMAT_ABGR8888;
        default:
            return 0;
    }
}

/* Process-wide DMA-BUF ids: the VA-API encoder cache keys on
 * (fd, dmabuf_id), and an encoder can outlive a capture restart or display
 * switch, so ids must never repeat while the process lives. */
static atomic_uint_fast64_t g_next_dmabuf_id = 1;

/* Clear a slot's DMA-BUF ownership. Caller holds frame_mu. The held
 * PipeWire buffer, if any, is detached into *release (may be NULL) for the
 * caller to queue back after unlocking — queueing needs the PipeWire
 * thread-loop lock, and the process callback takes frame_mu while holding
 * that lock, so taking it under frame_mu would invert the lock order. */
static void slot_clear_dmabuf_locked(pslot_t *s, struct pw_buffer **release) {
    if (s->dmabuf_fd >= 0) {
        close(s->dmabuf_fd);
        s->dmabuf_fd = -1;
    }
    s->dmabuf_id     = 0;
    s->drm_modifier  = 0;
    s->is_dmabuf     = false;
    if (release) {
        *release   = s->pw_buf;
        s->pw_buf  = NULL;
    } else {
        /* Stream already destroyed (bring-up/destroy paths): the buffer
         * died with the PipeWire pool, just drop the pointer. */
        s->pw_buf = NULL;
    }
}

static void pw_queue_buffers(tr_capture_t *cap, struct pw_buffer **bufs, int n) {
    if (n <= 0 || !cap->pw_stream || !cap->pw_loop) {
        return;
    }
    pw_thread_loop_lock(cap->pw_loop);
    for (int i = 0; i < n; i++) {
        if (bufs[i]) {
            pw_stream_queue_buffer(cap->pw_stream, bufs[i]);
        }
    }
    pw_thread_loop_unlock(cap->pw_loop);
}

static void portal_slots_reset(tr_capture_t *cap) {
    pthread_mutex_lock(&cap->frame_mu);
    for (int i = 0; i < TR_BUF_SLOTS; i++) {
        slot_clear_dmabuf_locked(&cap->slots[i], NULL);
        cap->slots[i].state = SLOT_FREE;
        cap->slots[i].seq   = 0;
    }
    cap->cached_slot = -1;
    cap->dmabuf_logged = false;
    pthread_mutex_unlock(&cap->frame_mu);
}

static void on_pw_state_changed(void *data, enum pw_stream_state old,
                                enum pw_stream_state state, const char *error) {
    tr_capture_t *cap = (tr_capture_t *)data;
    atomic_store(&cap->st_pw_state, (int)state);
    fprintf(stderr, "[portal] pipewire stream %s -> %s\n",
            pw_stream_state_as_string(old), pw_stream_state_as_string(state));
    if (state == PW_STREAM_STATE_ERROR) {
        fprintf(stderr, "[portal] pipewire stream error: %s\n", error ? error : "unknown");
    }
    if (cap->pw_loop) {
        pw_thread_loop_signal(cap->pw_loop, false);
    }
}

static void on_pw_param_changed(void *data, uint32_t id, const struct spa_pod *param) {
    tr_capture_t *cap = (tr_capture_t *)data;
    if (id != SPA_PARAM_Format || !param) {
        return;
    }

    struct spa_video_info_raw info;
    memset(&info, 0, sizeof(info));
    if (spa_format_video_raw_parse(param, &info) < 0) {
        return;
    }
    uint32_t drm = spa_format_to_drm(info.format);
    if (drm == 0 || info.size.width == 0 || info.size.height == 0) {
        fprintf(stderr, "[portal] unsupported pipewire format\n");
        return;
    }

    bool want_dmabuf = atomic_load(&cap->dmabuf_wanted) && !atomic_load(&cap->dmabuf_disabled);

    pthread_mutex_lock(&cap->frame_mu);
    cap->fmt_w        = info.size.width;
    cap->fmt_h        = info.size.height;
    cap->fmt_stride   = info.size.width * 4;
    cap->drm_fmt      = drm;
    cap->fmt_modifier = info.modifier;
    cap->format_ready = true;
    cap->dmabuf_logged = false;
    pthread_mutex_unlock(&cap->frame_mu);

    uint8_t buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    const struct spa_pod *params[1];
    /* DMA-BUF mode holds buffers in slots until the encoder is done with
     * them (plus one settle cache), so ask for a deeper pool there. */
    uint32_t data_types = (1u << SPA_DATA_MemFd) | (want_dmabuf ? (1u << SPA_DATA_DmaBuf) : 0u);
    if (want_dmabuf) {
        params[0] = spa_pod_builder_add_object(&b,
            SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(6, 3, 8),
            SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
            SPA_PARAM_BUFFERS_dataType,
            SPA_POD_CHOICE_FLAGS_Int(data_types));
    } else {
        params[0] = spa_pod_builder_add_object(&b,
            SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
            SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
            SPA_PARAM_BUFFERS_dataType,
            SPA_POD_CHOICE_FLAGS_Int(data_types));
    }
    if (cap->pw_stream) {
        pw_stream_update_params(cap->pw_stream, params, 1);
    }
}

static void on_pw_process(void *data) {
    tr_capture_t *cap = (tr_capture_t *)data;
    if (!cap->pw_stream) {
        return;
    }

    struct pw_buffer *pb;
    while ((pb = pw_stream_dequeue_buffer(cap->pw_stream))) {
        atomic_fetch_add(&cap->st_buffers, 1);
        struct spa_buffer *sb = pb->buffer;
        if (!sb || sb->n_datas == 0 || !sb->datas[0].chunk) {
            atomic_fetch_add(&cap->st_other, 1);
            pw_stream_queue_buffer(cap->pw_stream, pb);
            continue;
        }
        /* Buffers the compositor flagged corrupted are not worth encoding. */
        struct spa_meta_header *mh =
            spa_buffer_find_meta_data(sb, SPA_META_Header, sizeof(*mh));
        if (mh && (mh->flags & SPA_META_HEADER_FLAG_CORRUPTED)) {
            atomic_fetch_add(&cap->st_corrupt, 1);
            pw_stream_queue_buffer(cap->pw_stream, pb);
            continue;
        }
        struct spa_data *d       = &sb->datas[0];
        bool             is_dma  = (d->type == SPA_DATA_DmaBuf && d->fd >= 0);
        bool             want_dma = atomic_load(&cap->dmabuf_wanted) &&
                                    !atomic_load(&cap->dmabuf_disabled);
        if (!is_dma && !d->data) {
            atomic_fetch_add(&cap->st_other, 1);
            pw_stream_queue_buffer(cap->pw_stream, pb);
            continue;
        }
        if (is_dma && !want_dma) {
            /* Stream negotiated before DMA-BUF was disabled: drop frames
             * until the MemFd restart lands. */
            atomic_fetch_add(&cap->st_other, 1);
            pw_stream_queue_buffer(cap->pw_stream, pb);
            continue;
        }
        uint32_t w        = 0;
        uint32_t h        = 0;
        uint32_t stride   = 0;
        uint32_t drm      = 0;
        uint64_t modifier = TR_DRM_MOD_INVALID;

        pthread_mutex_lock(&cap->frame_mu);
        if (cap->format_ready) {
            w        = cap->fmt_w;
            h        = cap->fmt_h;
            stride   = cap->fmt_stride;
            drm      = cap->drm_fmt;
            modifier = cap->fmt_modifier;
        }
        pthread_mutex_unlock(&cap->frame_mu);

        if (w == 0 || h == 0 || stride == 0) {
            atomic_fetch_add(&cap->st_other, 1);
            pw_stream_queue_buffer(cap->pw_stream, pb);
            continue;
        }
        if (d->chunk->stride > 0) {
            stride = (uint32_t)d->chunk->stride;
        }
        size_t need = (size_t)stride * h;
        if (!is_dma && d->chunk->size < need) {
            if (d->chunk->size == 0) {
                atomic_fetch_add(&cap->st_empty, 1); /* no new content */
            } else {
                atomic_fetch_add(&cap->st_other, 1);
            }
            pw_stream_queue_buffer(cap->pw_stream, pb);
            continue;
        }
        if (d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) {
            atomic_fetch_add(&cap->st_corrupt, 1);
            pw_stream_queue_buffer(cap->pw_stream, pb);
            continue;
        }

        int                slot = -1;
        struct pw_buffer  *evicted[TR_BUF_SLOTS];
        int                n_evicted = 0;
        pthread_mutex_lock(&cap->frame_mu);
        for (int i = 0; i < TR_BUF_SLOTS; i++) {
            if (cap->slots[i].state == SLOT_FREE) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            /* Evict the oldest ready frame that is not the settle cache. */
            int      oldest = -1;
            uint64_t best   = UINT64_MAX;
            for (int i = 0; i < TR_BUF_SLOTS; i++) {
                if (cap->slots[i].state == SLOT_READY && i != cap->cached_slot &&
                    cap->slots[i].seq < best) {
                    best   = cap->slots[i].seq;
                    oldest = i;
                }
            }
            if (oldest >= 0) {
                slot_clear_dmabuf_locked(&cap->slots[oldest], &evicted[n_evicted]);
                if (evicted[n_evicted]) {
                    n_evicted++;
                }
                cap->slots[oldest].state = SLOT_FREE;
                cap->slots[oldest].seq   = 0;
                slot = oldest;
            }
        }
        if (slot >= 0) {
            /* A FREE slot should already be clean; make sure no stale
             * DMA-BUF fd survives a previous mode. */
            slot_clear_dmabuf_locked(&cap->slots[slot], &evicted[n_evicted]);
            if (evicted[n_evicted]) {
                n_evicted++;
            }
            cap->slots[slot].state = SLOT_WRITING;
        }
        pthread_mutex_unlock(&cap->frame_mu);
        /* We're on the PipeWire thread: queueing evicted buffers here is
         * the normal process-callback context. */
        for (int i = 0; i < n_evicted; i++) {
            pw_stream_queue_buffer(cap->pw_stream, evicted[i]);
        }

        if (slot >= 0 && is_dma) {
            pslot_t *s      = &cap->slots[slot];
            int      dup_fd = fcntl((int)d->fd, F_DUPFD_CLOEXEC, 3);
            if (dup_fd < 0) {
                pthread_mutex_lock(&cap->frame_mu);
                s->state = SLOT_FREE;
                pthread_mutex_unlock(&cap->frame_mu);
                pw_stream_queue_buffer(cap->pw_stream, pb);
                continue;
            }
            pthread_mutex_lock(&cap->frame_mu);
            s->w            = w;
            s->h            = h;
            s->stride       = stride;
            s->drm_format   = drm;
            s->drm_modifier = (modifier == TR_DRM_MOD_INVALID) ? TR_DRM_MOD_LINEAR : modifier;
            s->dmabuf_fd    = dup_fd;
            s->dmabuf_id    = atomic_fetch_add(&g_next_dmabuf_id, 1);
            s->pw_buf       = pb; /* held until slot is recycled */
            s->is_dmabuf    = true;
            s->seq          = ++cap->seq_counter;
            s->state        = SLOT_READY;
            atomic_fetch_add(&cap->st_delivered, 1);
            if (!cap->dmabuf_logged) {
                cap->dmabuf_logged = true;
                fprintf(stderr,
                        "[portal] DMA-BUF stream: %ux%u stride=%u modifier=0x%llx\n",
                        w, h, stride, (unsigned long long)s->drm_modifier);
            }
            pthread_cond_broadcast(&cap->frame_cv);
            pthread_mutex_unlock(&cap->frame_mu);
            continue; /* pb deliberately NOT queued: slot owns it */
        }

        if (slot >= 0) {
            pslot_t *s = &cap->slots[slot];
            if (s->cap < need) {
                uint8_t *nb = (uint8_t *)realloc(s->data, need);
                if (nb) {
                    s->data = nb;
                    s->cap  = need;
                }
            }
            if (s->data && s->cap >= need) {
                memcpy(s->data, d->data, need);
                pthread_mutex_lock(&cap->frame_mu);
                s->w          = w;
                s->h          = h;
                s->stride     = stride;
                s->drm_format = drm;
                s->is_dmabuf  = false;
                s->seq        = ++cap->seq_counter;
                s->state      = SLOT_READY;
                atomic_fetch_add(&cap->st_delivered, 1);
                pthread_cond_broadcast(&cap->frame_cv);
                pthread_mutex_unlock(&cap->frame_mu);
            } else {
                pthread_mutex_lock(&cap->frame_mu);
                s->state = SLOT_FREE;
                pthread_mutex_unlock(&cap->frame_mu);
            }
        }
        pw_stream_queue_buffer(cap->pw_stream, pb);
    }
}

static const struct pw_stream_events k_stream_events = {
    .version       = PW_VERSION_STREAM_EVENTS,
    .state_changed = on_pw_state_changed,
    .param_changed = on_pw_param_changed,
    .process       = on_pw_process,
};

static int portal_pw_start(tr_capture_t *cap) {
    pthread_once(&g_pw_once, pw_init_once);

    cap->pw_loop = pw_thread_loop_new("tailremote-portal", NULL);
    if (!cap->pw_loop) {
        return -1;
    }
    if (pw_thread_loop_start(cap->pw_loop) < 0) {
        pw_thread_loop_destroy(cap->pw_loop);
        cap->pw_loop = NULL;
        return -1;
    }

    pw_thread_loop_lock(cap->pw_loop);
    cap->pw_ctx = pw_context_new(pw_thread_loop_get_loop(cap->pw_loop), NULL, 0);
    if (!cap->pw_ctx) {
        pw_thread_loop_unlock(cap->pw_loop);
        return -1;
    }
    if (cap->ps.pw_fd < 0) {
        pw_thread_loop_unlock(cap->pw_loop);
        return -1;
    }
    cap->pw_core = pw_context_connect_fd(cap->pw_ctx, cap->ps.pw_fd, NULL, 0);
    cap->ps.pw_fd = -1; /* ownership transferred */
    if (!cap->pw_core) {
        pw_thread_loop_unlock(cap->pw_loop);
        return -1;
    }

    cap->pw_stream = pw_stream_new(cap->pw_core, "tailremote-screen",
        pw_properties_new(PW_KEY_MEDIA_TYPE, "Video",
                          PW_KEY_MEDIA_CATEGORY, "Capture",
                          PW_KEY_MEDIA_ROLE, "Screen",
                          PW_KEY_APP_NAME, "tailremote",
                          NULL));
    if (!cap->pw_stream) {
        pw_thread_loop_unlock(cap->pw_loop);
        return -1;
    }
    pw_stream_add_listener(cap->pw_stream, &cap->pw_hook, &k_stream_events, cap);

    /* Diagnostics counts are per stream open. */
    atomic_store(&cap->st_buffers, 0);
    atomic_store(&cap->st_delivered, 0);
    atomic_store(&cap->st_empty, 0);
    atomic_store(&cap->st_corrupt, 0);
    atomic_store(&cap->st_other, 0);
    atomic_store(&cap->st_pw_state, 0);

    uint8_t buf[2048];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    struct spa_rectangle def = SPA_RECTANGLE(1920, 1080);
    struct spa_rectangle minr = SPA_RECTANGLE(1, 1);
    struct spa_rectangle maxr = SPA_RECTANGLE(16384, 16384);
    struct spa_fraction fr = SPA_FRACTION(60, 1);
    struct spa_fraction frmin = SPA_FRACTION(0, 1);
    struct spa_fraction frmax = SPA_FRACTION(240, 1);
    if (cap->ps.res_w > 0 && cap->ps.res_h > 0) {
        def = SPA_RECTANGLE((int32_t)cap->ps.res_w, (int32_t)cap->ps.res_h);
        minr = def;
        maxr = def;
    }
    if (cap->target_fps > 0) {
        fr = SPA_FRACTION(cap->target_fps, 1);
    }

    bool want_dmabuf = atomic_load(&cap->dmabuf_wanted) && !atomic_load(&cap->dmabuf_disabled);

    const struct spa_pod *params[1];
    if (want_dmabuf) {
        params[0] = spa_pod_builder_add_object(&b,
            SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format,
            SPA_POD_CHOICE_ENUM_Id(4,
                                   SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA,
                                   SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
            SPA_FORMAT_VIDEO_modifier,
            SPA_POD_CHOICE_ENUM_Long(3,
                                     TR_DRM_MOD_LINEAR,
                                     TR_DRM_MOD_INTEL_X_TILED,
                                     TR_DRM_MOD_INTEL_Y_TILED),
            SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&def, &minr, &maxr),
            SPA_FORMAT_VIDEO_framerate,
            SPA_POD_CHOICE_RANGE_Fraction(&fr, &frmin, &frmax));
    } else {
        params[0] = spa_pod_builder_add_object(&b,
            SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format,
            SPA_POD_CHOICE_ENUM_Id(4,
                                   SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA,
                                   SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
            SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&def, &minr, &maxr),
            SPA_FORMAT_VIDEO_framerate,
            SPA_POD_CHOICE_RANGE_Fraction(&fr, &frmin, &frmax));
    }

    int rc = pw_stream_connect(cap->pw_stream, PW_DIRECTION_INPUT, cap->ps.res_node,
                               PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS,
                               params, 1);
    if (rc < 0) {
        pw_thread_loop_unlock(cap->pw_loop);
        return -1;
    }
    pw_stream_set_active(cap->pw_stream, true);

    for (int i = 0; i < 10; i++) {
        enum pw_stream_state st = pw_stream_get_state(cap->pw_stream, NULL);
        if (st == PW_STREAM_STATE_PAUSED || st == PW_STREAM_STATE_STREAMING) {
            break;
        }
        if (st == PW_STREAM_STATE_ERROR) {
            pw_thread_loop_unlock(cap->pw_loop);
            return -1;
        }
        pw_thread_loop_timed_wait(cap->pw_loop, 1);
        if (atomic_load(&cap->stop_req)) {
            pw_thread_loop_unlock(cap->pw_loop);
            return -1;
        }
    }
    enum pw_stream_state st = pw_stream_get_state(cap->pw_stream, NULL);
    pw_thread_loop_unlock(cap->pw_loop);
    if (st != PW_STREAM_STATE_PAUSED && st != PW_STREAM_STATE_STREAMING) {
        fprintf(stderr, "[portal] pipewire stream failed to connect\n");
        return -1;
    }
    cap->pw_started = true;
    return 0;
}

/* Identify which enumerated output the portal stream actually is, by
 * matching the Start-response position/size against wl_output geometry.
 * The portal (and any restore token) chooses the real source; the viewer's
 * requested display_id is only a hint, so a mismatch is expected on KDE
 * whenever the token was minted for a different monitor. */
static void portal_identify_stream(tr_capture_t *cap) {
    portal_session_t *ps = &cap->ps;
    pthread_mutex_lock(&cap->frame_mu);
    cap->actual_display_id[0] = '\0';
    pthread_mutex_unlock(&cap->frame_mu);
    if (!ps->res_has_stream) {
        return;
    }

    tr_display_t list[TR_MAX_OUTPUTS];
    int          n = portal_list_displays(list, TR_MAX_OUTPUTS);
    const char  *actual = NULL;
    if (n > 0) {
        for (int i = 0; i < n && !actual; i++) {
            if (list[i].x == ps->res_x && list[i].y == ps->res_y) {
                actual = list[i].id;
            }
        }
        if (!actual && ps->res_w > 0) {
            const char *only = NULL;
            int         matches = 0;
            for (int i = 0; i < n; i++) {
                if ((uint32_t)list[i].width == ps->res_w &&
                    (uint32_t)list[i].height == ps->res_h) {
                    only = list[i].id;
                    matches++;
                }
            }
            if (matches == 1) {
                actual = only;
            }
        }
    }

    if (actual) {
        pthread_mutex_lock(&cap->frame_mu);
        snprintf(cap->actual_display_id, sizeof(cap->actual_display_id), "%s", actual);
        pthread_mutex_unlock(&cap->frame_mu);
        /* Cache the token under the display it actually streams, so a
         * later request for this display reconnects silently while any
         * other display prompts. portal_start already saved res_restore
         * to the legacy single token file. */
        const char *tok = ps->res_restore[0] ? ps->res_restore : ps->restore_token;
        if (tok[0]) {
            save_restore_token_display(actual);
            save_per_display_restore_token(actual, tok);
        }
        if (cap->display_id[0] && strcmp(actual, cap->display_id) != 0) {
            fprintf(stderr,
                    "[portal] WARNING: stream is %s (%ux%u @ %d,%d) but display "
                    "%s was requested; portal/restore-token selection wins\n",
                    actual, ps->res_w, ps->res_h, ps->res_x, ps->res_y,
                    cap->display_id);
        } else {
            fprintf(stderr, "[portal] stream is %s (%ux%u @ %d,%d)\n", actual,
                    ps->res_w, ps->res_h, ps->res_x, ps->res_y);
        }
    } else {
        fprintf(stderr,
                "[portal] stream identity unknown (%ux%u @ %d,%d), requested %s\n",
                ps->res_w, ps->res_h, ps->res_x, ps->res_y,
                cap->display_id[0] ? cap->display_id : "(none)");
    }
}

/* True when a restore token silently streamed a different output than the
 * requested one: the cached token demonstrably does not restore the
 * requested display (stale or mis-minted), so it must not be trusted again. */
static bool portal_stream_wrong_output(tr_capture_t *cap) {
    return cap->ps.restore_token_sent && cap->display_id[0] != '\0' &&
           cap->actual_display_id[0] != '\0' &&
           strcmp(cap->actual_display_id, cap->display_id) != 0;
}

/* True when the stream's identified output differs from the requested
 * display, however it was selected (restore token or dialog pick). */
static bool portal_stream_mismatched(tr_capture_t *cap) {
    return cap->display_id[0] != '\0' && cap->actual_display_id[0] != '\0' &&
           strcmp(cap->actual_display_id, cap->display_id) != 0;
}

/* Stream the keeper's virtual output: borrow a fresh PipeWire remote fd
 * from the keeper session and connect to its node. cap->ps carries no bus
 * or session handle, so the usual portal_close on stop is a no-op (the
 * keeper session - and the output - survive individual captures). */
static int portal_begin_stream_virtual(tr_capture_t *cap) {
    char out_name[64];
    uint32_t node, w, h;
    int32_t x = 0, y = 0;

    pthread_mutex_lock(&g_keeper_mu);
    if (!g_keeper_active && keeper_ensure_locked(1920, 1080) != 0) {
        pthread_mutex_unlock(&g_keeper_mu);
        return -1;
    }
    snprintf(out_name, sizeof(out_name), "%s", g_keeper_output);
    node = g_keeper_node;
    w    = g_keeper_w;
    h    = g_keeper_h;
    if (strcmp(cap->display_id, out_name) != 0) {
        fprintf(stderr, "[portal] requested virtual display %s superseded by %s\n",
                cap->display_id, out_name);
    }

    memset(&cap->ps, 0, sizeof(cap->ps));
    cap->ps.pw_fd          = -1;
    cap->ps.stop_ref       = &cap->stop_req;
    cap->ps.res_has_stream = true;
    cap->ps.res_node       = node;
    cap->ps.res_w          = w;
    cap->ps.res_h          = h;

    int fd = -1;
    int rc = portal_open_remote_fd(g_keeper_ps.bus, g_keeper_ps.session_handle, &fd);
    pthread_mutex_unlock(&g_keeper_mu);
    if (rc != 0) {
        return -1;
    }
    cap->ps.pw_fd = fd;

    tr_display_t list[TR_MAX_OUTPUTS];
    int n = portal_list_displays(list, TR_MAX_OUTPUTS);
    for (int i = 0; i < n; i++) {
        if (strcmp(list[i].id, out_name) == 0) {
            x = list[i].x;
            y = list[i].y;
            break;
        }
    }
    cap->ps.res_x = x;
    cap->ps.res_y = y;

    rc = portal_pw_start(cap);
    if (rc != 0) {
        portal_close(&cap->ps);
        cap->session_open = false;
        return -1;
    }
    cap->session_open = true;

    pthread_mutex_lock(&cap->frame_mu);
    snprintf(cap->actual_display_id, sizeof(cap->actual_display_id), "%s", out_name);
    pthread_mutex_unlock(&cap->frame_mu);
    fprintf(stderr, "[portal] streaming virtual display %s (%ux%u @ %d,%d)\n",
            out_name, w, h, x, y);
    return 0;
}

static int portal_begin_stream(tr_capture_t *cap, bool want_cursor) {
    if (portal_is_virtual_id(cap->display_id)) {
        if (portal_begin_stream_virtual(cap) == 0) {
            return 0;
        }
        fprintf(stderr, "[portal] virtual keeper unavailable for %s; falling "
                        "back to monitor selection\n",
                cap->display_id);
    }
    bool skip_token = atomic_exchange(&cap->restore_token_skip_once, false);
    int  rc         = portal_open_session(&cap->ps, &cap->stop_req, want_cursor,
                                          cap->display_id, skip_token);
    if (rc != 0) {
        if (cap->ps.restore_token_sent && (rc == -1 || rc == -3)) {
            /* Cached token explicitly rejected (portal error/cancel
             * response, as opposed to a wait interrupted by stop): drop
             * it and let the bring-up retry prompt for a fresh selection
             * instead of failing outright. -3 becomes retryable -1 here:
             * with a token sent there was no dialog for the user to
             * cancel, so this is a rejection, not a user cancel. */
            discard_restore_token(cap->ps.restore_token, cap->display_id);
            atomic_store(&cap->restore_token_skip_once, true);
            if (rc == -3) {
                rc = -1;
            }
        }
        return rc;
    }
    /* Wrong-output handling, looped with a bound:
     * - token-sent mismatch: the token cached for the requested display
     *   demonstrably streams a different output; discard it (otherwise
     *   every later request silently reuses it) and retry tokenless.
     * - dialog-pick mismatch: the user confirmed the wrong thumbnail
     *   (the dialog defaults to another output and the viewer's choice
     *   cannot be passed through the portal). Re-prompt immediately
     *   instead of accepting the wrong output and forcing the user to
     *   re-select the display in the viewer: up to 3 dialog picks per
     *   bring-up, then accept as-is. Cancelling the dialog aborts the
     *   bring-up, so the loop cannot trap the user. Picks that stream
     *   a different output still file their (valid) token under the
     *   actual display in portal_identify_stream. */
    int dialog_picks = 0;
    for (;;) {
        portal_identify_stream(cap);
        if (!portal_stream_mismatched(cap)) {
            break;
        }
        char stale_token[512];
        snprintf(stale_token, sizeof(stale_token), "%s", cap->ps.restore_token);
        if (portal_stream_wrong_output(cap)) {
            fprintf(stderr,
                    "[portal] token cached for %s streams %s; discarding it "
                    "and re-prompting for %s\n",
                    cap->display_id, cap->actual_display_id, cap->display_id);
            discard_restore_token(stale_token, cap->display_id);
        } else {
            dialog_picks++;
            if (dialog_picks >= 3) {
                fprintf(stderr,
                        "[portal] picked %s but %s was requested; accepting "
                        "after %d dialog picks\n",
                        cap->actual_display_id, cap->display_id, dialog_picks);
                break;
            }
            fprintf(stderr,
                    "[portal] picked %s but %s was requested; re-prompting "
                    "(pick %d)\n",
                    cap->actual_display_id, cap->display_id, dialog_picks + 1);
        }
        portal_close(&cap->ps);
        cap->session_open = false;
        rc = portal_open_session(&cap->ps, &cap->stop_req, want_cursor,
                                 cap->display_id, true);
        if (rc != 0) {
            return rc;
        }
    }
    rc = portal_pw_start(cap);
    if (rc != 0) {
        portal_close(&cap->ps);
        cap->session_open = false;
        return -1;
    }
    cap->session_open = true;
    return 0;
}

static void portal_pw_stop(tr_capture_t *cap) {
    if (cap->pw_stream) {
        pw_thread_loop_lock(cap->pw_loop);
        pw_stream_destroy(cap->pw_stream);
        cap->pw_stream = NULL;
        pw_thread_loop_unlock(cap->pw_loop);
    }
    if (cap->pw_core) {
        pw_thread_loop_lock(cap->pw_loop);
        pw_core_disconnect(cap->pw_core);
        cap->pw_core = NULL;
        pw_thread_loop_unlock(cap->pw_loop);
    }
    if (cap->pw_ctx) {
        pw_thread_loop_lock(cap->pw_loop);
        pw_context_destroy(cap->pw_ctx);
        cap->pw_ctx = NULL;
        pw_thread_loop_unlock(cap->pw_loop);
    }
    if (cap->pw_loop) {
        pw_thread_loop_stop(cap->pw_loop);
        pw_thread_loop_destroy(cap->pw_loop);
        cap->pw_loop = NULL;
    }
    cap->pw_started   = false;
    cap->format_ready = false;
    cap->fmt_modifier = TR_DRM_MOD_INVALID;
    cap->dmabuf_logged = false;
}

/* =========================================================================
 * Frame emission and pacing
 * ========================================================================= */

static void portal_emit_slot(tr_capture_t *cap, int idx, bool is_settle) {
    tr_frame_t f;
    int        old_cached;
    pslot_t   *s;

    pthread_mutex_lock(&cap->frame_mu);
    if (idx < 0 || idx >= TR_BUF_SLOTS) {
        pthread_mutex_unlock(&cap->frame_mu);
        return;
    }
    s = &cap->slots[idx];
    if (s->state != SLOT_READY || (!s->is_dmabuf && !s->data) ||
        (s->is_dmabuf && s->dmabuf_fd < 0)) {
        pthread_mutex_unlock(&cap->frame_mu);
        return;
    }
    s->state     = SLOT_READING;
    old_cached   = cap->cached_slot;
    if (!is_settle) {
        cap->cached_slot = idx;
    }

    memset(&f, 0, sizeof(f));
    f.width      = s->w;
    f.height     = s->h;
    f.stride     = s->stride;
    f.drm_format = s->drm_format;
    f.pts_us     = mono_us();
    f.is_settle  = is_settle;
    f.y_invert   = false;
    if (s->is_dmabuf) {
        /* Slot keeps owning the fd and holds the PipeWire buffer queued
         * nowhere until this slot is retired, so the encoder's import
         * stays valid for the whole callback (and settle replays). */
        f.is_dmabuf    = true;
        f.dmabuf_fd    = s->dmabuf_fd;
        f.dmabuf_id    = s->dmabuf_id;
        f.drm_modifier = s->drm_modifier;
        f.shm_data     = NULL;
        f.shm_size     = 0;
    } else {
        f.is_dmabuf    = false;
        f.dmabuf_fd    = -1;
        f.dmabuf_id    = 0;
        f.drm_modifier = 0;
        f.shm_data     = s->data;
        f.shm_size     = (size_t)s->stride * s->h;
    }
    pthread_mutex_unlock(&cap->frame_mu);

    if (cap->on_frame) {
        cap->on_frame(&f, cap->userdata);
    }

    struct pw_buffer *release = NULL;
    pthread_mutex_lock(&cap->frame_mu);
    s->state = SLOT_READY;
    if (!is_settle && old_cached >= 0 && old_cached != idx) {
        pslot_t *o = &cap->slots[old_cached];
        if (o->state == SLOT_READY) {
            slot_clear_dmabuf_locked(o, &release);
            o->state = SLOT_FREE;
            o->seq   = 0;
        }
    }
    pthread_mutex_unlock(&cap->frame_mu);
    if (release) {
        struct pw_buffer *one = release;
        pw_queue_buffers(cap, &one, 1);
    }
}

static int portal_newest_ready(tr_capture_t *cap) {
    int      newest = -1;
    uint64_t best   = 0;
    pthread_mutex_lock(&cap->frame_mu);
    for (int i = 0; i < TR_BUF_SLOTS; i++) {
        if (cap->slots[i].state == SLOT_READY && i != cap->cached_slot &&
            cap->slots[i].seq > best) {
            best   = cap->slots[i].seq;
            newest = i;
        }
    }
    pthread_mutex_unlock(&cap->frame_mu);
    return newest;
}

static void portal_cond_wait_ms(tr_capture_t *cap, int64_t ms) {
    if (ms < 0) {
        ms = 0;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t nsec = (int64_t)ts.tv_nsec + (ms % 1000) * 1000000LL;
    ts.tv_sec += (time_t)(ms / 1000) + (time_t)(nsec / 1000000000LL);
    ts.tv_nsec = (long)(nsec % 1000000000LL);

    pthread_mutex_lock(&cap->frame_mu);
    pthread_cond_timedwait(&cap->frame_cv, &cap->frame_mu, &ts);
    pthread_mutex_unlock(&cap->frame_mu);
}

/* Open (or re-open) the portal session + PipeWire stream. The ScreenCast
 * dialog runs on this thread: tr_capture_start must not block on user consent,
 * because callers may hold host locks while starting capture. */
static int portal_bring_up(tr_capture_t *cap) {
    portal_pw_stop(cap);
    if (cap->session_open || cap->ps.bus) {
        portal_close(&cap->ps);
        cap->session_open = false;
    }
    portal_slots_reset(cap);

    bool want_cursor = atomic_load(&cap->show_cursor);
    int  rc = portal_begin_stream(cap, want_cursor);
    if (rc != 0 && rc != -3 && !atomic_load(&cap->stop_req)) {
        /* Transient failure: retry once with the opposite cursor mode. */
        atomic_store(&cap->show_cursor, !want_cursor);
        rc = portal_begin_stream(cap, !want_cursor);
    }
    return rc;
}

static void *portal_capture_main(void *arg) {
    tr_capture_t *cap = (tr_capture_t *)arg;
    int           fps = cap->target_fps > 0 ? cap->target_fps : 30;
    int64_t frame_interval_us = 1000000LL / (int64_t)fps;
    int64_t next_allowed_us   = 0;
    int64_t last_settle_us    = 0;
    int     settle_remaining  = 0;
    bool    has_any_frame     = false;

    int  up = portal_bring_up(cap);
    if (up != 0) {
        if (!atomic_load(&cap->stop_req)) {
            fprintf(stderr, "[portal] capture %s\n",
                    up == -3 ? "cancelled by user" : "failed to start");
        }
        atomic_store(&cap->active, false);
        return NULL;
    }

    while (!atomic_load(&cap->stop_req)) {
        if (atomic_exchange(&cap->restart_req, false)) {
            if (portal_bring_up(cap) != 0) {
                if (!atomic_load(&cap->stop_req)) {
                    fprintf(stderr, "[portal] session restart failed\n");
                }
                break;
            }
            next_allowed_us   = 0;
            settle_remaining  = 0;
            has_any_frame     = false;
            continue;
        }

        int64_t now = mono_us();
        int64_t wait_ms = 200;
        if (settle_remaining > 0 && has_any_frame) {
            int idx = TR_SETTLE_STEPS - settle_remaining;
            if (idx < 0) idx = 0;
            if (idx >= TR_SETTLE_STEPS) idx = TR_SETTLE_STEPS - 1;
            int64_t due = last_settle_us + (int64_t)k_settle_intervals_ms[idx] * 1000LL;
            int64_t d = (due - now + 999) / 1000;
            if (d < wait_ms) wait_ms = d;
        }
        if (next_allowed_us > now) {
            int64_t d = (next_allowed_us - now + 999) / 1000;
            if (d < wait_ms) wait_ms = d;
        }
        portal_cond_wait_ms(cap, wait_ms);

        if (atomic_load(&cap->stop_req)) {
            break;
        }
        if (atomic_load(&cap->restart_req)) {
            continue;
        }

        now = mono_us();
        int newest = portal_newest_ready(cap);
        bool emitted = false;

        if (newest >= 0 && now >= next_allowed_us) {
            portal_emit_slot(cap, newest, false);
            next_allowed_us  = now + frame_interval_us;
            last_settle_us   = now;
            settle_remaining = TR_SETTLE_STEPS;
            has_any_frame    = true;
            emitted          = true;
        }

        if (!emitted && settle_remaining > 0 && has_any_frame) {
            int idx = TR_SETTLE_STEPS - settle_remaining;
            if (idx < 0) idx = 0;
            if (idx >= TR_SETTLE_STEPS) idx = TR_SETTLE_STEPS - 1;
            if (now >= last_settle_us + (int64_t)k_settle_intervals_ms[idx] * 1000LL) {
                int cached;
                pthread_mutex_lock(&cap->frame_mu);
                cached = cap->cached_slot;
                pthread_mutex_unlock(&cap->frame_mu);
                if (cached >= 0) {
                    portal_emit_slot(cap, cached, true);
                }
                last_settle_us = now;
                settle_remaining--;
            }
        }

        if (atomic_exchange(&cap->settle_req, false)) {
            settle_remaining = TR_SETTLE_STEPS;
            last_settle_us   = mono_us() - (int64_t)k_settle_intervals_ms[0] * 1000LL;
        }
    }

    atomic_store(&cap->active, false);
    return NULL;
}

/* =========================================================================
 * Public backend entry points
 * ========================================================================= */

static int portal_ensure_headless(int width, int height, int fps, float scale,
                                  char *out_name, size_t out_cap, bool *out_created) {
    (void)fps;
    (void)scale;
    if (out_created) *out_created = false;
    if (!out_name || out_cap == 0) {
        return -1;
    }
    pthread_mutex_lock(&g_keeper_mu);
    bool existed = g_keeper_active;
    int rc = keeper_ensure_locked(width, height);
    if (rc == 0) {
        snprintf(out_name, out_cap, "%s", g_keeper_output);
        if (out_created) *out_created = !existed;
    }
    pthread_mutex_unlock(&g_keeper_mu);
    if (rc == 0) {
        portal_wake_displays();
    }
    return rc;
}

static int portal_remove_headless(const char *name) {
    pthread_mutex_lock(&g_keeper_mu);
    if (!g_keeper_active) {
        pthread_mutex_unlock(&g_keeper_mu);
        return -1;
    }
    if (name && name[0] && strcmp(name, g_keeper_output) != 0 &&
        strcmp(name, "virtual") != 0 && strcmp(name, "TAILREMOTE") != 0) {
        pthread_mutex_unlock(&g_keeper_mu);
        return -1;
    }
    char gone[64];
    snprintf(gone, sizeof(gone), "%s", g_keeper_output);
    portal_close(&g_keeper_ps);
    g_keeper_active    = false;
    g_keeper_output[0] = '\0';
    g_keeper_node      = 0;
    g_keeper_w         = 0;
    g_keeper_h         = 0;
    keeper_invalidate_disp_cache();
    pthread_mutex_unlock(&g_keeper_mu);
    fprintf(stderr, "[portal] virtual display %s removed\n", gone);
    return 0;
}

static tr_capture_t *portal_create(const char *display_id, int target_fps,
                                   tr_frame_cb on_frame, void *userdata) {
    if (!on_frame) {
        return NULL;
    }
    tr_capture_t *cap = (tr_capture_t *)calloc(1, sizeof(*cap));
    if (!cap) {
        return NULL;
    }
    snprintf(cap->display_id, sizeof(cap->display_id), "%s",
             display_id ? display_id : "");
    cap->target_fps = target_fps > 0 ? target_fps : 30;
    cap->on_frame   = on_frame;
    cap->userdata   = userdata;

    atomic_init(&cap->started, false);
    atomic_init(&cap->active, false);
    atomic_init(&cap->stop_req, false);
    atomic_init(&cap->settle_req, false);
    atomic_init(&cap->show_cursor, true);
    atomic_init(&cap->restart_req, false);
    atomic_init(&cap->restore_token_skip_once, false);
    atomic_init(&cap->dmabuf_wanted, true);
    atomic_init(&cap->dmabuf_disabled, false);
    for (int i = 0; i < TR_BUF_SLOTS; i++) {
        cap->slots[i].dmabuf_fd = -1;
    }

    pthread_mutex_init(&cap->frame_mu, NULL);
    pthread_cond_init(&cap->frame_cv, NULL);
    cap->cached_slot = -1;
    cap->ps.pw_fd    = -1;
    return cap;
}

static int portal_start_capture(tr_capture_t *cap) {
    if (!cap) {
        return -1;
    }
    if (atomic_load(&cap->started)) {
        return 0;
    }

    atomic_store(&cap->stop_req, false);
    atomic_store(&cap->restart_req, false);
    atomic_store(&cap->restore_token_skip_once, false);
    portal_slots_reset(cap);

    /* Power outputs back on if idle/DPMS turned them off, so the first
     * frames are not black. */
    portal_wake_displays();

    /* The portal dialog is answered on the capture thread; blocking here would
     * freeze the host API while the user picks a screen. */
    if (pthread_create(&cap->thread, NULL, portal_capture_main, cap) != 0) {
        return -1;
    }
    cap->thread_started = true;
    atomic_store(&cap->started, true);
    atomic_store(&cap->active, true);
    return 0;
}

static void portal_stop_capture(tr_capture_t *cap) {
    if (!cap) {
        return;
    }
    if (!atomic_load(&cap->started)) {
        return;
    }
    atomic_store(&cap->stop_req, true);
    pthread_mutex_lock(&cap->frame_mu);
    pthread_cond_broadcast(&cap->frame_cv);
    pthread_mutex_unlock(&cap->frame_mu);

    if (cap->thread_started) {
        pthread_join(cap->thread, NULL);
        cap->thread_started = false;
    }
    portal_pw_stop(cap);
    portal_close(&cap->ps);
    cap->session_open = false;
    atomic_store(&cap->started, false);
    atomic_store(&cap->active, false);
}

static void portal_set_show_cursor(tr_capture_t *cap, bool show) {
    if (!cap) {
        return;
    }
    bool prev = atomic_exchange(&cap->show_cursor, show);
    if (prev == show || !atomic_load(&cap->started)) {
        return;
    }
    atomic_store(&cap->restart_req, true);
    pthread_mutex_lock(&cap->frame_mu);
    pthread_cond_broadcast(&cap->frame_cv);
    pthread_mutex_unlock(&cap->frame_mu);
}

static void portal_disable_dmabuf(tr_capture_t *cap) {
    if (!cap) {
        return;
    }
    /* Idempotent: the host calls this both pre-start (non-VA-API sessions)
     * and on encode failure. First call permanently stops offering
     * DMA-BUF and, when running, restarts the stream MemFd-only via the
     * capture thread (which also closes held slot fds/buffers). */
    if (atomic_exchange(&cap->dmabuf_disabled, true)) {
        return;
    }
    atomic_store(&cap->dmabuf_wanted, false);
    if (atomic_load(&cap->started)) {
        atomic_store(&cap->restart_req, true);
        pthread_mutex_lock(&cap->frame_mu);
        pthread_cond_broadcast(&cap->frame_cv);
        pthread_mutex_unlock(&cap->frame_mu);
    }
}

static void portal_actual_display_id(tr_capture_t *cap, char *out, size_t out_size) {
    if (!cap || !out || out_size == 0) {
        return;
    }
    pthread_mutex_lock(&cap->frame_mu);
    snprintf(out, out_size, "%s", cap->actual_display_id);
    pthread_mutex_unlock(&cap->frame_mu);
}

static void portal_request_settle(tr_capture_t *cap) {
    if (!cap) {
        return;
    }
    atomic_store(&cap->settle_req, true);
    pthread_mutex_lock(&cap->frame_mu);
    pthread_cond_broadcast(&cap->frame_cv);
    pthread_mutex_unlock(&cap->frame_mu);
}

static bool portal_get_stats(tr_capture_t *cap, tr_capture_stats_t *out) {
    if (!cap || !out) {
        return false;
    }
    out->buffers         = atomic_load(&cap->st_buffers);
    out->delivered       = atomic_load(&cap->st_delivered);
    out->skipped_empty   = atomic_load(&cap->st_empty);
    out->skipped_corrupt = atomic_load(&cap->st_corrupt);
    out->skipped_other   = atomic_load(&cap->st_other);
    out->state           = atomic_load(&cap->st_pw_state);
    return true;
}

static void portal_destroy(tr_capture_t *cap) {
    if (!cap) {
        return;
    }
    portal_stop_capture(cap);
    if (cap->ps.bus) {
        portal_close(&cap->ps);
    }
    for (int i = 0; i < TR_BUF_SLOTS; i++) {
        if (cap->slots[i].dmabuf_fd >= 0) {
            close(cap->slots[i].dmabuf_fd);
            cap->slots[i].dmabuf_fd = -1;
        }
        free(cap->slots[i].data);
        cap->slots[i].data = NULL;
    }
    pthread_mutex_destroy(&cap->frame_mu);
    pthread_cond_destroy(&cap->frame_cv);
    free(cap);
}

static pthread_once_t g_portal_avail_once = PTHREAD_ONCE_INIT;
static int            g_portal_available;

static void probe_portal_available(void) {
    g_portal_available = 0;
    const char *wl = getenv("WAYLAND_DISPLAY");
    const char *xr = getenv("XDG_RUNTIME_DIR");
    if ((!wl || !wl[0]) || (!xr || !xr[0])) {
        return;
    }

    sd_bus *bus = NULL;
    if (sd_bus_open_user(&bus) < 0 || !bus) {
        return;
    }
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                               "org.freedesktop.DBus", "NameHasOwner", &err, &reply,
                               "s", PORTAL_DEST);
    int has = 0;
    if (r >= 0 && reply) {
        (void)sd_bus_message_read(reply, "b", &has);
    }
    if (reply) {
        sd_bus_message_unref(reply);
    }
    sd_bus_error_free(&err);
    sd_bus_flush_close_unref(bus);
    g_portal_available = has ? 1 : 0;
}

int tr_capture_portal_available(void) {
    pthread_once(&g_portal_avail_once, probe_portal_available);
    return g_portal_available;
}

const tr_capture_backend_t tr_capture_backend_portal = {
    .name            = "portal",
    .list_displays   = portal_list_displays,
    .ensure_headless = portal_ensure_headless,
    .remove_headless = portal_remove_headless,
    .create          = portal_create,
    .start           = portal_start_capture,
    .stop            = portal_stop_capture,
    .set_show_cursor = portal_set_show_cursor,
    .disable_dmabuf  = portal_disable_dmabuf,
    .actual_display_id = portal_actual_display_id,
    .request_settle  = portal_request_settle,
    .get_stats       = portal_get_stats,
    .destroy         = portal_destroy,
};
