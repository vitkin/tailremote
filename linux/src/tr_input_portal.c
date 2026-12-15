#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/*
 * xdg-desktop-portal RemoteDesktop input backend (KDE Plasma 6 / Wayland).
 *
 * Flow (on a dedicated thread; create must not block on user consent):
 *   1. DBus RemoteDesktop portal: CreateSession / SelectDevices / Start.
 *   2. ConnectToEIS -> EIS fd -> libei sender context.
 *   3. Event loop: bind seat capabilities, start devices emulating on
 *      EI_EVENT_DEVICE_RESUMED, inject pointer/keyboard/scroll events from
 *      host threads (serialized with the ei lock).
 *
 * Absolute pointer coordinates are mapped through the EIS device region,
 * narrowed to the target wl_output rect when that rect lies inside the
 * region (per-output regions and whole-desktop regions both work).
 */

#include "tr_input.h"
#include "tr_input_backend.h"
#include "tr_input_keys.h"
#include "tr_input_textmap.h"
#ifdef TAILREMOTE_HAS_XKBCOMMON
#include <xkbcommon/xkbcommon.h>
#endif
#include "xdg-output-unstable-v1-client-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <libei.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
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
#include <unistd.h>
#include <wayland-client.h>

#define PORTAL_DEST       "org.freedesktop.portal.Desktop"
#define PORTAL_PATH       "/org/freedesktop/portal/desktop"
#define PORTAL_IFACE     "org.freedesktop.portal.RemoteDesktop"
#define PORTAL_REQ_IFACE "org.freedesktop.portal.Request"
#define PORTAL_SESSION_IFACE "org.freedesktop.portal.Session"

#define PORTAL_DEV_KEYBOARD 1u
#define PORTAL_DEV_POINTER  2u

#define TR_MAX_OUTPUTS 16

#ifdef TAILREMOTE_HAS_XKBCOMMON
/* One typable text result: either a direct (keycode, mods) tap, or a
 * dead-key tap followed by a base-key tap that composes into text.
 * Keycodes are evdev; mods are xkb modifier masks (Shift/Mod3/Mod5 bits). */
struct xkb_tap_entry {
    char     text[8];        /* UTF-8 result (NUL-terminated) */
    uint32_t keycode;        /* base key evdev code */
    uint32_t mods;           /* base modifiers mask */
    uint32_t dead_keycode;   /* 0 = direct tap only */
    uint32_t dead_mods;
};
#endif

struct tr_input_portal {
    pthread_mutex_t lock; /* serializes all libei + inhibit sd-bus calls */
    pthread_t       thread;
    bool            thread_started;
    atomic_bool     stop_req;

    /* Portal session (owned by the ei thread) */
    sd_bus     *bus;
    sd_bus_slot *resp_slot;
    char        session_handle[512];
    char        req_path[512];
    char        restore_token[512];
    bool        resp_done;
    uint32_t    resp_code;
    char        res_session[512];
    char        res_restore[512];
    int         eis_fd;

    /* libei sender */
    struct ei        *ei;
    struct ei_device *abs_dev;
    struct ei_device *rel_dev;
    struct ei_device *kbd_dev;
    struct ei_device *btn_dev;    /* first BUTTON device (fallback) */
    struct ei_device *scroll_dev; /* first SCROLL device (fallback) */
    uint32_t          emu_seq;
    bool              ready;

    /* Absolute mapping: EIS region rect, narrowed to target output. */
    double region_x, region_y, region_w, region_h;
    bool   has_region;
    char   target_name[64];
    int32_t tgt_x, tgt_y, tgt_w, tgt_h;
    bool    tgt_known;
    bool    tgt_enumerated;
    double  last_norm_x, last_norm_y;
    bool    has_last;

    uint32_t held_buttons;      /* bitmask by DOM button_index (0..4) */
    uint64_t pressed_keys[4];   /* bitset for Linux evdev keycodes 0..255 */

#ifdef TAILREMOTE_HAS_XKBCOMMON
    /* Receiver keymap (ei_device_keyboard_get_keymap) driving soft-keyboard
     * text: entries map UTF-8 text to (keycode, modifier mask) taps. */
    struct xkb_context *xkb_ctx;
    struct xkb_keymap  *xkb_map;
    struct xkb_tap_entry *xkb_entries;
    size_t              xkb_nentries;
    uint32_t            xkb_mod_bits[3]; /* Shift, Mod5, Mod3 mask bits (0 = absent) */
    uint32_t            xkb_mod_key[3];  /* evdev keycode pressing each bit */
#endif

    /* Idle inhibit via org.freedesktop.ScreenSaver on its own connection */
    sd_bus  *inhibit_bus;
    uint32_t inhibit_cookie;
    bool     inhibited;
};

/* =========================================================================
 * Portal D-Bus handshake (RemoteDesktop)
 * ========================================================================= */

static bool variant_read_string(sd_bus_message *m, const char *key, const char *want,
                                char *out, size_t cap) {
    if (strcmp(key, want) != 0) {
        return false;
    }
    char type = 0;
    if (sd_bus_message_peek_type(m, &type, NULL) < 0 || type != 's') {
        return false;
    }
    const char *val = NULL;
    if (sd_bus_message_read(m, "s", &val) >= 0 && val) {
        snprintf(out, cap, "%s", val);
    }
    return true;
}

