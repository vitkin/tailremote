#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "capture/tr_capture_pipewire.h"
#include "capture/tr_portal_internal.h"
#include "capture/tr_portal_session.h"
#include "input/tr_input_portal.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define TR_CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ARGB8888 TR_FOURCC('A', 'R', '2', '4')
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')
#define TR_DRM_FORMAT_NV12     TR_FOURCC('N', 'V', '1', '2')

static void test_restore_token_persistence(void) {
    char tmpdir[] = "/tmp/tr-portal-tok-XXXXXX";
    TR_CHECK(mkdtemp(tmpdir) != NULL);

    char tok_path[512];
    snprintf(tok_path, sizeof(tok_path), "%s/portal_restore_token", tmpdir);
    TR_CHECK(setenv("TAILREMOTE_PORTAL_TOKEN_PATH", tok_path, 1) == 0);

    char out[256] = {0};
    TR_CHECK(tr_portal_token_path(out, sizeof(out)));
    TR_CHECK(strcmp(out, tok_path) == 0);

    TR_CHECK(!tr_portal_token_load(out, sizeof(out)));

    TR_CHECK(!tr_portal_token_save(""));
    TR_CHECK(!tr_portal_token_save("bad\ntoken"));
    TR_CHECK(!tr_portal_token_save("has space"));

    const char *tok1 = "portal-restore-token-abc123-XYZ";
    TR_CHECK(tr_portal_token_save(tok1));

    struct stat st;
    TR_CHECK(stat(tok_path, &st) == 0);
    TR_CHECK((st.st_mode & 0777) == 0600);

    memset(out, 0, sizeof(out));
    TR_CHECK(tr_portal_token_load(out, sizeof(out)));
    TR_CHECK(strcmp(out, tok1) == 0);

    const char *tok2 = "updated-token-987654";
    TR_CHECK(tr_portal_token_save(tok2));
    memset(out, 0, sizeof(out));
    TR_CHECK(tr_portal_token_load(out, sizeof(out)));
    TR_CHECK(strcmp(out, tok2) == 0);

    tr_portal_token_clear();
    TR_CHECK(!tr_portal_token_load(out, sizeof(out)));

    char lock_path[520];
    snprintf(lock_path, sizeof(lock_path), "%s.lock", tok_path);
    (void)unlink(lock_path);
    (void)rmdir(tmpdir);
    unsetenv("TAILREMOTE_PORTAL_TOKEN_PATH");
}

static void test_pipewire_format_and_layout(void) {
    TR_CHECK(tr_pw_spa_format_to_drm(TR_PW_SPA_FMT_BGRX) == TR_DRM_FORMAT_XRGB8888);
    TR_CHECK(tr_pw_spa_format_to_drm(TR_PW_SPA_FMT_BGRA) == TR_DRM_FORMAT_ARGB8888);
    TR_CHECK(tr_pw_spa_format_to_drm(TR_PW_SPA_FMT_RGBX) == TR_DRM_FORMAT_XBGR8888);
    TR_CHECK(tr_pw_spa_format_to_drm(TR_PW_SPA_FMT_RGBA) == TR_DRM_FORMAT_ABGR8888);
    TR_CHECK(tr_pw_spa_format_to_drm(TR_PW_SPA_FMT_NV12) == 0u);
    TR_CHECK(tr_pw_spa_format_to_drm(0u) == 0u);
    TR_CHECK(tr_pw_spa_format_to_drm(9999u) == 0u);

    uint32_t stride = 0u;
    size_t min_size = 0u;

    TR_CHECK(tr_pw_calc_frame_layout(TR_DRM_FORMAT_XRGB8888, 1920u, 1080u,
                                   7680u, 0u, 7680u * 1080u, 7680u * 1080u,
                                   &stride, &min_size));
    TR_CHECK(stride == 7680u);
    TR_CHECK(min_size == 7680u * 1080u);

    TR_CHECK(tr_pw_calc_frame_layout(TR_DRM_FORMAT_ARGB8888, 1920u, 1080u,
                                   0u, 64u, 7680u * 1080u, 64u + 7680u * 1080u,
                                   &stride, &min_size));
    TR_CHECK(stride == 7680u);

    TR_CHECK(tr_pw_calc_frame_layout(TR_DRM_FORMAT_XBGR8888, 100u, 50u,
                                   512u, 0u, 512u * 50u, 512u * 50u,
                                   &stride, &min_size));
    TR_CHECK(stride == 512u);
    TR_CHECK(min_size == 512u * 50u);

    TR_CHECK(!tr_pw_calc_frame_layout(TR_DRM_FORMAT_XRGB8888, 100u, 50u,
                                    396u, 0u, 40000u, 40000u,
                                    &stride, &min_size));

    TR_CHECK(!tr_pw_calc_frame_layout(TR_DRM_FORMAT_XRGB8888, 100u, 50u,
                                    400u, 0u, 19999u, 20000u,
                                    &stride, &min_size));

    TR_CHECK(!tr_pw_calc_frame_layout(TR_DRM_FORMAT_XRGB8888, 100u, 50u,
                                    400u, 100u, 20000u, 20050u,
                                    &stride, &min_size));

    TR_CHECK(!tr_pw_calc_frame_layout(TR_DRM_FORMAT_NV12, 1920u, 1080u,
                                      1920u, 0u, 1920u * 1620u, 1920u * 1620u,
                                      &stride, &min_size));

    TR_CHECK(!tr_pw_calc_frame_layout(TR_DRM_FORMAT_XRGB8888, 0u, 1080u,
                                    0u, 0u, 1000u, 1000u, &stride, &min_size));
    TR_CHECK(!tr_pw_calc_frame_layout(TR_DRM_FORMAT_XRGB8888, 20000u, 1080u,
                                    0u, 0u, 1000u, 1000u, &stride, &min_size));
}

