#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Internal input backend vtable. The public tr_input_* API in tr_input.c
 * dispatches to the backend selected at runtime (mirrors the capture
 * backend split). Backend impls are opaque; create returns the impl. */
typedef struct {
    const char *name;
    void *(*create)(const char *display_id);
    void (*set_output)(void *impl, const char *display_id);
    void (*destroy)(void *impl);
    void (*mouse_move)(void *impl, double norm_x, double norm_y);
    void (*mouse_button)(void *impl, uint32_t button_index, bool down);
    void (*mouse_wheel)(void *impl, double dx, double dy);
    void (*key)(void *impl, const char *dom_code, bool down, uint8_t mods);
    void (*text)(void *impl, const char *text); /* may be NULL */
    void (*release_all)(void *impl);
    void (*set_idle_inhibit)(void *impl, bool active);
} tr_input_backend_t;

extern const tr_input_backend_t tr_input_backend_hypr;

#ifdef TAILREMOTE_HAS_EI_PORTAL
extern const tr_input_backend_t tr_input_backend_portal;
bool tr_input_portal_available(void);
#endif

#ifdef __cplusplus
}
#endif