static void parse_response_results(struct tr_input_portal *in, sd_bus_message *m) {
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
            bool consumed = false;
            if (key) {
                if (variant_read_string(m, key, "session_handle",
                                        in->res_session, sizeof(in->res_session))) {
                    consumed = true;
                } else if (variant_read_string(m, key, "restore_token",
                                               in->res_restore, sizeof(in->res_restore))) {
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
    struct tr_input_portal *in = (struct tr_input_portal *)userdata;
    uint32_t code = 2;
    in->res_session[0] = '\0';
    in->res_restore[0] = '\0';
    if (sd_bus_message_read(m, "u", &code) >= 0 && code == 0) {
        parse_response_results(in, m);
    }
    in->resp_code = code;
    in->resp_done = true;
    return 0;
}

static void build_request_path(struct tr_input_portal *in, const char *token,
                               char *out, size_t cap) {
    const char *uniq = NULL;
    (void)sd_bus_get_unique_name(in->bus, &uniq);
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

static int portal_request_begin(struct tr_input_portal *in, char *token, size_t token_cap) {
    static atomic_uint req_counter;
    unsigned id = atomic_fetch_add(&req_counter, 1);
    snprintf(token, token_cap, "trin%u_%u", (unsigned)getpid(), id);
    build_request_path(in, token, in->req_path, sizeof(in->req_path));

    in->resp_done = false;
    in->resp_code = 2;
    if (in->resp_slot) {
        sd_bus_slot_unref(in->resp_slot);
        in->resp_slot = NULL;
    }
    int r = sd_bus_match_signal(in->bus, &in->resp_slot, PORTAL_DEST, in->req_path,
                                PORTAL_REQ_IFACE, "Response",
                                on_portal_response, in);
    if (r < 0) {
        fprintf(stderr, "[portal-input] match Response failed: %s\n", strerror(-r));
        return -1;
    }
    return 0;
}

static int portal_request_wait(struct tr_input_portal *in) {
    int rc = -1;
    for (;;) {
        if (in->resp_done) {
            rc = (int)in->resp_code;
            break;
        }
        if (atomic_load(&in->stop_req)) {
            rc = -2;
            break;
        }
        int r = sd_bus_process(in->bus, NULL);
        if (r < 0) {
            fprintf(stderr, "[portal-input] bus process failed: %s\n", strerror(-r));
            break;
        }
        if (in->resp_done) {
            rc = (int)in->resp_code;
            break;
        }
        if (r > 0) {
            continue;
        }
        r = sd_bus_wait(in->bus, 200000);
        if (r < 0 && errno != EINTR) {
            fprintf(stderr, "[portal-input] bus wait failed: %s\n", strerror(errno));
            break;
        }
    }
    if (in->resp_slot) {
        sd_bus_slot_unref(in->resp_slot);
        in->resp_slot = NULL;
    }
    return rc;
}

static int portal_method(struct tr_input_portal *in, const char *member,
                         const char *signature, ...) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    va_list ap;
    va_start(ap, signature);
    int r = sd_bus_call_methodv(in->bus, PORTAL_DEST, PORTAL_PATH, PORTAL_IFACE, member,
                                &err, &reply, signature, ap);
    va_end(ap);
    if (r < 0) {
        fprintf(stderr, "[portal-input] %s failed: %s\n", member,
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
        snprintf(out, cap, "%s/tailremote/portal-input-restore-token", state);
        return;
    }
    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(out, cap, "%s/.local/state/tailremote/portal-input-restore-token", home);
        return;
    }
    out[0] = '\0';
}

static void load_restore_token(char *out, size_t cap) {
    out[0] = '\0';
    char path[PATH_MAX];
    restore_token_path(path, sizeof(path));
    if (!path[0]) {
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

static void save_restore_token(const char *token) {
    if (!token || !token[0]) {
        return;
    }
    char path[PATH_MAX];
    restore_token_path(path, sizeof(path));
    if (!path[0]) {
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
    ssize_t ign = write(fd, token, strlen(token));
    (void)ign;
    close(fd);
}

static int portal_create_session(struct tr_input_portal *in) {
    char token[64];
    char stoken[64];
    snprintf(stoken, sizeof(stoken), "tailremote_input_%u", (unsigned)getpid());
    if (portal_request_begin(in, token, sizeof(token)) != 0) {
        return -1;
    }
    if (portal_method(in, "CreateSession", "a{sv}", 2,
                      "handle_token", "s", token,
                      "session_handle_token", "s", stoken) != 0) {
        return -1;
    }
    int code = portal_request_wait(in);
    if (code < 0) {
        return -1;
    }
    if (code != 0) {
        fprintf(stderr, "[portal-input] CreateSession denied (code %d)\n", code);
        return code == 1 ? -3 : -1;
    }
    if (in->res_session[0] == '\0') {
        fprintf(stderr, "[portal-input] CreateSession returned no session handle\n");
        return -1;
    }
    snprintf(in->session_handle, sizeof(in->session_handle), "%s", in->res_session);
    return 0;
}

static int portal_select_devices(struct tr_input_portal *in) {
    char token[64];
    if (portal_request_begin(in, token, sizeof(token)) != 0) {
        return -1;
    }

    /* Send both "devices" (portal spec) and "types" (what the KDE impl
     * reads); the frontend passes options through, so KDE-only clients
     * sending just "devices" fail with "no devices to remotely control". */
    const uint32_t devs = (uint32_t)(PORTAL_DEV_KEYBOARD | PORTAL_DEV_POINTER);
    int r;
    if (in->restore_token[0]) {
        r = portal_method(in, "SelectDevices", "oa{sv}",
                          in->session_handle, 5,
                          "handle_token", "s", token,
                          "devices", "u", devs,
                          "types", "u", devs,
                          "persist_mode", "u", (uint32_t)2,
                          "restore_token", "s", in->restore_token);
    } else {
        r = portal_method(in, "SelectDevices", "oa{sv}",
                          in->session_handle, 4,
                          "handle_token", "s", token,
                          "devices", "u", devs,
                          "types", "u", devs,
                          "persist_mode", "u", (uint32_t)2);
    }
    if (r != 0) {
        return -1;
    }
    int code = portal_request_wait(in);
    if (code < 0) {
        return -1;
    }
    if (code != 0) {
        fprintf(stderr, "[portal-input] SelectDevices denied (code %d)\n", code);
        return code == 1 ? -3 : -1;
    }
    return 0;
}

static int portal_start_session(struct tr_input_portal *in) {
    char token[64];
    if (portal_request_begin(in, token, sizeof(token)) != 0) {
        return -1;
    }
    if (portal_method(in, "Start", "osa{sv}",
                      in->session_handle, "", 1,
                      "handle_token", "s", token) != 0) {
        return -1;
    }
    int code = portal_request_wait(in);
    if (code < 0) {
        return -1;
    }
    if (code == 1) {
        fprintf(stderr, "[portal-input] Start cancelled by user\n");
        return -3;
    }
    if (code != 0) {
        fprintf(stderr, "[portal-input] Start failed (code %d)\n", code);
        return -1;
    }
    if (in->res_restore[0]) {
        save_restore_token(in->res_restore);
        fprintf(stderr, "[portal-input] restore token saved (%zu bytes)\n",
                strlen(in->res_restore));
    } else {
        fprintf(stderr, "[portal-input] WARNING: no restore_token returned; "
                        "subsequent connections will re-prompt\n");
    }
    return 0;
}

static int portal_connect_eis(struct tr_input_portal *in) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(in->bus, PORTAL_DEST, PORTAL_PATH, PORTAL_IFACE,
                               "ConnectToEIS", &err, &reply, "oa{sv}",
                               in->session_handle, 0);
    if (r < 0) {
        fprintf(stderr, "[portal-input] ConnectToEIS failed: %s\n",
                err.message ? err.message : strerror(-r));
        sd_bus_error_free(&err);
        return -1;
    }
    sd_bus_error_free(&err);

    int32_t fd = -1;
    if (sd_bus_message_read(reply, "h", &fd) < 0 || fd < 0) {
        fprintf(stderr, "[portal-input] ConnectToEIS returned no fd\n");
        sd_bus_message_unref(reply);
        return -1;
    }
    int dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    sd_bus_message_unref(reply);
    if (dup_fd < 0) {
        return -1;
    }
    in->eis_fd = dup_fd;
    return 0;
}

static void portal_close_session(struct tr_input_portal *in) {
    if (in->resp_slot) {
        sd_bus_slot_unref(in->resp_slot);
        in->resp_slot = NULL;
    }
    if (in->bus && in->session_handle[0]) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        (void)sd_bus_call_method(in->bus, PORTAL_DEST, in->session_handle,
                                 PORTAL_SESSION_IFACE, "Close", &err, &reply, NULL);
        sd_bus_error_free(&err);
        if (reply) {
            sd_bus_message_unref(reply);
        }
    }
    in->session_handle[0] = '\0';
    if (in->eis_fd >= 0) {
        close(in->eis_fd);
        in->eis_fd = -1;
    }
    if (in->bus) {
        sd_bus_flush_close_unref(in->bus);
        in->bus = NULL;
    }
}

/* =========================================================================
 * Target output enumeration (for absolute-pointer region mapping)
 * ========================================================================= */

typedef struct {
    char    name[64];
    int32_t x, y;
    int32_t logical_w, logical_h;
    int32_t phys_w, phys_h;
} tgt_output_t;

typedef struct {
    struct zxdg_output_manager_v1 *xdg_mgr;
    tgt_output_t                   outputs[TR_MAX_OUTPUTS];
    tgt_output_t                  *by_output[TR_MAX_OUTPUTS]; /* parallel to wl_output bind order */
    struct wl_output              *wl_outputs[TR_MAX_OUTPUTS];
    int                            count;
} tgt_enum_t;

static void tgt_on_geometry(void *data, struct wl_output *wl_output,
                            int32_t x, int32_t y, int32_t pw, int32_t ph,
                            int32_t subpixel, const char *make, const char *model,
                            int32_t transform) {
    (void)wl_output; (void)pw; (void)ph; (void)subpixel;
    (void)make; (void)model; (void)transform;
    tgt_output_t *o = (tgt_output_t *)data;
    o->x = x;
    o->y = y;
}

static void tgt_on_mode(void *data, struct wl_output *wl_output,
                        uint32_t flags, int32_t width, int32_t height, int32_t refresh) {
    (void)wl_output; (void)refresh;
    tgt_output_t *o = (tgt_output_t *)data;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        o->phys_w = width;
        o->phys_h = height;
    }
}

static void tgt_on_done(void *data, struct wl_output *wl_output) {
    (void)data; (void)wl_output;
}

static void tgt_on_scale(void *data, struct wl_output *wl_output, int32_t factor) {
    (void)data; (void)wl_output; (void)factor;
}

static void tgt_on_name(void *data, struct wl_output *wl_output, const char *name) {
    (void)wl_output;
    tgt_output_t *o = (tgt_output_t *)data;
    if (name) {
        snprintf(o->name, sizeof(o->name), "%s", name);
    }
}

static void tgt_on_description(void *data, struct wl_output *wl_output, const char *desc) {
    (void)data; (void)wl_output; (void)desc;
}

static const struct wl_output_listener k_tgt_output_listener = {
    .geometry    = tgt_on_geometry,
    .mode        = tgt_on_mode,
    .done        = tgt_on_done,
    .scale       = tgt_on_scale,
    .name        = tgt_on_name,
    .description = tgt_on_description,
};

static void tgt_on_xdg_position(void *data, struct zxdg_output_v1 *xdg_output,
                                int32_t x, int32_t y) {
    (void)xdg_output;
    tgt_output_t *o = (tgt_output_t *)data;
    o->x = x;
    o->y = y;
}

static void tgt_on_xdg_size(void *data, struct zxdg_output_v1 *xdg_output,
                            int32_t width, int32_t height) {
    (void)xdg_output;
    tgt_output_t *o = (tgt_output_t *)data;
    o->logical_w = width;
    o->logical_h = height;
}

static void tgt_on_xdg_done(void *data, struct zxdg_output_v1 *xdg_output) {
    (void)data; (void)xdg_output;
}

static void tgt_on_xdg_name(void *data, struct zxdg_output_v1 *xdg_output, const char *name) {
    (void)xdg_output;
    tgt_output_t *o = (tgt_output_t *)data;
    if (name && o->name[0] == '\0') {
        snprintf(o->name, sizeof(o->name), "%s", name);
    }
}

static void tgt_on_xdg_description(void *data, struct zxdg_output_v1 *xdg_output,
                                   const char *desc) {
    (void)data; (void)xdg_output; (void)desc;
}

static const struct zxdg_output_v1_listener k_tgt_xdg_listener = {
    .logical_position  = tgt_on_xdg_position,
    .logical_size      = tgt_on_xdg_size,
    .done              = tgt_on_xdg_done,
    .name              = tgt_on_xdg_name,
    .description       = tgt_on_xdg_description,
};

static void tgt_on_global(void *data, struct wl_registry *registry, uint32_t name,
                          const char *interface, uint32_t version) {
    tgt_enum_t *ctx = (tgt_enum_t *)data;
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
        tgt_output_t *o = &ctx->outputs[ctx->count];
        memset(o, 0, sizeof(*o));
        ctx->wl_outputs[ctx->count] = out;
        ctx->by_output[ctx->count]  = o;
        wl_output_add_listener(out, &k_tgt_output_listener, o);
        ctx->count++;
    } else if (strcmp(interface, zxdg_output_manager_v1_interface.name) == 0) {
        uint32_t bind_ver = version < 3 ? version : 3;
        ctx->xdg_mgr = (struct zxdg_output_manager_v1 *)wl_registry_bind(
            registry, name, &zxdg_output_manager_v1_interface, bind_ver);
    }
}

static void tgt_on_global_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data; (void)registry; (void)name;
}

