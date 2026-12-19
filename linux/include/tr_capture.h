#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char id[64];
    char name[128];
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
    int32_t refresh_hz;
    float scale;
    bool primary;
    bool headless;
} tr_display_t;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t drm_format;
    uint64_t drm_modifier;
    uint64_t dmabuf_id;
    int dmabuf_fd;          /* >= 0 if is_dmabuf == true, owned by caller during callback */
    const uint8_t *shm_data;/* non-NULL if is_dmabuf == false (XRGB8888 / ARGB8888) */
    size_t shm_size;
    int64_t pts_us;         /* monotonic microseconds */
    bool is_dmabuf;
    bool is_settle;         /* true for post-stop static refinement frames */
    bool y_invert;
} tr_frame_t;

typedef void (*tr_frame_cb)(const tr_frame_t *frame, void *userdata);

typedef struct tr_capture tr_capture_t;

/* Active capture backend ("hypr" or "portal"). Diagnostics only. */
const char *tr_capture_backend_name(void);

#ifdef TAILREMOTE_HAS_PORTAL
/* 1 when a ScreenCast-capable xdg-desktop-portal is reachable on the user
 * bus and a Wayland session is present. Diagnostics + auto-selection. */
int tr_capture_portal_available(void);
#endif

/* Enumerate Hyprland / Wayland outputs. Returns count written (<= max_out), or < 0 on error. */
int tr_capture_list_displays(tr_display_t *out, int max_out);

/* Create or resize a headless Hyprland output (e.g. "TAILREMOTE"). Returns 0 on success.
 * If out_created is non-NULL, sets *out_created to true when this call created the output. */
int tr_capture_ensure_headless(int width, int height, int fps, float scale,
                               char *out_name, size_t out_cap, bool *out_created);

/* Remove a previously created headless Hyprland output. Returns 0 on success. */
int tr_capture_remove_headless(const char *name);

/* Create a Wayland capture session targeting display_id (NULL/"" = primary or first output). */
tr_capture_t *tr_capture_create(const char *display_id, int target_fps,
                                tr_frame_cb on_frame, void *userdata);

int tr_capture_start(tr_capture_t *cap);
void tr_capture_stop(tr_capture_t *cap);
void tr_capture_set_show_cursor(tr_capture_t *cap, bool show);
void tr_capture_disable_dmabuf(tr_capture_t *cap);
/* Copy the id of the output actually being captured ("" when unknown).
 * On the portal backend the user dialog / restore token may select a
 * different output than the requested display_id. */
void tr_capture_actual_display_id(tr_capture_t *cap, char *out, size_t out_size);
void tr_capture_request_settle(tr_capture_t *cap);

/* Diagnostics of the capture stream, for backends that read a PipeWire stream
 * (KDE portal). Counts since the stream opened. */
typedef struct {
    uint64_t buffers;         /* buffers PipeWire handed over */
    uint64_t delivered;       /* of those, frames passed on */
    uint64_t skipped_empty;   /* no new content (cursor-only update) */
    uint64_t skipped_corrupt; /* flagged corrupted by the compositor */
    uint64_t skipped_other;   /* bad size, format not negotiated, ... */
    int      state;           /* PipeWire stream state: -1 error, 0 unconnected, 1 connecting, 2 paused, 3 streaming */
} tr_capture_stats_t;
/* False when this backend has no such stream. */
bool tr_capture_get_stats(tr_capture_t *cap, tr_capture_stats_t *out);
void tr_capture_destroy(tr_capture_t *cap);

#ifdef __cplusplus
}
#endif
