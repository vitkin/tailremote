#include "../src/host/tr_stream_watch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            exit(1);                                                                     \
        }                                                                                \
    } while (0)

static void test_stream_watch(void) {
    tr_watch_state_t w;
    memset(&w, 0, sizeof(w));
    CHECK(tr_watch_step(&w, 100, 50) == 0); /* first sample only primes */
    CHECK(tr_watch_step(&w, 160, 110) == 0); /* healthy */
    CHECK(tr_watch_step(&w, 220, 110) == 0); /* frames in, none out: 1 */
    CHECK(tr_watch_step(&w, 280, 110) == 0); /* 2 */
    CHECK(tr_watch_step(&w, 340, 110) == 1); /* 3: act */
    CHECK(tr_watch_step(&w, 400, 110) == 0); /* counting restarts */
    CHECK(tr_watch_step(&w, 460, 170) == 0); /* recovered */
    /* A still screen (few or no frames in) is not a stall. */
    for (int i = 0; i < 10; i++) CHECK(tr_watch_step(&w, 460 + (uint64_t)i, 170) == 0);
    /* An interrupted run of stalls does not add up. */
    memset(&w, 0, sizeof(w));
    tr_watch_step(&w, 0, 0);
    CHECK(tr_watch_step(&w, 60, 0) == 0);
    CHECK(tr_watch_step(&w, 120, 0) == 0);
    CHECK(tr_watch_step(&w, 180, 30) == 0);
    CHECK(tr_watch_step(&w, 240, 30) == 0);
    CHECK(tr_watch_step(&w, 300, 30) == 0);
    CHECK(tr_watch_step(&w, 360, 30) == 1);
}

int main(void) {
    test_stream_watch();
    printf("test_stream_watch (linux): %d checks passed\n", g_checks);
    return 0;
}