static const struct wl_registry_listener k_tgt_registry_listener = {
    .global        = tgt_on_global,
    .global_remove = tgt_on_global_remove,
};

/* Enumerate outputs on a private Wayland connection; find target_name
 * (or the first output when target_name is empty). Lock must be held. */
static void portal_enumerate_target(struct tr_input_portal *in) {
    in->tgt_enumerated = true;
    in->tgt_known      = false;

    struct wl_display *dpy = wl_display_connect(NULL);
    if (!dpy) {
        return;
    }
    tgt_enum_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    struct wl_registry *registry = wl_display_get_registry(dpy);
    if (!registry) {
        wl_display_disconnect(dpy);
        return;
    }
    wl_registry_add_listener(registry, &k_tgt_registry_listener, &ctx);
    if (wl_display_roundtrip(dpy) < 0) {
        wl_registry_destroy(registry);
        wl_display_disconnect(dpy);
        return;
    }

    struct zxdg_output_v1 *xdg_outs[TR_MAX_OUTPUTS];
    memset(xdg_outs, 0, sizeof(xdg_outs));
    if (ctx.xdg_mgr) {
        for (int i = 0; i < ctx.count; i++) {
            xdg_outs[i] = zxdg_output_manager_v1_get_xdg_output(ctx.xdg_mgr,
                                                                ctx.wl_outputs[i]);
            if (xdg_outs[i]) {
                zxdg_output_v1_add_listener(xdg_outs[i], &k_tgt_xdg_listener,
                                            ctx.by_output[i]);
            }
        }
        (void)wl_display_roundtrip(dpy);
        (void)wl_display_roundtrip(dpy);
    }

    tgt_output_t *found = NULL;
    for (int i = 0; i < ctx.count && !found; i++) {
        tgt_output_t *o = &ctx.outputs[i];
        if (in->target_name[0]) {
            if (strcmp(o->name, in->target_name) == 0) {
                found = o;
            }
        } else if (i == 0) {
            found = o;
        }
    }

    if (found) {
        int32_t w = found->logical_w > 0 ? found->logical_w : found->phys_w;
        int32_t h = found->logical_h > 0 ? found->logical_h : found->phys_h;
        if (w > 0 && h > 0) {
            in->tgt_x     = found->x;
            in->tgt_y     = found->y;
            in->tgt_w     = w;
            in->tgt_h     = h;
            in->tgt_known = true;
            fprintf(stderr,
                    "[portal-input] target output %s at %d,%d %dx%d\n",
                    found->name[0] ? found->name : "(unnamed)",
                    in->tgt_x, in->tgt_y, in->tgt_w, in->tgt_h);
        }
    }

    for (int i = 0; i < ctx.count; i++) {
        if (xdg_outs[i]) {
            zxdg_output_v1_destroy(xdg_outs[i]);
        }
        if (ctx.wl_outputs[i]) {
            wl_output_destroy(ctx.wl_outputs[i]);
        }
    }
    if (ctx.xdg_mgr) {
        zxdg_output_manager_v1_destroy(ctx.xdg_mgr);
    }
    wl_registry_destroy(registry);
    wl_display_disconnect(dpy);
}

/* =========================================================================
 * libei event handling (ei thread, in->lock held)
 * ========================================================================= */

static bool device_has(struct ei_device *dev, enum ei_device_capability cap) {
    return dev && ei_device_has_capability(dev, cap);
}

static void capture_region(struct tr_input_portal *in, struct ei_device *dev) {
    struct ei_region *r = ei_device_get_region(dev, 0);
    if (r) {
        in->region_x = (double)ei_region_get_x(r);
        in->region_y = (double)ei_region_get_y(r);
        in->region_w = (double)ei_region_get_width(r);
        in->region_h = (double)ei_region_get_height(r);
        in->has_region = in->region_w > 0 && in->region_h > 0;
        fprintf(stderr, "[portal-input] device %s region raw %u,%u %ux%u\n",
                ei_device_get_name(dev) ? ei_device_get_name(dev) : "(unnamed)",
                ei_region_get_x(r), ei_region_get_y(r),
                ei_region_get_width(r), ei_region_get_height(r));
        for (uint32_t i = 1;; i++) {
            struct ei_region *ri = ei_device_get_region(dev, i);
            if (!ri) {
                break;
            }
            fprintf(stderr, "[portal-input] device region[%u] raw %u,%u %ux%u\n", i,
                    ei_region_get_x(ri), ei_region_get_y(ri),
                    ei_region_get_width(ri), ei_region_get_height(ri));
        }
    }
}

static void store_device(struct tr_input_portal *in, struct ei_device *dev) {
    const char *cname = ei_device_get_name(dev);
    fprintf(stderr,
            "[portal-input] device added: %s caps ptr=%d abs=%d kbd=%d scroll=%d btn=%d\n",
            cname ? cname : "(unnamed)",
            device_has(dev, EI_DEVICE_CAP_POINTER) ? 1 : 0,
            device_has(dev, EI_DEVICE_CAP_POINTER_ABSOLUTE) ? 1 : 0,
            device_has(dev, EI_DEVICE_CAP_KEYBOARD) ? 1 : 0,
            device_has(dev, EI_DEVICE_CAP_SCROLL) ? 1 : 0,
            device_has(dev, EI_DEVICE_CAP_BUTTON) ? 1 : 0);

    if (device_has(dev, EI_DEVICE_CAP_KEYBOARD) && !in->kbd_dev) {
        in->kbd_dev = ei_device_ref(dev);
    }
    if (device_has(dev, EI_DEVICE_CAP_POINTER_ABSOLUTE) && !in->abs_dev) {
        in->abs_dev = ei_device_ref(dev);
        capture_region(in, dev);
    } else if (device_has(dev, EI_DEVICE_CAP_POINTER) && !in->rel_dev) {
        in->rel_dev = ei_device_ref(dev);
    }
    if (device_has(dev, EI_DEVICE_CAP_BUTTON) && !in->btn_dev) {
        in->btn_dev = ei_device_ref(dev);
    }
    if (device_has(dev, EI_DEVICE_CAP_SCROLL) && !in->scroll_dev) {
        in->scroll_dev = ei_device_ref(dev);
    }
}