typedef struct {
    int refs;
    int button_count;
    int32_t button_codes[32];
    uint32_t button_states[32];
    int key_count;
    int32_t key_codes[64];
    uint32_t key_states[64];
} input_release_sink_t;

static void sink_ref(void *ctx) { ((input_release_sink_t *)ctx)->refs++; }
static void sink_unref(void *ctx) { ((input_release_sink_t *)ctx)->refs--; }
static void sink_stream_size(void *ctx, uint32_t *w, uint32_t *h) {
    (void)ctx;
    if (w) *w = 1920u;
    if (h) *h = 1080u;
}
static int sink_motion_abs(void *ctx, double x, double y) { (void)ctx; (void)x; (void)y; return 0; }
static int sink_axis(void *ctx, double dx, double dy) { (void)ctx; (void)dx; (void)dy; return 0; }
static int sink_keysym(void *ctx, int32_t sym, uint32_t state) { (void)ctx; (void)sym; (void)state; return 0; }

static int sink_button(void *ctx, int32_t code, uint32_t state) {
    input_release_sink_t *s = (input_release_sink_t *)ctx;
    if (s->button_count < 32) {
        s->button_codes[s->button_count] = code;
        s->button_states[s->button_count] = state;
    }
    s->button_count++;
    return 0;
}

static int sink_keycode(void *ctx, int32_t code, uint32_t state) {
    input_release_sink_t *s = (input_release_sink_t *)ctx;
    if (s->key_count < 64) {
        s->key_codes[s->key_count] = code;
        s->key_states[s->key_count] = state;
    }
    s->key_count++;
    return 0;
}

static const tr_portal_input_ops_t k_release_sink_ops = {
    .ref                = sink_ref,
    .unref              = sink_unref,
    .stream_size        = sink_stream_size,
    .pointer_motion_abs = sink_motion_abs,
    .pointer_button     = sink_button,
    .pointer_axis       = sink_axis,
    .keyboard_keycode   = sink_keycode,
    .keyboard_keysym    = sink_keysym,
};

static void test_portal_input_release(void) {
    input_release_sink_t sink;
    memset(&sink, 0, sizeof(sink));

    tr_input_portal_t p;
    tr_input_portal_init(&p);
    tr_input_portal_attach(&p, &k_release_sink_ops, &sink);
    TR_CHECK(sink.refs == 1);

    tr_input_portal_mouse_button(&p, 0u, true);
    tr_input_portal_mouse_button(&p, 2u, true);
    tr_input_portal_key(&p, 30u, true);
    tr_input_portal_key(&p, 42u, true);
    tr_input_portal_magnify(&p, TR_MAGNIFY_BEGIN, true, 0.5, 0.5, 0.5);
    TR_CHECK(sink.button_count == 2);
    TR_CHECK(sink.key_count == 3);

    tr_input_portal_release_all(&p);
    TR_CHECK(sink.button_count == 4);
    TR_CHECK(sink.button_codes[2] == 0x110 && sink.button_states[2] == 0u);
    TR_CHECK(sink.button_codes[3] == 0x111 && sink.button_states[3] == 0u);
    TR_CHECK(sink.key_count == 6);
    TR_CHECK(sink.key_codes[3] == 29 && sink.key_states[3] == 0u);
    TR_CHECK(sink.key_codes[4] == 30 && sink.key_states[4] == 0u);
    TR_CHECK(sink.key_codes[5] == 42 && sink.key_states[5] == 0u);

    tr_input_portal_release_all(&p);
    TR_CHECK(sink.button_count == 4);
    TR_CHECK(sink.key_count == 6);

    tr_input_portal_detach(&p);
    TR_CHECK(sink.refs == 0);
}

