#pragma once

/*
 * Stall detection for the video path. The watchdog in tr_host_media.c samples
 * the counters every two seconds; this decides whether the encoder has stopped
 * producing while the capture keeps offering frames (what a silently wedged
 * encoder looks like from outside).
 */

#include <stdint.h>

typedef struct {
    uint64_t cap;   /* capture frames at the last sample */
    uint64_t enc;   /* encoded frames at the last sample */
    int stuck;      /* consecutive samples with frames in and none out */
    int primed;
} tr_watch_state_t;

#define TR_WATCH_MIN_FRAMES_IN 5 /* frames offered in a sample for it to count */
#define TR_WATCH_STUCK_SAMPLES 3 /* samples in a row before acting (6 s) */

/* Returns 1 when the encoder should be recreated, else 0. */
static inline int tr_watch_step(tr_watch_state_t *w, uint64_t cap, uint64_t enc) {
    int act = 0;
    if (w->primed) {
        uint64_t dcap = cap - w->cap, denc = enc - w->enc;
        if (dcap >= TR_WATCH_MIN_FRAMES_IN && denc == 0) {
            if (++w->stuck >= TR_WATCH_STUCK_SAMPLES) {
                act = 1;
                w->stuck = 0;
            }
        } else {
            w->stuck = 0;
        }
    }
    w->cap = cap;
    w->enc = enc;
    w->primed = 1;
    return act;
}