static void drop_device(struct tr_input_portal *in, struct ei_device *dev) {
    bool was_abs = (in->abs_dev == dev);
    if (in->abs_dev == dev) {
        ei_device_unref(in->abs_dev);
        in->abs_dev = NULL;
    }
    if (in->rel_dev == dev) {
        ei_device_unref(in->rel_dev);
        in->rel_dev = NULL;
    }
    if (in->kbd_dev == dev) {
        ei_device_unref(in->kbd_dev);
        in->kbd_dev = NULL;
    }
    if (in->btn_dev == dev) {
        ei_device_unref(in->btn_dev);
        in->btn_dev = NULL;
    }
    if (in->scroll_dev == dev) {
        ei_device_unref(in->scroll_dev);
        in->scroll_dev = NULL;
    }
    if (was_abs) {
        in->has_region = false;
    }
    in->ready = (in->abs_dev != NULL || in->rel_dev != NULL);
}

static bool is_stored_device(struct tr_input_portal *in, struct ei_device *dev) {
    return dev && (dev == in->abs_dev || dev == in->rel_dev || dev == in->kbd_dev ||
                   dev == in->btn_dev || dev == in->scroll_dev);
}

#ifdef TAILREMOTE_HAS_XKBCOMMON
/* Receiver-keymap-driven text input.
 *
 * KWin attaches its session keymap to the EIS keyboard device (readable via
 * ei_device_keyboard_get_keymap()). EIS itself only carries evdev keycodes,
 * so we index that keymap into typable taps: for every (keycode, level) we
 * record the required Shift/Mod3/Mod5 mask (xkb_keymap_key_get_mods_for_level)
 * and the UTF-8 text it produces, plus dead-key compositions found by
 * simulating an xkb_state (dead tap, then base key). At type time we simply
 * replay the recorded taps, which follows whatever layout the host session
 * is actually using. */
static bool xkb_is_dead_keysym(xkb_keysym_t sym) {
    return (sym >= 0xfe50 && sym <= 0xfe6f) || /* dead_grave..dead_currency */
           (sym >= 0xfe80 && sym <= 0xfe8d) || /* dead vowels/schwa/greek */
           (sym >= 0xfe90 && sym <= 0xfe93);   /* German T3 extra dead keys */
}

static unsigned xkb_popcount32(uint32_t v) {
    unsigned n = 0;
    while (v) {
        n += (unsigned)(v & 1u);
        v >>= 1;
    }
    return n;
}

/* Pick the modifier mask (restricted to allowed bits) that reaches level,
 * preferring the fewest pressed modifiers. */
static bool xkb_choose_mask(struct xkb_keymap *map, xkb_keycode_t kc,
                            xkb_level_index_t level, uint32_t allowed,
                            uint32_t *out) {
    xkb_mod_mask_t masks[8];
    size_t n = xkb_keymap_key_get_mods_for_level(map, kc, 0, level, masks, 8);
    bool found = false;
    unsigned best = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t m = (uint32_t)masks[i];
        if ((m & ~allowed) != 0) {
            continue;
        }
        unsigned pc = xkb_popcount32(m);
        if (!found || pc < best) {
            *out = m;
            best = pc;
            found = true;
        }
    }
    return found;
}

/* Find an evdev key whose press activates the given modifier in this
 * keymap (preferred candidates first, then a full scan). */
static uint32_t xkb_find_mod_key(struct xkb_keymap *map, xkb_mod_index_t modidx,
                                 const uint32_t *preferred, size_t npref) {
    for (size_t i = 0; i < npref; i++) {
        struct xkb_state *st = xkb_state_new(map);
        if (!st) {
            return 0;
        }
        xkb_state_update_key(st, (xkb_keycode_t)(preferred[i] + 8), XKB_KEY_DOWN);
        int active = xkb_state_mod_index_is_active(st, modidx, XKB_STATE_MODS_DEPRESSED);
        xkb_state_unref(st);
        if (active == 1) {
            return preferred[i];
        }
    }
    xkb_keycode_t lo = xkb_keymap_min_keycode(map);
    xkb_keycode_t hi = xkb_keymap_max_keycode(map);
    for (xkb_keycode_t kc = lo; kc <= hi; kc++) {
        if (kc < 8 || kc - 8 > 255) {
            continue;
        }
        struct xkb_state *st = xkb_state_new(map);
        if (!st) {
            continue;
        }
        xkb_state_update_key(st, kc, XKB_KEY_DOWN);
        int active = xkb_state_mod_index_is_active(st, modidx, XKB_STATE_MODS_DEPRESSED);
        xkb_state_unref(st);
        if (active == 1) {
            return (uint32_t)(kc - 8);
        }
    }
    return 0;
}

struct xkb_dead_cand {
    uint32_t keycode;
    uint32_t mods;
};

static bool xkb_entry_exists(const struct tr_input_portal *in, const char *text) {
    for (size_t i = 0; i < in->xkb_nentries; i++) {
        if (strcmp(in->xkb_entries[i].text, text) == 0) {
            return true;
        }
    }
    return false;
}

static bool xkb_entries_reserve(struct tr_input_portal *in, size_t *cap) {
    if (in->xkb_nentries < *cap) {
        return true;
    }
    size_t ncap = *cap ? *cap * 2 : 256;
    struct xkb_tap_entry *ne = realloc(in->xkb_entries, ncap * sizeof(*ne));
    if (!ne) {
        return false;
    }
    in->xkb_entries = ne;
    *cap = ncap;
    return true;
}