static void test_portal_dup_pipewire_fd(void) {
    int pipefds[2] = {-1, -1};
    TR_CHECK(pipe(pipefds) == 0);

    tr_portal_session_t ps;
    memset(&ps, 0, sizeof(ps));
    atomic_init(&ps.open, true);
    ps.pw_fd = pipefds[0];
    pthread_mutex_init(&ps.mu, NULL);
    pthread_mutex_init(&ps.cb_mu, NULL);

    int dup_fd = tr_portal_session_dup_pipewire_fd(&ps);
    TR_CHECK(dup_fd >= 0 && dup_fd != pipefds[0]);
    TR_CHECK((fcntl(dup_fd, F_GETFD) & FD_CLOEXEC) != 0);
    close(dup_fd);

    int taken_fd = tr_portal_session_open_pw_fd(&ps);
    TR_CHECK(taken_fd == pipefds[0]);
    TR_CHECK(ps.pw_fd == -1);
    TR_CHECK(tr_portal_session_open_pw_fd(&ps) == -1);

    atomic_store(&ps.open, false);
    TR_CHECK(tr_portal_session_dup_pipewire_fd(&ps) == -1);
    TR_CHECK(tr_portal_session_open_pw_fd(&ps) == -1);

    close(pipefds[0]);
    close(pipefds[1]);
    pthread_mutex_destroy(&ps.cb_mu);
    pthread_mutex_destroy(&ps.mu);
}

static void test_virtual_restore_token_isolation(void) {
    char tmpdir[] = "/tmp/tr-portal-vtok-XXXXXX";
    TR_CHECK(mkdtemp(tmpdir) != NULL);

    TR_CHECK(setenv("XDG_CONFIG_HOME", tmpdir, 1) == 0);
    unsetenv("TAILREMOTE_PORTAL_TOKEN_PATH");
    unsetenv("TAILREMOTE_PORTAL_VIRTUAL_TOKEN_PATH");

    char phys_path[512] = {0};
    char virt_path[512] = {0};
    TR_CHECK(tr_portal_token_path(phys_path, sizeof(phys_path)));
    TR_CHECK(tr_portal_virtual_token_path(virt_path, sizeof(virt_path)));
    TR_CHECK(strstr(phys_path, "/portal_restore_token") != NULL);
    TR_CHECK(strstr(virt_path, "/portal_virtual_restore_token") != NULL);
    TR_CHECK(strcmp(phys_path, virt_path) != 0);

    char cfg_dir[512];
    snprintf(cfg_dir, sizeof(cfg_dir), "%s/tailremote", tmpdir);
    TR_CHECK(mkdir(cfg_dir, 0700) == 0);

    TR_CHECK(tr_portal_token_save("phys-token-111"));
    TR_CHECK(tr_portal_virtual_token_save("virt-token-222"));

    struct stat st;
    TR_CHECK(stat(virt_path, &st) == 0);
    TR_CHECK((st.st_mode & 0777) == 0600);

    char out[256] = {0};
    TR_CHECK(tr_portal_token_load(out, sizeof(out)));
    TR_CHECK(strcmp(out, "phys-token-111") == 0);
    TR_CHECK(tr_portal_virtual_token_load(out, sizeof(out)));
    TR_CHECK(strcmp(out, "virt-token-222") == 0);

    tr_portal_token_clear();
    TR_CHECK(!tr_portal_token_load(out, sizeof(out)));
    TR_CHECK(tr_portal_virtual_token_load(out, sizeof(out)));
    TR_CHECK(strcmp(out, "virt-token-222") == 0);

    tr_portal_virtual_token_clear();
    TR_CHECK(!tr_portal_virtual_token_load(out, sizeof(out)));

    char lock1[520], lock2[520];
    snprintf(lock1, sizeof(lock1), "%s.lock", phys_path);
    snprintf(lock2, sizeof(lock2), "%s.lock", virt_path);
    (void)unlink(lock1);
    (void)unlink(lock2);
    (void)rmdir(cfg_dir);
    (void)rmdir(tmpdir);
    unsetenv("XDG_CONFIG_HOME");
}

