#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_input.h"
#include "tr_input_backend.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* Dispatcher struct: the public opaque tr_input_t. Backends keep their
 * own opaque impl structs behind the vtable. */
struct tr_input {
    const tr_input_backend_t *backend;
    void                     *impl;
};

static const tr_input_backend_t *g_backend;
static pthread_once_t            g_backend_once = PTHREAD_ONCE_INIT;

static const tr_input_backend_t *select_backend(void) {
    const char *forced = getenv("TAILREMOTE_INPUT");
    if (forced && forced[0]) {
        if (strcmp(forced, "hypr") == 0) {
            return &tr_input_backend_hypr;
        }
#ifdef TAILREMOTE_HAS_EI_PORTAL
        if (strcmp(forced, "portal") == 0) {
            return &tr_input_backend_portal;
        }
#endif
    }

    const char *hypr_sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (hypr_sig && hypr_sig[0]) {
        return &tr_input_backend_hypr;
    }

#ifdef TAILREMOTE_HAS_EI_PORTAL
    const char *desktop = getenv("XDG_CURRENT_DESKTOP");
    if (desktop && (strstr(desktop, "KDE") || strstr(desktop, "Plasma"))) {
        return &tr_input_backend_portal;
    }
    /* Non-Hyprland compositors have no virtual-pointer/keyboard globals;
     * the RemoteDesktop portal is the only input path that can work. */
    if (!hypr_sig && tr_input_portal_available()) {
        return &tr_input_backend_portal;
    }
#endif

    return &tr_input_backend_hypr;
}

static void init_backend(void) {
    g_backend = select_backend();
}

static const tr_input_backend_t *backend(void) {
    pthread_once(&g_backend_once, init_backend);
    return g_backend;
}

const char *tr_input_backend_name(void) {
    return backend()->name;
}

tr_input_t *tr_input_create_for_display(const char *display_id) {
    const tr_input_backend_t *b = backend();
    void                     *impl = b->create(display_id);
    if (!impl) {
        return NULL;
    }
    tr_input_t *in = (tr_input_t *)calloc(1, sizeof(*in));
    if (!in) {
        b->destroy(impl);
        return NULL;
    }
    in->backend = b;
    in->impl    = impl;
    return in;
}

tr_input_t *tr_input_create(void) {
    return tr_input_create_for_display(NULL);
}

void tr_input_set_output(tr_input_t *in, const char *display_id) {
    if (in && in->impl) {
        in->backend->set_output(in->impl, display_id);
    }
}

void tr_input_destroy(tr_input_t *in) {
    if (!in) {
        return;
    }
    if (in->impl) {
        in->backend->destroy(in->impl);
    }
    free(in);
}

void tr_input_mouse_move(tr_input_t *in, double norm_x, double norm_y) {
    if (in && in->impl) {
        in->backend->mouse_move(in->impl, norm_x, norm_y);
    }
}

void tr_input_mouse_button(tr_input_t *in, uint32_t button_index, bool down) {
    if (in && in->impl) {
        in->backend->mouse_button(in->impl, button_index, down);
    }
}

void tr_input_mouse_wheel(tr_input_t *in, double dx, double dy) {
    if (in && in->impl) {
        in->backend->mouse_wheel(in->impl, dx, dy);
    }
}

void tr_input_key(tr_input_t *in, const char *dom_code, bool down, uint8_t mods) {
    if (in && in->impl) {
        in->backend->key(in->impl, dom_code, down, mods);
    }
}

void tr_input_text(tr_input_t *in, const char *text) {
    if (in && in->impl && in->backend->text) {
        in->backend->text(in->impl, text);
    }
}

void tr_input_release_all(tr_input_t *in) {
    if (in && in->impl) {
        in->backend->release_all(in->impl);
    }
}

void tr_input_set_idle_inhibit(tr_input_t *in, bool active) {
    if (in && in->impl) {
        in->backend->set_idle_inhibit(in->impl, active);
    }
}