/* (Re)build the tap index from the receiver's keymap. Lock held. */
static void portal_input_xkb_load(struct tr_input_portal *in) {
    if (!in->kbd_dev) {
        return;
    }
    struct ei_keymap *km = ei_device_keyboard_get_keymap(in->kbd_dev);
    if (!km || ei_keymap_get_type(km) != EI_KEYMAP_TYPE_XKB) {
        return;
    }
    int fd = ei_keymap_get_fd(km);
    size_t size = ei_keymap_get_size(km);
    if (fd < 0 || size == 0 || size > (4u << 20)) {
        return;
    }
    char *buf = malloc(size + 1);
    if (!buf) {
        return;
    }
    size_t got = 0;
    while (got < size) {
        ssize_t n = pread(fd, buf + got, size - got, (off_t)got);
        if (n <= 0) {
            free(buf);
            return;
        }
        got += (size_t)n;
    }
    buf[size] = '\0';

    if (!in->xkb_ctx) {
        in->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        if (!in->xkb_ctx) {
            free(buf);
            return;
        }
    }
    struct xkb_keymap *map = xkb_keymap_new_from_buffer(
        in->xkb_ctx, buf, size, XKB_KEYMAP_FORMAT_TEXT_V1,
        XKB_KEYMAP_COMPILE_NO_FLAGS);
    free(buf);
    if (!map) {
        fprintf(stderr, "[portal-input] failed to parse receiver keymap\n");
        return;
    }

    /* Replace any previous index. */
    free(in->xkb_entries);
    in->xkb_entries = NULL;
    in->xkb_nentries = 0;
    if (in->xkb_map) {
        xkb_keymap_unref(in->xkb_map);
    }
    in->xkb_map = map;

    /* Modifier bits we are willing to synthesize: Shift, Mod5 (Level3),
     * Mod3 (Level5), in that order (xkb_mod_bits/xkb_mod_key slots 0..2). */
    static const char *const k_mod_names[3] = {"Shift", "Mod5", "Mod3"};
    static const uint32_t k_mod_pref[3][3] = {
        {42, 54, 0},   /* Shift: LShift, RShift */
        {100, 84, 0},  /* Mod5: RAlt, then the LVL3 fake key (xkb 92) */
        {195, 126, 0}, /* Mod3: the LVL5 fake key (xkb 203), then RMeta */
    };
    uint32_t allowed = 0;
    for (int i = 0; i < 3; i++) {
        xkb_mod_index_t idx = xkb_keymap_mod_get_index(map, k_mod_names[i]);
        if (idx == XKB_MOD_INVALID) {
            in->xkb_mod_bits[i] = 0;
            in->xkb_mod_key[i] = 0;
            continue;
        }
        in->xkb_mod_bits[i] = 1u << idx;
        allowed |= in->xkb_mod_bits[i];
        in->xkb_mod_key[i] = xkb_find_mod_key(map, idx, k_mod_pref[i], 3);
    }

    size_t cap = 0;
    struct xkb_dead_cand *dead = NULL;
    size_t ndead = 0, dead_cap = 0;

    xkb_keycode_t lo = xkb_keymap_min_keycode(map);
    xkb_keycode_t hi = xkb_keymap_max_keycode(map);
    for (xkb_keycode_t kc = lo; kc <= hi; kc++) {
        if (kc < 8 || kc - 8 > 255) {
            continue;
        }
        xkb_level_index_t levels = xkb_keymap_num_levels_for_key(map, kc, 0);
        if (levels > 8) {
            levels = 8;
        }
        for (xkb_level_index_t level = 0; level < levels; level++) {
            const xkb_keysym_t *syms = NULL;
            int nsyms = xkb_keymap_key_get_syms_by_level(map, kc, 0, level, &syms);
            for (int si = 0; si < nsyms; si++) {
                xkb_keysym_t sym = syms[si];
                uint32_t mods = 0;
                if (xkb_is_dead_keysym(sym)) {
                    if (!xkb_choose_mask(map, kc, level, allowed, &mods)) {
                        continue;
                    }
                    bool dup = false;
                    for (size_t di = 0; di < ndead; di++) {
                        if (dead[di].keycode == (uint32_t)(kc - 8) &&
                            dead[di].mods == mods) {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup) {
                        if (ndead == dead_cap) {
                            size_t ncap = dead_cap ? dead_cap * 2 : 32;
                            struct xkb_dead_cand *nd =
                                realloc(dead, ncap * sizeof(*nd));
                            if (!nd) {
                                break;
                            }
                            dead = nd;
                            dead_cap = ncap;
                        }
                        dead[ndead].keycode = (uint32_t)(kc - 8);
                        dead[ndead].mods = mods;
                        ndead++;
                    }
                    continue;
                }
                char text[8];
                int len = xkb_keysym_to_utf8(sym, text, sizeof(text));
                if (len <= 0 || len >= (int)sizeof(text)) {
                    continue;
                }
                text[len] = '\0';
                if (xkb_entry_exists(in, text)) {
                    continue;
                }
                if (!xkb_choose_mask(map, kc, level, allowed, &mods)) {
                    continue;
                }
                if (!xkb_entries_reserve(in, &cap)) {
                    break;
                }
                struct xkb_tap_entry *e = &in->xkb_entries[in->xkb_nentries++];
                memset(e, 0, sizeof(*e));
                memcpy(e->text, text, (size_t)len + 1);
                e->keycode = (uint32_t)(kc - 8);
                e->mods = mods;
            }
        }
    }

    /* Dead-key compositions: simulate dead tap + each direct base tap in a
     * fresh xkb_state and keep whatever text comes out (if not direct). */
    size_t n_direct = in->xkb_nentries;
    for (size_t di = 0; di < ndead; di++) {
        for (size_t bi = 0; bi < n_direct; bi++) {
            struct xkb_tap_entry base = in->xkb_entries[bi];
            struct xkb_state *st = xkb_state_new(map);
            if (!st) {
                continue;
            }
            xkb_state_update_mask(st, dead[di].mods, 0, 0, 0, 0, 0);
            xkb_state_update_key(st, (xkb_keycode_t)(dead[di].keycode + 8),
                                 XKB_KEY_DOWN);
            xkb_state_update_key(st, (xkb_keycode_t)(dead[di].keycode + 8),
                                 XKB_KEY_UP);
            xkb_state_update_mask(st, base.mods, 0, 0, 0, 0, 0);
            char text[8];
            int n = xkb_state_key_get_utf8(st, (xkb_keycode_t)(base.keycode + 8),
                                           text, sizeof(text));
            xkb_state_unref(st);
            if (n <= 0 || n >= (int)sizeof(text)) {
                continue;
            }
            text[n] = '\0';
            if (xkb_entry_exists(in, text)) {
                continue;
            }
            if (!xkb_entries_reserve(in, &cap)) {
                break;
            }
            struct xkb_tap_entry *e = &in->xkb_entries[in->xkb_nentries++];
            memset(e, 0, sizeof(*e));
            memcpy(e->text, text, (size_t)n + 1);
            e->keycode = base.keycode;
            e->mods = base.mods;
            e->dead_keycode = dead[di].keycode;
            e->dead_mods = dead[di].mods;
        }
    }
    free(dead);

    fprintf(stderr,
            "[portal-input] loaded receiver keymap for text input: %zu taps "
            "(%zu dead-key compositions)\n",
            in->xkb_nentries, in->xkb_nentries - n_direct);
}

/* Replay one tap: press needed level modifiers (unless already held),
 * tap the key, release what we pressed. Lock held. */
static void portal_input_xkb_tap(struct tr_input_portal *in, uint32_t keycode,
                                 uint32_t mods) {
    uint32_t pressed[3];
    int npressed = 0;
    for (int i = 0; i < 3; i++) {
        if (in->xkb_mod_bits[i] == 0 || (mods & in->xkb_mod_bits[i]) == 0) {
            continue;
        }
        uint32_t mk = in->xkb_mod_key[i];
        if (mk == 0 || tr_keys_bitset_get(in->pressed_keys, mk)) {
            continue;
        }
        if (i == 0 && (tr_keys_bitset_get(in->pressed_keys, TR_KEY_LEFTSHIFT) ||
                       tr_keys_bitset_get(in->pressed_keys, TR_KEY_RIGHTSHIFT))) {
            continue;
        }
        tr_keys_bitset_set(in->pressed_keys, mk, true);
        ei_device_keyboard_key(in->kbd_dev, mk, true);
        pressed[npressed++] = mk;
    }
    ei_device_keyboard_key(in->kbd_dev, keycode, true);
    ei_device_keyboard_key(in->kbd_dev, keycode, false);
    for (int i = npressed - 1; i >= 0; i--) {
        tr_keys_bitset_set(in->pressed_keys, pressed[i], false);
        ei_device_keyboard_key(in->kbd_dev, pressed[i], false);
    }
}
#endif /* TAILREMOTE_HAS_XKBCOMMON */

/* Returns false when the ei loop should exit (disconnect). Lock held. */
static bool handle_ei_event(struct tr_input_portal *in, struct ei_event *event) {
    enum ei_event_type type = ei_event_get_type(event);
    switch (type) {
    case EI_EVENT_CONNECT:
        fprintf(stderr, "[portal-input] EIS connected\n");
        break;
    case EI_EVENT_DISCONNECT:
        fprintf(stderr, "[portal-input] EIS disconnected\n");
        in->ready = false;
        return false;
    case EI_EVENT_SEAT_ADDED: {
        struct ei_seat *seat = ei_event_get_seat(event);
        if (seat) {
            ei_seat_bind_capabilities(seat,
                                      (void *)(uintptr_t)EI_DEVICE_CAP_POINTER,
                                      (void *)(uintptr_t)EI_DEVICE_CAP_POINTER_ABSOLUTE,
                                      (void *)(uintptr_t)EI_DEVICE_CAP_KEYBOARD,
                                      (void *)(uintptr_t)EI_DEVICE_CAP_SCROLL,
                                      (void *)(uintptr_t)EI_DEVICE_CAP_BUTTON,
                                      NULL);
            fprintf(stderr, "[portal-input] seat added, capabilities bound\n");
        }
        break;
    }
    case EI_EVENT_DEVICE_ADDED: {
        struct ei_device *dev = ei_event_get_device(event);
        if (dev) {
            store_device(in, dev);
        }
        break;
    }
    case EI_EVENT_DEVICE_REMOVED: {
        struct ei_device *dev = ei_event_get_device(event);
        if (dev) {
            drop_device(in, dev);
        }
        break;
    }
    case EI_EVENT_DEVICE_RESUMED: {
        struct ei_device *dev = ei_event_get_device(event);
        if (dev && is_stored_device(in, dev)) {
            ei_device_start_emulating(dev, ++in->emu_seq);
            if (dev == in->abs_dev) {
                capture_region(in, dev);
                if (!in->tgt_enumerated) {
                    portal_enumerate_target(in);
                }
            }
            in->ready = true;
            fprintf(stderr, "[portal-input] device resumed, emulation started: %s\n",
                    ei_device_get_name(dev) ? ei_device_get_name(dev) : "(unnamed)");
#ifdef TAILREMOTE_HAS_XKBCOMMON
            if (dev == in->kbd_dev) {
                portal_input_xkb_load(in);
            }
#endif
        }
        break;
    }
    case EI_EVENT_DEVICE_PAUSED:
        break;
    default:
        break;
    }
    return true;
}

static struct ei_device *button_device(struct tr_input_portal *in) {
    if (in->abs_dev && device_has(in->abs_dev, EI_DEVICE_CAP_BUTTON)) {
        return in->abs_dev;
    }
    if (in->rel_dev && device_has(in->rel_dev, EI_DEVICE_CAP_BUTTON)) {
        return in->rel_dev;
    }
    return in->btn_dev;
}

static struct ei_device *scroll_device(struct tr_input_portal *in) {
    if (in->abs_dev && device_has(in->abs_dev, EI_DEVICE_CAP_SCROLL)) {
        return in->abs_dev;
    }
    if (in->rel_dev && device_has(in->rel_dev, EI_DEVICE_CAP_SCROLL)) {
        return in->rel_dev;
    }
    return in->scroll_dev;
}

static void release_all_locked(struct tr_input_portal *in) {
    if (!in->ei) {
        in->held_buttons = 0;
        memset(in->pressed_keys, 0, sizeof(in->pressed_keys));
        return;
    }
    struct ei_device *btn = button_device(in);
    if (btn) {
        for (uint32_t idx = 0; idx <= 4u; ++idx) {
            if (in->held_buttons & (1u << idx)) {
                uint32_t code = tr_keys_button_to_evdev(idx);
                if (code != 0) {
                    ei_device_button_button(btn, code, false);
                }
            }
        }
        if (in->held_buttons != 0) {
            ei_device_frame(btn, ei_now(in->ei));
        }
    }
    in->held_buttons = 0;

    if (in->kbd_dev) {
        bool any = false;
        for (uint32_t keycode = 0; keycode < 256u; ++keycode) {
            if (tr_keys_bitset_get(in->pressed_keys, keycode)) {
                ei_device_keyboard_key(in->kbd_dev, keycode, false);
                any = true;
            }
        }
        if (any) {
            ei_device_frame(in->kbd_dev, ei_now(in->ei));
        }
    }
    memset(in->pressed_keys, 0, sizeof(in->pressed_keys));
}

static void ei_cleanup_locked(struct tr_input_portal *in) {
    release_all_locked(in);
    if (in->abs_dev) {
        ei_device_stop_emulating(in->abs_dev);
    }
    if (in->rel_dev && in->rel_dev != in->abs_dev) {
        ei_device_stop_emulating(in->rel_dev);
    }
    if (in->kbd_dev && in->kbd_dev != in->abs_dev && in->kbd_dev != in->rel_dev) {
        ei_device_stop_emulating(in->kbd_dev);
    }
    if (in->btn_dev) {
        ei_device_unref(in->btn_dev);
        in->btn_dev = NULL;
    }
    if (in->scroll_dev) {
        ei_device_unref(in->scroll_dev);
        in->scroll_dev = NULL;
    }
    if (in->kbd_dev) {
        ei_device_unref(in->kbd_dev);
        in->kbd_dev = NULL;
    }
    if (in->rel_dev) {
        ei_device_unref(in->rel_dev);
        in->rel_dev = NULL;
    }
    if (in->abs_dev) {
        ei_device_unref(in->abs_dev);
        in->abs_dev = NULL;
    }
    if (in->ei) {
        ei_unref(in->ei);
        in->ei = NULL;
    }
    in->ready        = false;
    in->has_region   = false;
    in->has_last     = false;
    in->tgt_enumerated = false;
    in->tgt_known    = false;
}

static void *portal_input_main(void *arg) {
    struct tr_input_portal *in = (struct tr_input_portal *)arg;

    int r = sd_bus_open_user(&in->bus);
    if (r < 0) {
        fprintf(stderr, "[portal-input] user bus unavailable: %s\n", strerror(-r));
        in->bus = NULL;
        return NULL;
    }

    load_restore_token(in->restore_token, sizeof(in->restore_token));

    int rc = portal_create_session(in);
    if (rc != 0) {
        goto out;
    }
    rc = portal_select_devices(in);
    if (rc != 0) {
        goto out;
    }
    rc = portal_start_session(in);
    if (rc != 0) {
        goto out;
    }
    rc = portal_connect_eis(in);
    if (rc != 0) {
        goto out;
    }

    in->ei = ei_new_sender(in);
    if (!in->ei) {
        goto out;
    }
    ei_configure_name(in->ei, "tailremote");
    if (ei_setup_backend_fd(in->ei, in->eis_fd) < 0) {
        fprintf(stderr, "[portal-input] ei_setup_backend_fd failed\n");
        pthread_mutex_lock(&in->lock);
        ei_cleanup_locked(in);
        pthread_mutex_unlock(&in->lock);
        goto out;
    }
    in->eis_fd = -1; /* ownership transferred to libei */

    {
        struct pollfd pfd;
        pfd.fd      = ei_get_fd(in->ei);
        pfd.events  = POLLIN;
        pfd.revents = 0;
        bool alive  = true;
        while (!atomic_load(&in->stop_req) && alive) {
            int pr = poll(&pfd, 1, 100);
            if (pr < 0 && errno != EINTR) {
                break;
            }
            if (pr <= 0) {
                continue;
            }
            pthread_mutex_lock(&in->lock);
            if (in->ei) {
                (void)ei_dispatch(in->ei);
                struct ei_event *event;
                while ((event = ei_get_event(in->ei)) != NULL) {
                    if (!handle_ei_event(in, event)) {
                        alive = false;
                    }
                    ei_event_unref(event);
                }
            }
            pthread_mutex_unlock(&in->lock);
        }
    }

    pthread_mutex_lock(&in->lock);
    ei_cleanup_locked(in);
    pthread_mutex_unlock(&in->lock);

out:
    if (rc != 0 && !atomic_load(&in->stop_req)) {
        fprintf(stderr, "[portal-input] %s\n",
                rc == -3 ? "session cancelled by user" : "failed to start");
    }
    portal_close_session(in);
    return NULL;
}

bool tr_input_portal_available(void) {
    static atomic_int cached = -1;
    int v = atomic_load(&cached);
    if (v >= 0) {
        return v != 0;
    }

    bool ok = false;
    sd_bus *bus = NULL;
    if (sd_bus_open_user(&bus) >= 0) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        int r = sd_bus_call_method(bus, PORTAL_DEST, PORTAL_PATH,
                                   "org.freedesktop.DBus.Properties", "Get",
                                   &err, &reply, "ss",
                                   PORTAL_IFACE, "version");
        if (r >= 0 && reply) {
            uint32_t version = 0;
            if (sd_bus_message_enter_container(reply, SD_BUS_TYPE_VARIANT, NULL) > 0) {
                char type = 0;
                if (sd_bus_message_peek_type(reply, &type, NULL) >= 0 && type == 'u') {
                    (void)sd_bus_message_read(reply, "u", &version);
                }
                sd_bus_message_exit_container(reply);
            }
            ok = version >= 2;
        }
        sd_bus_error_free(&err);
        if (reply) {
            sd_bus_message_unref(reply);
        }
        sd_bus_flush_close_unref(bus);
    }
    atomic_store(&cached, ok ? 1 : 0);
    return ok;
}