static void test_per_display_restore_token(void) {
    char tmpdir[] = "/tmp/tr-portal-tok-disp-XXXXXX";
    TR_CHECK(mkdtemp(tmpdir) != NULL);

    char base_path[512];
    snprintf(base_path, sizeof(base_path), "%s/portal_restore_token", tmpdir);
    TR_CHECK(setenv("TAILREMOTE_PORTAL_TOKEN_PATH", base_path, 1) == 0);

    char path[512];
    char tok[256];

    /* An empty display falls back to the global token path. */
    TR_CHECK(tr_portal_token_path_for(NULL, path, sizeof(path)));
    TR_CHECK(strcmp(path, base_path) == 0);
    TR_CHECK(tr_portal_token_path_for("", path, sizeof(path)));
    TR_CHECK(strcmp(path, base_path) == 0);

    /* Per-display suffix, sanitized for the filesystem. */
    TR_CHECK(tr_portal_token_path_for("eDP-1", path, sizeof(path)));
    snprintf(tok, sizeof(tok), "%s.eDP-1", base_path);
    TR_CHECK(strcmp(path, tok) == 0);
    TR_CHECK(tr_portal_token_path_for("weird/name x", path, sizeof(path)));
    snprintf(tok, sizeof(tok), "%s.weird_name_x", base_path);
    TR_CHECK(strcmp(path, tok) == 0);
    TR_CHECK(tr_portal_token_path_for("..", path, sizeof(path)));
    snprintf(tok, sizeof(tok), "%s.unknown", base_path);
    TR_CHECK(strcmp(path, tok) == 0);

    /* Round trip and isolation between displays. */
    TR_CHECK(!tr_portal_token_load_for("eDP-1", tok, sizeof(tok)));
    TR_CHECK(tr_portal_token_save_for("eDP-1", "token-for-edp"));
    TR_CHECK(tr_portal_token_save_for("DP-3", "token-for-dp3"));
    TR_CHECK(tr_portal_token_load_for("eDP-1", tok, sizeof(tok)));
    TR_CHECK(strcmp(tok, "token-for-edp") == 0);
    TR_CHECK(tr_portal_token_load_for("DP-3", tok, sizeof(tok)));
    TR_CHECK(strcmp(tok, "token-for-dp3") == 0);
    TR_CHECK(!tr_portal_token_load_for("HDMI-A-1", tok, sizeof(tok)));

    /* The global token is untouched by per-display saves and loads. */
    TR_CHECK(tr_portal_token_save("global-token"));
    TR_CHECK(tr_portal_token_load(tok, sizeof(tok)));
    TR_CHECK(strcmp(tok, "global-token") == 0);
    TR_CHECK(tr_portal_token_load_for("eDP-1", tok, sizeof(tok)));
    TR_CHECK(strcmp(tok, "token-for-edp") == 0);

    /* Clearing one display leaves the others alone. */
    tr_portal_token_clear_for("eDP-1");
    TR_CHECK(!tr_portal_token_load_for("eDP-1", tok, sizeof(tok)));
    TR_CHECK(tr_portal_token_load_for("DP-3", tok, sizeof(tok)));
    TR_CHECK(strcmp(tok, "token-for-dp3") == 0);

    /* Invalid tokens are rejected. */
    TR_CHECK(!tr_portal_token_save_for("DP-3", ""));
    TR_CHECK(!tr_portal_token_save_for("DP-3", "bad\ntoken"));

    /* Re-filing a token moves it between displays. */
    TR_CHECK(tr_portal_token_save_for("eDP-1", "token-for-edp"));
    tr_portal_token_refile("eDP-1", "DP-3");
    TR_CHECK(!tr_portal_token_load_for("eDP-1", tok, sizeof(tok)));
    TR_CHECK(tr_portal_token_load_for("DP-3", tok, sizeof(tok)));

    char lock_path[520];
    const char *locks[] = { "", ".eDP-1", ".DP-3" };
    for (size_t i = 0; i < sizeof(locks) / sizeof(locks[0]); i++) {
        snprintf(lock_path, sizeof(lock_path), "%s%s.lock", base_path, locks[i]);
        (void)unlink(lock_path);
    }
    (void)rmdir(tmpdir);
    unsetenv("TAILREMOTE_PORTAL_TOKEN_PATH");
}

