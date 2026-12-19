#pragma once

#include "tr_capture.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Internal capture backend vtable. The public tr_capture_* API in
 * tr_capture.c dispatches to the backend selected at runtime. */
typedef struct {
    const char *name;
    int (*list_displays)(tr_display_t *out, int max_out);
    int (*ensure_headless)(int width, int height, int fps, float scale,
                           char *out_name, size_t out_cap, bool *out_created);
    int (*remove_headless)(const char *name);
    tr_capture_t *(*create)(const char *display_id, int target_fps,
                            tr_frame_cb on_frame, void *userdata);
    int (*start)(tr_capture_t *cap);
    void (*stop)(tr_capture_t *cap);
    void (*set_show_cursor)(tr_capture_t *cap, bool show);
    void (*disable_dmabuf)(tr_capture_t *cap);
    void (*actual_display_id)(tr_capture_t *cap, char *out, size_t out_size);
    void (*request_settle)(tr_capture_t *cap);
    bool (*get_stats)(tr_capture_t *cap, tr_capture_stats_t *out); /* optional; NULL when the backend has no stream counters */
    void (*destroy)(tr_capture_t *cap);
} tr_capture_backend_t;

extern const tr_capture_backend_t tr_capture_backend_hypr;

#ifdef TAILREMOTE_HAS_PORTAL
extern const tr_capture_backend_t tr_capture_backend_portal;
#endif

#ifdef __cplusplus
}
#endif