/* =========================================================================
 * Backend entry points
 * ========================================================================= */

static struct tr_input_portal *portal_input_create_for_display(const char *display_id) {
    struct tr_input_portal *in =
        (struct tr_input_portal *)calloc(1, sizeof(*in));
    if (!in) {
        return NULL;
    }
    if (pthread_mutex_init(&in->lock, NULL) != 0) {
        free(in);
        return NULL;
    }
    atomic_init(&in->stop_req, false);
    in->eis_fd = -1;
    if (display_id && display_id[0]) {
        snprintf(in->target_name, sizeof(in->target_name), "%s", display_id);
    }
    if (pthread_create(&in->thread, NULL, portal_input_main, in) != 0) {
        pthread_mutex_destroy(&in->lock);
        free(in);
        return NULL;
    }
    in->thread_started = true;
    return in;
}

static void portal_input_set_output(struct tr_input_portal *in, const char *display_id) {
    if (!in) {
        return;
    }
    pthread_mutex_lock(&in->lock);
    if (display_id && display_id[0]) {
        snprintf(in->target_name, sizeof(in->target_name), "%s", display_id);
    } else {
        in->target_name[0] = '\0';
    }
    in->tgt_known      = false;
    in->tgt_enumerated = false;
    in->has_last       = false;
    pthread_mutex_unlock(&in->lock);
}