static void test_match_output(void) {
    tr_portal_output_info_t outs[3];
    memset(outs, 0, sizeof(outs));
    outs[0].name = "eDP-1";
    outs[0].xdg_name = "DP-1-1 eDP-1 DP-1-2";
    outs[0].has_logical_pos = true;
    outs[0].logical_x = 0;
    outs[0].logical_y = 0;
    outs[1].name = "DP-3";
    outs[1].has_logical_pos = true;
    outs[1].logical_x = 1920;
    outs[1].logical_y = 0;
    outs[2].name = "DP-5";
    outs[2].has_logical_pos = true;
    outs[2].logical_x = 3840;
    outs[2].logical_y = 0;

    TR_CHECK(tr_portal_match_output(outs, 3, "eDP-1", false, 0, 0) == 0);
    TR_CHECK(tr_portal_match_output(outs, 3, "DP-3", false, 0, 0) == 1);
    TR_CHECK(tr_portal_match_output(outs, 3, "DP-1-1 eDP-1 DP-1-2", false, 0, 0) == 0);
    /* Position fallback when the mapping id matches nothing. */
    TR_CHECK(tr_portal_match_output(outs, 3, "", true, 1920, 0) == 1);
    TR_CHECK(tr_portal_match_output(outs, 3, "unknown-output", true, 3840, 0) == 2);
    /* A single output matches unconditionally. */
    tr_portal_output_info_t one[1];
    memset(one, 0, sizeof(one));
    one[0].name = "eDP-1";
    TR_CHECK(tr_portal_match_output(one, 1, "", false, 0, 0) == 0);
    /* Nothing to match among several outputs. */
    TR_CHECK(tr_portal_match_output(outs, 3, "", false, 0, 0) == -1);
    TR_CHECK(tr_portal_match_output(outs, 0, "eDP-1", false, 0, 0) == -1);
}

static void test_input_restore_token(void) {
    char tmpdir[] = "/tmp/tr-portal-tok-inp-XXXXXX";
    TR_CHECK(mkdtemp(tmpdir) != NULL);

    char inp_path[512];
    snprintf(inp_path, sizeof(inp_path), "%s/portal_input_restore_token", tmpdir);
    TR_CHECK(setenv("TAILREMOTE_PORTAL_INPUT_TOKEN_PATH", inp_path, 1) == 0);

    char out[256] = {0};
    TR_CHECK(tr_portal_input_token_path(out, sizeof(out)));
    TR_CHECK(strcmp(out, inp_path) == 0);
    TR_CHECK(!tr_portal_input_token_load(out, sizeof(out)));

    TR_CHECK(tr_portal_input_token_save("input-token-123"));

    struct stat st;
    TR_CHECK(stat(inp_path, &st) == 0);
    TR_CHECK((st.st_mode & 0777) == 0600);

    memset(out, 0, sizeof(out));
    TR_CHECK(tr_portal_input_token_load(out, sizeof(out)));
    TR_CHECK(strcmp(out, "input-token-123") == 0);

    /* The capture tokens live in their own files and are unaffected. */
    char cap_path[512];
    snprintf(cap_path, sizeof(cap_path), "%s/portal_restore_token", tmpdir);
    TR_CHECK(setenv("TAILREMOTE_PORTAL_TOKEN_PATH", cap_path, 1) == 0);
    TR_CHECK(tr_portal_token_save("capture-token-456"));
    memset(out, 0, sizeof(out));
    TR_CHECK(tr_portal_token_load(out, sizeof(out)));
    TR_CHECK(strcmp(out, "capture-token-456") == 0);
    memset(out, 0, sizeof(out));
    TR_CHECK(tr_portal_input_token_load(out, sizeof(out)));
    TR_CHECK(strcmp(out, "input-token-123") == 0);

    tr_portal_input_token_clear();
    TR_CHECK(!tr_portal_input_token_load(out, sizeof(out)));
    memset(out, 0, sizeof(out));
    TR_CHECK(tr_portal_token_load(out, sizeof(out)));
    TR_CHECK(strcmp(out, "capture-token-456") == 0);

    char lock_path[520];
    snprintf(lock_path, sizeof(lock_path), "%s.lock", inp_path);
    (void)unlink(lock_path);
    snprintf(lock_path, sizeof(lock_path), "%s.lock", cap_path);
    (void)unlink(lock_path);
    (void)rmdir(tmpdir);
    unsetenv("TAILREMOTE_PORTAL_INPUT_TOKEN_PATH");
    unsetenv("TAILREMOTE_PORTAL_TOKEN_PATH");
}

int main(void) {
    test_restore_token_persistence();
    test_virtual_restore_token_isolation();
    test_per_display_restore_token();
    test_input_restore_token();
    test_match_output();
    test_pipewire_format_and_layout();
    test_portal_input_release();
    test_portal_dup_pipewire_fd();
    printf("test_portal_pipewire: OK\n");
    return 0;
}
