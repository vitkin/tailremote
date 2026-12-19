#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_capture.h"
#include "tr_capture_backend.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

static const tr_capture_backend_t *g_backend;
static pthread_once_t g_backend_once = PTHREAD_ONCE_INIT;

static const tr_capture_backend_t *select_backend(void) {
    const char *forced = getenv("TAILREMOTE_CAPTURE");
    if (forced && forced[0]) {
        if (strcmp(forced, "hypr") == 0) {
            return &tr_capture_backend_hypr;
        }
#ifdef TAILREMOTE_HAS_PORTAL
        if (strcmp(forced, "portal") == 0) {
            return &tr_capture_backend_portal;
        }
#endif
    }

    const char *hypr_sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (hypr_sig && hypr_sig[0]) {
        return &tr_capture_backend_hypr;
    }

#ifdef TAILREMOTE_HAS_PORTAL
    const char *desktop = getenv("XDG_CURRENT_DESKTOP");
    if (desktop && (strstr(desktop, "KDE") || strstr(desktop, "Plasma"))) {
        return &tr_capture_backend_portal;
    }
    /* Non-Hyprland wlroots/other compositors: ScreenCast portal (if present)
     * is the only capture path that can work there. */
    if (!hypr_sig && tr_capture_portal_available()) {
        return &tr_capture_backend_portal;
    }
#endif

    return &tr_capture_backend_hypr;
}

static void init_backend(void) {
    g_backend = select_backend();
}

static const tr_capture_backend_t *backend(void) {
    pthread_once(&g_backend_once, init_backend);
    return g_backend;
}

const char *tr_capture_backend_name(void) {
    const tr_capture_backend_t *b = backend();
    return b->name;
}

int tr_capture_list_displays(tr_display_t *out, int max_out) {
    return backend()->list_displays(out, max_out);
}

int tr_capture_ensure_headless(int width, int height, int fps, float scale,
                               char *out_name, size_t out_cap, bool *out_created) {
    return backend()->ensure_headless(width, height, fps, scale, out_name, out_cap, out_created);
}

int tr_capture_remove_headless(const char *name) {
    return backend()->remove_headless(name);
}

tr_capture_t *tr_capture_create(const char *display_id, int target_fps,
                                tr_frame_cb on_frame, void *userdata) {
    return backend()->create(display_id, target_fps, on_frame, userdata);
}

int tr_capture_start(tr_capture_t *cap) {
    return backend()->start(cap);
}

void tr_capture_stop(tr_capture_t *cap) {
    backend()->stop(cap);
}

void tr_capture_set_show_cursor(tr_capture_t *cap, bool show) {
    backend()->set_show_cursor(cap, show);
}

void tr_capture_disable_dmabuf(tr_capture_t *cap) {
    backend()->disable_dmabuf(cap);
}

void tr_capture_actual_display_id(tr_capture_t *cap, char *out, size_t out_size) {
    if (out && out_size > 0) {
        out[0] = '\0';
    }
    if (cap && backend()->actual_display_id) {
        backend()->actual_display_id(cap, out, out_size);
    }
}

void tr_capture_request_settle(tr_capture_t *cap) {
    backend()->request_settle(cap);
}

bool tr_capture_get_stats(tr_capture_t *cap, tr_capture_stats_t *out) {
    if (out) {
        memset(out, 0, sizeof(*out));
    }
    if (!cap || !out) {
        return false;
    }
    const tr_capture_backend_t *b = backend();
    if (!b->get_stats) {
        return false;
    }
    return b->get_stats(cap, out);
}

void tr_capture_destroy(tr_capture_t *cap) {
    if (!cap) {
        return;
    }
    backend()->destroy(cap);
}