static void portal_input_release_all(struct tr_input_portal *in);

static void portal_input_destroy(struct tr_input_portal *in) {
    if (!in) {
        return;
    }
    portal_input_release_all(in);
    atomic_store(&in->stop_req, true);
    if (in->thread_started) {
        pthread_join(in->thread, NULL);
        in->thread_started = false;
    }

    pthread_mutex_lock(&in->lock);
    if (in->inhibited && in->inhibit_bus) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        (void)sd_bus_call_method(in->inhibit_bus, "org.freedesktop.ScreenSaver",
                                 "/ScreenSaver", "org.freedesktop.ScreenSaver",
                                 "UnInhibit", &err, &reply, "u", in->inhibit_cookie);
        sd_bus_error_free(&err);
        if (reply) {
            sd_bus_message_unref(reply);
        }
        in->inhibited = false;
    }
    if (in->inhibit_bus) {
        sd_bus_flush_close_unref(in->inhibit_bus);
        in->inhibit_bus = NULL;
    }
    pthread_mutex_unlock(&in->lock);

#ifdef TAILREMOTE_HAS_XKBCOMMON
    free(in->xkb_entries);
    in->xkb_entries = NULL;
    in->xkb_nentries = 0;
    if (in->xkb_map) {
        xkb_keymap_unref(in->xkb_map);
        in->xkb_map = NULL;
    }
    if (in->xkb_ctx) {
        xkb_context_unref(in->xkb_ctx);
        in->xkb_ctx = NULL;
    }
#endif

    pthread_mutex_destroy(&in->lock);
    free(in);
}

static void portal_input_mouse_move(struct tr_input_portal *in, double norm_x,
                                    double norm_y) {
    if (!in) {
        return;
    }
    if (!isfinite(norm_x)) norm_x = 0.0;
    if (!isfinite(norm_y)) norm_y = 0.0;
    if (norm_x < 0.0) norm_x = 0.0;
    if (norm_x > 1.0) norm_x = 1.0;
    if (norm_y < 0.0) norm_y = 0.0;
    if (norm_y > 1.0) norm_y = 1.0;

    pthread_mutex_lock(&in->lock);
    if (in->ei && in->abs_dev) {
        if (!in->tgt_enumerated) {
            portal_enumerate_target(in);
        }
        double mx = in->region_x, my = in->region_y;
        double mw = in->region_w, mh = in->region_h;
        if (in->has_region && in->tgt_known) {
            struct ei_device *dev = in->abs_dev;
            bool found_region = false;
            /* Search all EIS regions exposed by libei for the device. On KWin/Wayland
             * each output (eDP-1, DP-3, DP-5, ...) gets its own region; region 0 may be
             * eDP-1, so we iterate all regions to find the one whose rectangle contains
             * the target output rect. */
            for (uint32_t i = 0; ; i++) {
                struct ei_region *r = ei_device_get_region(dev, i);
                if (!r) break;
                double rx = (double)ei_region_get_x(r);
                double ry = (double)ei_region_get_y(r);
                double rw = (double)ei_region_get_width(r);
                double rh = (double)ei_region_get_height(r);
                double tx = (double)in->tgt_x, ty = (double)in->tgt_y;
                double tw = (double)in->tgt_w, th = (double)in->tgt_h;
                if (tx >= rx && ty >= ry && tx + tw <= rx + rw && ty + th <= ry + rh) {
                    mx = rx; my = ry; mw = rw; mh = rh;
                    found_region = true;
                    break;
                }
            }
            double ax, ay;
            if (found_region) {
                /* Target rect lies inside this region; map normalized coordinates directly
                 * onto the target output. */
                double tx = (double)in->tgt_x, ty = (double)in->tgt_y;
                double tw = (double)in->tgt_w, th = (double)in->tgt_h;
                ax = tx + norm_x * tw;
                ay = ty + norm_y * th;
                if (!in->has_last) {
                    fprintf(stderr,
                            "[portal-input] abs-pointer target=%s rect=%d,%d %dx%d "
                            "region=%d,%d %dx%d -> ax,ay=%.1f,%.1f\n",
                            in->target_name[0] ? in->target_name : "(unknown)",
                            in->tgt_x, in->tgt_y, in->tgt_w, in->tgt_h,
                            (int)mx, (int)my, (int)mw, (int)mh, ax, ay);
                }
            } else {
                /* Fall back to the previous behaviour: use region 0's rect, then map
                 * normalized coords across it. */
                double tx = (double)in->tgt_x, ty = (double)in->tgt_y;
                double tw = (double)in->tgt_w, th = (double)in->tgt_h;
                if (tx >= mx && ty >= my && tx + tw <= mx + mw && ty + th <= my + mh &&
                    (tw < mw || th < mh)) {
                    mx = tx; my = ty; mw = tw; mh = th;
                }
                ax = mx + norm_x * mw;
                ay = my + norm_y * mh;
                if (!in->has_last) {
                    fprintf(stderr,
                            "[portal-input] abs-pointer WARNING no region contains "
                            "target=%s rect=%d,%d %dx%d; mapping across region 0 "
                            "%d,%d %dx%d -> ax,ay=%.1f,%.1f\n",
                            in->target_name[0] ? in->target_name : "(unknown)",
                            in->tgt_x, in->tgt_y, in->tgt_w, in->tgt_h,
                            (int)mx, (int)my, (int)mw, (int)mh, ax, ay);
                }
            }
            ei_device_pointer_motion_absolute(in->abs_dev, ax, ay);
            ei_device_frame(in->abs_dev, ei_now(in->ei));
            in->last_norm_x = norm_x;
            in->last_norm_y = norm_y;
            in->has_last    = true;
        } else {
            double ax, ay;
            if (in->has_region && mw > 0 && mh > 0) {
                ax = mx + norm_x * mw;
                ay = my + norm_y * mh;
            } else {
                ax = norm_x * 1920.0;
                ay = norm_y * 1080.0;
            }
            ei_device_pointer_motion_absolute(in->abs_dev, ax, ay);
            ei_device_frame(in->abs_dev, ei_now(in->ei));
            in->last_norm_x = norm_x;
            in->last_norm_y = norm_y;
            in->has_last    = true;
        }
    } else if (in->ei && in->rel_dev) {
        if (!in->tgt_enumerated) {
            portal_enumerate_target(in);
        }
        double w = in->tgt_known && in->tgt_w > 0 ? (double)in->tgt_w : 1920.0;
        double h = in->tgt_known && in->tgt_h > 0 ? (double)in->tgt_h : 1080.0;
        double dx = in->has_last ? (norm_x - in->last_norm_x) * w : 0.0;
        double dy = in->has_last ? (norm_y - in->last_norm_y) * h : 0.0;
        if (dx != 0.0 || dy != 0.0) {
            ei_device_pointer_motion(in->rel_dev, dx, dy);
            ei_device_frame(in->rel_dev, ei_now(in->ei));
        }
        in->last_norm_x = norm_x;
        in->last_norm_y = norm_y;
        in->has_last    = true;
    }
    pthread_mutex_unlock(&in->lock);
}

static void portal_input_mouse_button(struct tr_input_portal *in, uint32_t button_index,
                                      bool down) {
    if (!in || button_index > 4u) {
        return;
    }
    uint32_t code = tr_keys_button_to_evdev(button_index);
    if (code == 0) {
        return;
    }
    pthread_mutex_lock(&in->lock);
    if (in->ei) {
        struct ei_device *dev = button_device(in);
        if (dev) {
            if (down) {
                in->held_buttons |= (1u << button_index);
            } else {
                in->held_buttons &= ~(1u << button_index);
            }
            ei_device_button_button(dev, code, down);
            ei_device_frame(dev, ei_now(in->ei));
        }
    }
    pthread_mutex_unlock(&in->lock);
}

static void portal_input_mouse_wheel(struct tr_input_portal *in, double dx, double dy) {
    if (!in) {
        return;
    }
    if (!isfinite(dx)) dx = 0.0;
    if (!isfinite(dy)) dy = 0.0;
    if (dx == 0.0 && dy == 0.0) {
        return;
    }
    if (dx < -10000.0) dx = -10000.0;
    if (dx >  10000.0) dx =  10000.0;
    if (dy < -10000.0) dy = -10000.0;
    if (dy >  10000.0) dy =  10000.0;

    pthread_mutex_lock(&in->lock);
    if (in->ei) {
        struct ei_device *dev = scroll_device(in);
        if (dev) {
            ei_device_scroll_delta(dev, dx, dy);
            ei_device_frame(dev, ei_now(in->ei));
        }
    }
    pthread_mutex_unlock(&in->lock);
}

static void portal_input_key(struct tr_input_portal *in, const char *dom_code,
                             bool down, uint8_t mods) {
    (void)mods; /* libei sends modifier keys as ordinary key events */
    if (!in || !dom_code) {
        return;
    }
    uint32_t keycode = tr_keys_dom_code_to_evdev(dom_code);
    if (keycode == 0) {
        return;
    }
    pthread_mutex_lock(&in->lock);
    if (in->ei && in->kbd_dev) {
        tr_keys_bitset_set(in->pressed_keys, keycode, down);
        ei_device_keyboard_key(in->kbd_dev, keycode, down);
        ei_device_frame(in->kbd_dev, ei_now(in->ei));
    }
    pthread_mutex_unlock(&in->lock);
}

/* Soft-keyboard text ({type:"text"}): tap each character's evdev key,
 * holding Shift temporarily for shifted symbols unless the user already
 * holds it. Non-US-layout codepoints are skipped. */
static void portal_input_text(struct tr_input_portal *in, const char *text) {
    if (!in || !text || !text[0]) {
        return;
    }
    pthread_mutex_lock(&in->lock);
    if (in->ei && in->kbd_dev) {
#ifdef TAILREMOTE_HAS_XKBCOMMON
        if (in->xkb_nentries == 0) {
            portal_input_xkb_load(in);
        }
#endif
        int skipped = 0;
        const char *p = text;
        while (*p) {
            int32_t cp = tr_text_utf8_next(&p);
            if (cp < 0) {
                skipped++;
                continue;
            }
#ifdef TAILREMOTE_HAS_XKBCOMMON
            if (in->xkb_nentries > 0) {
                /* Keymap path: encode the codepoint (Enter's keysym text is
                 * "\r", so normalize '\n' to '\r') and replay its tap. */
                char utf8[8];
                uint32_t u = (cp == '\n') ? '\r' : (uint32_t)cp;
                int len = 0;
                if (u < 0x80) {
                    utf8[len++] = (char)u;
                } else if (u < 0x800) {
                    utf8[len++] = (char)(0xC0 | (u >> 6));
                    utf8[len++] = (char)(0x80 | (u & 0x3F));
                } else if (u < 0x10000) {
                    utf8[len++] = (char)(0xE0 | (u >> 12));
                    utf8[len++] = (char)(0x80 | ((u >> 6) & 0x3F));
                    utf8[len++] = (char)(0x80 | (u & 0x3F));
                } else {
                    utf8[len++] = (char)(0xF0 | (u >> 18));
                    utf8[len++] = (char)(0x80 | ((u >> 12) & 0x3F));
                    utf8[len++] = (char)(0x80 | ((u >> 6) & 0x3F));
                    utf8[len++] = (char)(0x80 | (u & 0x3F));
                }
                utf8[len] = '\0';
                const struct xkb_tap_entry *hit = NULL;
                for (size_t i = 0; i < in->xkb_nentries; i++) {
                    if (strcmp(in->xkb_entries[i].text, utf8) == 0) {
                        hit = &in->xkb_entries[i];
                        break;
                    }
                }
                if (!hit) {
                    /* Not present in the receiver layout at any level
                     * (e.g. emoji on a Latin layout): cannot be typed by
                     * taps; fall through to skip, not the US table (which
                     * would type a wrong character on a non-US layout). */
                    skipped++;
                    continue;
                }
                if (hit->dead_keycode != 0) {
                    portal_input_xkb_tap(in, hit->dead_keycode, hit->dead_mods);
                }
                portal_input_xkb_tap(in, hit->keycode, hit->mods);
                ei_device_frame(in->kbd_dev, ei_now(in->ei));
                continue;
            }
#endif
            /* Fallback (no receiver keymap): hardcoded US layout taps. */
            bool shift = false;
            uint32_t kc = tr_text_char_to_evdev((uint32_t)cp, &shift);
            if (kc == 0) {
                skipped++;
                continue;
            }
            bool temp_shift =
                shift && !tr_keys_bitset_get(in->pressed_keys, TR_KEY_LEFTSHIFT) &&
                !tr_keys_bitset_get(in->pressed_keys, TR_KEY_RIGHTSHIFT);
            if (temp_shift) {
                tr_keys_bitset_set(in->pressed_keys, TR_KEY_LEFTSHIFT, true);
                ei_device_keyboard_key(in->kbd_dev, TR_KEY_LEFTSHIFT, true);
            }
            ei_device_keyboard_key(in->kbd_dev, kc, true);
            ei_device_keyboard_key(in->kbd_dev, kc, false);
            if (temp_shift) {
                tr_keys_bitset_set(in->pressed_keys, TR_KEY_LEFTSHIFT, false);
                ei_device_keyboard_key(in->kbd_dev, TR_KEY_LEFTSHIFT, false);
            }
            ei_device_frame(in->kbd_dev, ei_now(in->ei));
        }
        if (skipped > 0) {
#ifdef TAILREMOTE_HAS_XKBCOMMON
            fprintf(stderr,
                    "[portal-input] skipped %d unsupported character(s) in text input "
                    "(%s)\n",
                    skipped,
                    in->xkb_nentries > 0 ? "not in receiver keymap"
                                         : "US layout only");
#else
            fprintf(stderr,
                    "[portal-input] skipped %d unsupported character(s) in text input "
                    "(US layout only)\n",
                    skipped);
#endif
        }
    }
    pthread_mutex_unlock(&in->lock);
}

static void portal_input_release_all(struct tr_input_portal *in) {
    if (!in) {
        return;
    }
    pthread_mutex_lock(&in->lock);
    release_all_locked(in);
    pthread_mutex_unlock(&in->lock);
}

static void portal_input_set_idle_inhibit(struct tr_input_portal *in, bool active) {
    if (!in) {
        return;
    }
    pthread_mutex_lock(&in->lock);
    if (active && !in->inhibited) {
        if (!in->inhibit_bus) {
            (void)sd_bus_open_user(&in->inhibit_bus);
        }
        if (in->inhibit_bus) {
            sd_bus_error err = SD_BUS_ERROR_NULL;
            sd_bus_message *reply = NULL;
            int r = sd_bus_call_method(in->inhibit_bus, "org.freedesktop.ScreenSaver",
                                       "/ScreenSaver", "org.freedesktop.ScreenSaver",
                                       "Inhibit", &err, &reply,
                                       "ss", "tailremote", "Remote control session active");
            if (r >= 0 && reply) {
                uint32_t cookie = 0;
                if (sd_bus_message_read(reply, "u", &cookie) >= 0) {
                    in->inhibit_cookie = cookie;
                    in->inhibited      = true;
                }
            }
            sd_bus_error_free(&err);
            if (reply) {
                sd_bus_message_unref(reply);
            }
        }
    } else if (!active && in->inhibited && in->inhibit_bus) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        (void)sd_bus_call_method(in->inhibit_bus, "org.freedesktop.ScreenSaver",
                                 "/ScreenSaver", "org.freedesktop.ScreenSaver",
                                 "UnInhibit", &err, &reply, "u", in->inhibit_cookie);
        sd_bus_error_free(&err);
        if (reply) {
            sd_bus_message_unref(reply);
        }
        in->inhibited      = false;
        in->inhibit_cookie = 0;
    }
    pthread_mutex_unlock(&in->lock);
}

const tr_input_backend_t tr_input_backend_portal = {
    .name = "portal",
    .create = (void *(*)(const char *))portal_input_create_for_display,
    .set_output = (void (*)(void *, const char *))portal_input_set_output,
    .destroy = (void (*)(void *))portal_input_destroy,
    .mouse_move = (void (*)(void *, double, double))portal_input_mouse_move,
    .mouse_button = (void (*)(void *, uint32_t, bool))portal_input_mouse_button,
    .mouse_wheel = (void (*)(void *, double, double))portal_input_mouse_wheel,
    .key = (void (*)(void *, const char *, bool, uint8_t))portal_input_key,
    .text = (void (*)(void *, const char *))portal_input_text,
    .release_all = (void (*)(void *))portal_input_release_all,
    .set_idle_inhibit = (void (*)(void *, bool))portal_input_set_idle_inhibit,
};
