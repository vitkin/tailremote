#include "tr_host.h"
#include "tr_audio.h"
#include "tr_capture.h"
#include "tr_encoder.h"
#include "tailhttp.h"
#include "tr_input.h"
#include "tr_json.h"
#include "tr_omarchy.h"
#include "tr_tailscale.h"
#include "tr_transfer.h"
#include "tr_wayland_dnd.h"
#include "tr_wol.h"
#include "tailrtc.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define TR_MAX_SESSIONS              8
#define TR_MAX_DISPLAYS              16
#define TR_AUTH_MAX_FAILS            10
#define TR_AUTH_WINDOW_MS            60000ULL
#define TR_MAX_AUTH_TRACK            64
#define TR_SESSION_CONNECT_TIMEOUT_MS 30000ULL
#define TR_SESSION_REAP_DISCONN_MS    5000ULL
#define TR_IDLE_VDISP_CLEANUP_MS      3000ULL
#define TR_VDISP_CREATE_LEASE_MS      30000ULL

typedef struct {
    bool active;
    uint64_t id;
    char owner[64];
    bool invalidated;
} pending_offer_t;

typedef struct {
    char ip[64];
    int fails;
    uint64_t window_start_ms;
} auth_fail_entry_t;

typedef struct tr_session {
    bool in_use;
    char id[40];
    char owner[64];
    char display_id[64];
    char host_ip[64];
    bool direct;
    int fps;
    uint32_t max_bitrate_bps;
    bool show_cursor;
    bool audio_enabled;
    tr_codec_t codec;

    struct tr_host *host;
    tailrtc_t *rtc;
    tr_capture_t *cap;
    tr_encoder_t *enc;
    tr_audio_t *audio;
    tr_input_t *input;

    pthread_mutex_t media_mu;
    atomic_bool force_idr;
    atomic_bool connected;
    atomic_bool pacer_active;
    atomic_bool tearing_down;
    atomic_bool capture_dmabuf;
    atomic_uint_fast64_t frames_encoded;
    atomic_uint_fast64_t disconnected_ms;
    uint64_t created_ms;
    double total_encode_sec;
    uint32_t frame_width;
    uint32_t frame_height;
    uint32_t target_bitrate_bps;
    char backend[64];
    char last_error[128];
    int64_t first_video_pts_us;
    int64_t first_audio_pts_us;
    uint32_t last_pointer_seq;
} tr_session_t;

struct tr_host {
    tr_host_config_t cfg;
    char web_dir[PATH_MAX];
    char hostname[128];
    const char *device_type;
    char direct_token[65];
    char url[320];
    char headless_name[64];
    bool dynamic_headless;
    uint64_t idle_since_ms;
    uint64_t vdisp_lease_until_ms;
    bool serve_started;
    bool serve_owned;

    tailhttp_server_t *http;
    tailhttp_server_t *direct_http;
    uint16_t direct_port;
    tr_transfer_t *transfer;
    tr_input_t *input;
    tr_ts_status_t ts;
    tr_omarchy_theme_t omarchy;
    tr_sleep_inhibit_t sleep_inhibit;

    pthread_mutex_t mu;
    pthread_mutex_t vdisp_mu;
    bool stopping;
    uint64_t direct_auth_gen;
    int pending_offers;
    uint64_t next_pending_offer_id;
    pending_offer_t pending_offers_list[TR_MAX_SESSIONS];
    tr_session_t *sessions[TR_MAX_SESSIONS];
    auth_fail_entry_t auth_fails[TR_MAX_AUTH_TRACK];
    char last_session_error[256];

    pthread_t reaper_thread;
    bool reaper_started;
    pthread_mutex_t reaper_mu;
    pthread_cond_t reaper_cv;
    bool reaper_stop;
};

static const char *detect_device_type(void) {
    DIR *dir = opendir("/sys/class/power_supply");
    if (!dir) return "desktop";
    const char *result = "desktop";
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        if (strncmp(ent->d_name, "BAT", 3) == 0) {
            result = "laptop";
            break;
        }
        char path[PATH_MAX];
        int n = snprintf(path, sizeof(path), "/sys/class/power_supply/%s/type", ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(path)) continue;
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char buf[32] = {0};
        bool is_battery = fgets(buf, sizeof(buf), f) && strncmp(buf, "Battery", 7) == 0;
        fclose(f);
        if (!is_battery) continue;
        n = snprintf(path, sizeof(path), "/sys/class/power_supply/%s/scope", ent->d_name);
        if (n > 0 && (size_t)n < sizeof(path)) {
            FILE *sf = fopen(path, "r");
            if (sf) {
                char scope[32] = {0};
                bool is_device = fgets(scope, sizeof(scope), sf) && strncmp(scope, "Device", 6) == 0;
                fclose(sf);
                if (is_device) continue;
            }
        }
        result = "laptop";
        break;
    }
    closedir(dir);
    return result;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static void generate_random_hex(char *out, size_t nbytes) {
    uint8_t raw[32];
    if (nbytes > sizeof(raw)) nbytes = sizeof(raw);
    int fd = open("/dev/urandom", O_RDONLY);
    size_t got = 0;
    if (fd >= 0) {
        while (got < nbytes) {
            ssize_t r = read(fd, raw + got, nbytes - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
    }
    if (got < nbytes) {
        uint64_t s = now_ms() ^ ((uint64_t)getpid() << 16);
        for (size_t i = got; i < nbytes; ++i) {
            s = s * 6364136223846793005ULL + 1442695040888963407ULL;
            raw[i] = (uint8_t)(s >> 32);
        }
    }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < nbytes; ++i) {
        out[i * 2]     = hex[raw[i] >> 4];
        out[i * 2 + 1] = hex[raw[i] & 0xF];
    }
    out[nbytes * 2] = '\0';
}

static uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static float read_le_f32(const uint8_t *p) {
    uint32_t u = read_le32(p);
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static void refresh_idle_inhibit_locked(tr_host_t *host) {
    if (!host) return;
    bool any_connected = false;
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i] && atomic_load(&host->sessions[i]->connected)) {
            any_connected = true;
            break;
        }
    }
    if (host->input) {
        tr_input_set_idle_inhibit(host->input, any_connected);
    }
    tr_sleep_inhibit_set(&host->sleep_inhibit, any_connected);
}

/* ============================================================================
 * Media & TailRTC Callbacks
 * ============================================================================ */

static void on_encoded_packet(const tr_encoded_pkt_t *pkt, void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s || !s->rtc || !pkt || !pkt->data || pkt->size == 0) return;

    if (s->first_video_pts_us == 0) s->first_video_pts_us = pkt->pts_us;
    int64_t delta_us = pkt->pts_us - s->first_video_pts_us;
    if (delta_us < 0) delta_us = 0;
    uint32_t rtp_ts = (uint32_t)(((uint64_t)delta_us * 90ULL) / 1000ULL);

    tailrtc_video_frame_t vf;
    memset(&vf, 0, sizeof(vf));
    vf.codec = (s->codec == TR_CODEC_HEVC) ? TAILRTC_CODEC_H265 : TAILRTC_CODEC_H264;
    vf.data = pkt->data;
    vf.len = pkt->size;
    vf.is_avcc = 0; /* Annex-B bitstream from tr_encoder */
    vf.rtp_timestamp_90khz = rtp_ts;
    vf.is_keyframe = pkt->is_keyframe ? 1 : 0;

    tailrtc_send_video_frame_ex(s->rtc, &vf);
    atomic_fetch_add(&s->frames_encoded, 1);
    s->total_encode_sec += pkt->encode_ms / 1000.0;
}

static void on_capture_frame(const tr_frame_t *frame, void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s || !frame || frame->width == 0 || frame->height == 0) return;
    if (!atomic_load(&s->connected) || atomic_load(&s->tearing_down)) return;

    pthread_mutex_lock(&s->media_mu);
    if (!s->enc || s->frame_width != frame->width || s->frame_height != frame->height) {
        if (s->enc) {
            tr_encoder_destroy(s->enc);
            s->enc = NULL;
        }
        tr_encoder_cfg_t ecfg;
        memset(&ecfg, 0, sizeof(ecfg));
        ecfg.codec = s->codec;
        ecfg.width = frame->width;
        ecfg.height = frame->height;
        ecfg.fps = (uint32_t)(s->fps > 0 ? s->fps : 60);
        ecfg.bitrate_bps = s->target_bitrate_bps > 0 ? s->target_bitrate_bps : s->max_bitrate_bps;
        ecfg.h264_profile_idc = 100; /* High profile */
        ecfg.h264_profile_iop = 0;

        s->enc = tr_encoder_create(&ecfg, on_encoded_packet, s);
        if (!s->enc) {
            snprintf(s->last_error, sizeof(s->last_error), "Hardware encoder initialization failed");
            pthread_mutex_unlock(&s->media_mu);
            return;
        }
        s->frame_width = frame->width;
        s->frame_height = frame->height;
        const char *bname = tr_encoder_backend_name(s->enc);
        snprintf(s->backend, sizeof(s->backend), "%s", bname ? bname : "hw");
        atomic_store(&s->force_idr, true);
    }

    bool idr = atomic_exchange(&s->force_idr, false);
    if (tr_encoder_encode(s->enc, frame, idr) != 0) {
        if (frame->is_dmabuf && s->cap) {
            atomic_store(&s->capture_dmabuf, false);
            tr_capture_disable_dmabuf(s->cap);
        } else {
            snprintf(s->last_error, sizeof(s->last_error), "Frame encode error");
        }
    } else {
        atomic_store(&s->capture_dmabuf, frame->is_dmabuf);
    }
    pthread_mutex_unlock(&s->media_mu);
}

static void on_capture_cursor(const tr_cursor_t *cursor, void *userdata) {
    (void)cursor;
    (void)userdata;
    /* Wayland cursor shape updates can be mapped to CSS cursor-shape JSON messages as needed. */
}

static void on_audio_packet(const uint8_t *opus_data, size_t opus_len,
                            int64_t pts_us, void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s || !s->rtc || !opus_data || opus_len == 0) return;
    if (s->first_audio_pts_us == 0) s->first_audio_pts_us = pts_us;
    int64_t delta_us = pts_us - s->first_audio_pts_us;
    if (delta_us < 0) delta_us = 0;
    uint32_t rtp_ts = (uint32_t)(((uint64_t)delta_us * 48ULL) / 1000ULL);
    tailrtc_send_audio_packet(s->rtc, opus_data, opus_len, rtp_ts);
}

static void on_rtc_connected(void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s || atomic_load(&s->tearing_down)) return;
    atomic_store(&s->connected, true);
    atomic_store(&s->disconnected_ms, 0);
    atomic_store(&s->force_idr, true);
    pthread_mutex_lock(&s->media_mu);
    if (!atomic_load(&s->tearing_down)) {
        if (!atomic_exchange(&s->pacer_active, true)) {
            tailhttp_pacer_session_started();
        }
        if (s->cap) {
            tr_capture_request_settle(s->cap);
        }
    }
    pthread_mutex_unlock(&s->media_mu);
    pthread_mutex_lock(&s->host->mu);
    refresh_idle_inhibit_locked(s->host);
    pthread_mutex_unlock(&s->host->mu);
}

static void on_rtc_disconnected(void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s) return;
    atomic_store(&s->connected, false);
    atomic_store(&s->disconnected_ms, now_ms());
    pthread_mutex_lock(&s->media_mu);
    if (atomic_exchange(&s->pacer_active, false)) {
        tailhttp_pacer_session_ended();
    }
    pthread_mutex_unlock(&s->media_mu);
    if (atomic_load(&s->tearing_down)) return;
    tr_input_t *in = s->input ? s->input : (s->host ? s->host->input : NULL);
    if (in) {
        tr_input_release_all(in);
    }
    pthread_mutex_lock(&s->host->mu);
    refresh_idle_inhibit_locked(s->host);
    pthread_mutex_unlock(&s->host->mu);
}

static void on_rtc_request_keyframe(void *userdata) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s) return;
    atomic_store(&s->force_idr, true);
}

static void on_rtc_target_bitrate(void *userdata, uint32_t bitrate_bps) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s) return;
    bool congested = false;
    pthread_mutex_lock(&s->media_mu);
    uint32_t cap = s->max_bitrate_bps > 0 ? s->max_bitrate_bps : bitrate_bps;
    uint32_t clamped = bitrate_bps < 300000u ? 300000u : bitrate_bps;
    if (cap > 0 && clamped > cap) {
        clamped = cap;
    }
    uint32_t effective_prev = (cap > 0 && s->target_bitrate_bps > cap) ? cap : s->target_bitrate_bps;
    if (effective_prev > 0 && (uint64_t)clamped * 100ULL <= (uint64_t)effective_prev * 95ULL) {
        congested = true;
    }
    s->target_bitrate_bps = clamped;
    if (s->enc) {
        tr_encoder_set_bitrate(s->enc, clamped);
    }
    pthread_mutex_unlock(&s->media_mu);
    if (congested) {
        tailhttp_pacer_note_congestion();
    }
}

static void on_rtc_datachannel_open(void *userdata, const char *label) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s || !s->rtc || !label) return;
    if (strcmp(label, "input") == 0) {
        const char *msg = "{\"type\":\"cursor-embedded\",\"embedded\":false}";
        tailrtc_send_datachannel(s->rtc, msg, strlen(msg));
    }
}

static void handle_json_input(tr_session_t *s, const char *data, size_t len) {
    tr_jv_t *root = tr_json_parse(data, len);
    if (!tr_jv_is_obj(root)) {
        tr_json_free(root);
        return;
    }
    tr_input_t *in = s->input ? s->input : (s->host ? s->host->input : NULL);
    const char *type = tr_jv_str(tr_jv_get(root, "type"), "");
    if (strcmp(type, "pointer") == 0 && in) {
        const char *action = tr_jv_str(tr_jv_get(root, "action"), "");
        double x = tr_jv_num(tr_jv_get(root, "x"), 0.5);
        double y = tr_jv_num(tr_jv_get(root, "y"), 0.5);
        uint32_t btn = (uint32_t)tr_jv_i64(tr_jv_get(root, "button"), 0);
        tr_input_mouse_move(in, x, y);
        if (strcmp(action, "down") == 0) tr_input_mouse_button(in, btn, true);
        else if (strcmp(action, "up") == 0) tr_input_mouse_button(in, btn, false);
    } else if (strcmp(type, "wheel") == 0 && in) {
        const tr_jv_t *jx = tr_jv_get(root, "x");
        const tr_jv_t *jy = tr_jv_get(root, "y");
        if (tr_jv_is_num(jx) && tr_jv_is_num(jy)) {
            tr_input_mouse_move(in, tr_jv_num(jx, 0.5), tr_jv_num(jy, 0.5));
        }
        double dx = tr_jv_num(tr_jv_get(root, "dx"), 0.0);
        double dy = tr_jv_num(tr_jv_get(root, "dy"), 0.0);
        tr_input_mouse_wheel(in, dx, dy);
    } else if (strcmp(type, "key") == 0 && in) {
        const char *action = tr_jv_str(tr_jv_get(root, "action"), "");
        const char *code = tr_jv_str(tr_jv_get(root, "code"), "");
        uint8_t mods = (uint8_t)tr_jv_i64(tr_jv_get(root, "modifiers"), 0);
        if (code[0]) {
            tr_input_key(in, code, strcmp(action, "down") == 0, mods);
        }
    }
    tr_json_free(root);
}

static void on_rtc_datachannel_message(void *userdata, const uint8_t *data, size_t len) {
    tr_session_t *s = (tr_session_t *)userdata;
    if (!s || !data || len == 0) return;

    /* Binary input frames from web/input.js (opcodes 0x01..0x06) */
    uint8_t op = data[0];
    tr_input_t *in = s->input ? s->input : (s->host ? s->host->input : NULL);

    if (op == 0x01 && len == 10 && in) {
        /* BIN_MOUSE_MOVE: [0]=1, [1]=mods, [2..3]=u16 x, [4..5]=u16 y, [6..9]=u32 seq */
        uint32_t seq = read_le32(data + 6);
        if (seq != 0 && s->last_pointer_seq != 0 && (int32_t)(seq - s->last_pointer_seq) <= 0) {
            return;
        }
        s->last_pointer_seq = seq;
        double nx = (double)read_le16(data + 2) / 65535.0;
        double ny = (double)read_le16(data + 4) / 65535.0;
        tr_input_mouse_move(in, nx, ny);
        return;
    }
    if ((op == 0x02 || op == 0x03) && len == 11 && in) {
        /* BIN_MOUSE_DOWN / UP: [0]=2/3, [1]=mods, [2]=button, [3..4]=u16 x, [5..6]=u16 y, [7..10]=u32 seq */
        uint8_t button = data[2];
        double nx = (double)read_le16(data + 3) / 65535.0;
        double ny = (double)read_le16(data + 5) / 65535.0;
        s->last_pointer_seq = read_le32(data + 7);
        tr_input_mouse_move(in, nx, ny);
        tr_input_mouse_button(in, button, op == 0x02);
        return;
    }
    if (op == 0x04 && len == 15 && in) {
        /* BIN_WHEEL: [0]=4, [1]=mods, [2]=flags, [3..4]=u16 x, [5..6]=u16 y, [7..10]=f32 dx, [11..14]=f32 dy */
        uint8_t flags = data[2];
        if (flags & 0x02) {
            double nx = (double)read_le16(data + 3) / 65535.0;
            double ny = (double)read_le16(data + 5) / 65535.0;
            tr_input_mouse_move(in, nx, ny);
        }
        float dx = read_le_f32(data + 7);
        float dy = read_le_f32(data + 11);
        tr_input_mouse_wheel(in, (double)dx, (double)dy);
        return;
    }
    if ((op == 0x05 || op == 0x06) && len >= 5 && in) {
        /* BIN_KEY_DOWN / UP: [0]=5/6, [1]=mods, [2]=repeat, [3]=code_len, [4..]=code */
        uint8_t mods = data[1];
        uint8_t code_len = data[3];
        if ((size_t)4 + code_len <= len) {
            char code[256];
            memcpy(code, data + 4, code_len);
            code[code_len] = '\0';
            tr_input_key(in, code, op == 0x05, mods);
        }
        return;
    }

    /* Plain text control messages */
    if (len == 16 && memcmp(data, "request-keyframe", 16) == 0) {
        atomic_store(&s->force_idr, true);
        pthread_mutex_lock(&s->media_mu);
        if (s->cap) tr_capture_request_settle(s->cap);
        pthread_mutex_unlock(&s->media_mu);
        return;
    }
    if (len == 11 && memcmp(data, "video-ready", 11) == 0) {
        return;
    }

    /* JSON control / input payload */
    if (data[0] == '{') {
        handle_json_input(s, (const char *)data, len);
    }
}

static bool detach_session_locked(tr_host_t *host, tr_session_t *s) {
    if (!host || !s) return false;
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i] == s) {
            host->sessions[i] = NULL;
            atomic_store(&s->tearing_down, true);
            atomic_store(&s->connected, false);
            return true;
        }
    }
    return false;
}

static void teardown_session_resources(tr_session_t *s) {
    if (!s) return;
    atomic_store(&s->tearing_down, true);
    atomic_store(&s->connected, false);
    if (s->audio) {
        tr_audio_stop(s->audio);
        tr_audio_destroy(s->audio);
        s->audio = NULL;
    }
    pthread_mutex_lock(&s->media_mu);
    tr_capture_t *cap = s->cap;
    s->cap = NULL;
    pthread_mutex_unlock(&s->media_mu);
    if (cap) {
        tr_capture_stop(cap);
        tr_capture_destroy(cap);
    }
    if (s->rtc) {
        tailrtc_destroy(s->rtc);
        s->rtc = NULL;
    }
    if (s->input) {
        tr_input_destroy(s->input);
        s->input = NULL;
    }
    pthread_mutex_lock(&s->media_mu);
    if (atomic_exchange(&s->pacer_active, false)) {
        tailhttp_pacer_session_ended();
    }
    if (s->enc) {
        tr_encoder_destroy(s->enc);
        s->enc = NULL;
    }
    pthread_mutex_unlock(&s->media_mu);
    pthread_mutex_destroy(&s->media_mu);
    free(s);
}

static void wake_reaper(tr_host_t *host) {
    if (!host) return;
    pthread_mutex_lock(&host->reaper_mu);
    pthread_cond_signal(&host->reaper_cv);
    pthread_mutex_unlock(&host->reaper_mu);
}

static bool update_idle_state_locked(tr_host_t *host) {
    if (!host) return false;
    bool any_active = (host->pending_offers > 0);
    for (int i = 0; !any_active && i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i]) {
            any_active = true;
        }
    }
    if (any_active) {
        host->idle_since_ms = 0;
        return false;
    }
    if (host->dynamic_headless && host->headless_name[0] != '\0') {
        uint64_t now = now_ms();
        if (host->vdisp_lease_until_ms > now) {
            host->idle_since_ms = 0;
            return true;
        }
        if (host->idle_since_ms == 0) {
            host->idle_since_ms = now;
            return true;
        }
    } else {
        host->idle_since_ms = 0;
        host->vdisp_lease_until_ms = 0;
    }
    return false;
}

static bool release_pending_offer_locked(tr_host_t *host, uint64_t offer_id) {
    bool invalidated = false;
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        if (host->pending_offers_list[i].active && host->pending_offers_list[i].id == offer_id) {
            invalidated = host->pending_offers_list[i].invalidated;
            memset(&host->pending_offers_list[i], 0, sizeof(host->pending_offers_list[i]));
            if (host->pending_offers > 0) host->pending_offers--;
            return invalidated;
        }
    }
    return true;
}

static void release_pending_offer(tr_host_t *host, uint64_t offer_id) {
    if (!host) return;
    pthread_mutex_lock(&host->mu);
    release_pending_offer_locked(host, offer_id);
    bool need_wake = update_idle_state_locked(host);
    pthread_mutex_unlock(&host->mu);
    if (need_wake) wake_reaper(host);
}

static void reap_stale_sessions(tr_host_t *host) {
    if (!host) return;
    uint64_t now = now_ms();
    tr_session_t *dead[TR_MAX_SESSIONS];
    int dead_count = 0;
    bool need_wake = false;

    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        tr_session_t *s = host->sessions[i];
        if (!s || atomic_load(&s->connected)) continue;
        uint64_t disc = atomic_load(&s->disconnected_ms);
        bool expired = false;
        if (disc > 0) {
            expired = (now >= disc && (now - disc) >= TR_SESSION_REAP_DISCONN_MS);
        } else {
            expired = (now >= s->created_ms && (now - s->created_ms) >= TR_SESSION_CONNECT_TIMEOUT_MS);
        }
        if (expired) {
            host->sessions[i] = NULL;
            atomic_store(&s->tearing_down, true);
            atomic_store(&s->connected, false);
            dead[dead_count++] = s;
        }
    }
    if (dead_count > 0) {
        refresh_idle_inhibit_locked(host);
        need_wake = update_idle_state_locked(host);
    }
    pthread_mutex_unlock(&host->mu);

    for (int i = 0; i < dead_count; ++i) {
        teardown_session_resources(dead[i]);
    }
    if (need_wake) {
        wake_reaper(host);
    }
}

static bool refresh_tailscale_state(tr_host_t *host, bool force_query) {
    if (!host || host->cfg.direct_mode) return false;

    pthread_mutex_lock(&host->mu);
    bool stopping = host->stopping;
    bool serve_started = host->serve_started;
    bool no_serve = host->cfg.no_serve;
    uint16_t bound_port = host->http ? tailhttp_port(host->http) : host->cfg.port;
    uint16_t https_port = host->cfg.https_port;
    bool was_ready = host->ts.running && host->ts.url[0] != '\0' &&
                     (no_serve || serve_started) && host->ts.error[0] == '\0';
    pthread_mutex_unlock(&host->mu);

    if (stopping) return false;
    if (was_ready && !force_query) return false;

    tr_ts_status_t fresh;
    tr_tailscale_query(&fresh, https_port);
    if (fresh.running && fresh.url[0] == '\0' && fresh.error[0] == '\0') {
        snprintf(fresh.error, sizeof(fresh.error), "Tailscale MagicDNS URL unavailable");
    }

    pthread_mutex_lock(&host->mu);
    stopping = host->stopping;
    serve_started = host->serve_started;
    pthread_mutex_unlock(&host->mu);
    if (stopping) return false;

    if (fresh.running && fresh.url[0] != '\0') {
        if (!no_serve && !serve_started) {
            char serr[256] = {0};
            int serve_rc = tr_tailscale_serve_start(bound_port, https_port, serr, sizeof(serr));

            pthread_mutex_lock(&host->mu);
            if (host->stopping) {
                pthread_mutex_unlock(&host->mu);
                if (serve_rc == 0) {
                    tr_tailscale_serve_stop(https_port);
                }
                return false;
            }
            host->ts = fresh;
            if (fresh.hostname[0]) {
                snprintf(host->hostname, sizeof(host->hostname), "%s", fresh.hostname);
            }
            if (serve_rc == 0) {
                host->serve_started = true;
                host->serve_owned = true;
                snprintf(host->url, sizeof(host->url), "%s", fresh.url);
                pthread_mutex_unlock(&host->mu);
                if (!was_ready) {
                    char note[384];
                    snprintf(note, sizeof(note), "Listening at %s", fresh.url);
                    tr_omarchy_notify("TailRemote ready", note);
                }
                return false;
            }
            snprintf(host->ts.error, sizeof(host->ts.error), "%s",
                     serr[0] ? serr : "tailscale serve failed");
            host->serve_started = false;
            snprintf(host->url, sizeof(host->url), "http://127.0.0.1:%u", (unsigned)bound_port);
            pthread_mutex_unlock(&host->mu);
            return true;
        }

        pthread_mutex_lock(&host->mu);
        if (!host->stopping) {
            host->ts = fresh;
            snprintf(host->url, sizeof(host->url), "%s", fresh.url);
            if (fresh.hostname[0]) {
                snprintf(host->hostname, sizeof(host->hostname), "%s", fresh.hostname);
            }
        }
        pthread_mutex_unlock(&host->mu);
        return false;
    }

    pthread_mutex_lock(&host->mu);
    if (!host->stopping) {
        host->ts = fresh;
        host->serve_started = false;
        snprintf(host->url, sizeof(host->url), "http://127.0.0.1:%u", (unsigned)bound_port);
        if (fresh.hostname[0]) {
            snprintf(host->hostname, sizeof(host->hostname), "%s", fresh.hostname);
        }
    }
    pthread_mutex_unlock(&host->mu);
    return true;
}

static void cleanup_idle_virtual_display(tr_host_t *host) {
    if (!host) return;
    char vdisp[64] = {0};
    uint64_t now = now_ms();

    pthread_mutex_lock(&host->vdisp_mu);
    pthread_mutex_lock(&host->mu);
    bool any_active = (host->pending_offers > 0);
    for (int i = 0; !any_active && i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i]) {
            any_active = true;
        }
    }
    if (any_active) {
        host->idle_since_ms = 0;
    } else if (host->dynamic_headless && host->headless_name[0] != '\0') {
        if (host->vdisp_lease_until_ms > now) {
            host->idle_since_ms = 0;
        } else if (host->idle_since_ms == 0) {
            host->idle_since_ms = now;
        } else if (now >= host->idle_since_ms &&
                   (now - host->idle_since_ms) >= TR_IDLE_VDISP_CLEANUP_MS) {
            snprintf(vdisp, sizeof(vdisp), "%s", host->headless_name);
            host->headless_name[0] = '\0';
            host->dynamic_headless = false;
            host->idle_since_ms = 0;
            host->vdisp_lease_until_ms = 0;
        }
    } else {
        host->idle_since_ms = 0;
        host->vdisp_lease_until_ms = 0;
    }
    pthread_mutex_unlock(&host->mu);

    if (vdisp[0]) {
        tr_capture_remove_headless(vdisp);
    }
    pthread_mutex_unlock(&host->vdisp_mu);
}

static void *reaper_thread_main(void *arg) {
    tr_host_t *host = (tr_host_t *)arg;
    uint64_t last_ts_check_ms = now_ms();
    bool ts_needs_recovery = false;

    pthread_mutex_lock(&host->mu);
    if (!host->cfg.direct_mode) {
        ts_needs_recovery = !host->ts.running || !host->ts.url[0] ||
                            (!host->cfg.no_serve && !host->serve_started) ||
                            host->ts.error[0] != '\0';
    }
    pthread_mutex_unlock(&host->mu);

    pthread_mutex_lock(&host->reaper_mu);
    while (!host->reaper_stop) {
        pthread_mutex_unlock(&host->reaper_mu);
        pthread_mutex_lock(&host->mu);
        bool idle_pending = host->dynamic_headless && host->headless_name[0] != '\0' &&
                            (host->idle_since_ms > 0 || host->vdisp_lease_until_ms > 0);
        pthread_mutex_unlock(&host->mu);
        pthread_mutex_lock(&host->reaper_mu);
        if (host->reaper_stop) break;

        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_sec += idle_pending ? 1 : (ts_needs_recovery ? 4 : 5);
        pthread_cond_timedwait(&host->reaper_cv, &host->reaper_mu, &ts);
        if (host->reaper_stop) break;
        pthread_mutex_unlock(&host->reaper_mu);

        reap_stale_sessions(host);
        cleanup_idle_virtual_display(host);
        uint64_t now = now_ms();
        bool periodic_check = (now >= last_ts_check_ms && (now - last_ts_check_ms) >= 30000ULL);
        if (ts_needs_recovery || periodic_check) {
            last_ts_check_ms = now;
            ts_needs_recovery = refresh_tailscale_state(host, periodic_check);
        }

        pthread_mutex_lock(&host->reaper_mu);
    }
    pthread_mutex_unlock(&host->reaper_mu);
    return NULL;
}

/* ============================================================================
 * Auth & Peer Identity Helpers
 * ============================================================================ */

static bool is_loopback_ip(const char *ip) {
    return ip && (strcmp(ip, "127.0.0.1") == 0 || strcmp(ip, "::1") == 0);
}

static bool extract_xff_last_ip(const tailhttp_req_t *req, char *out, size_t cap) {
    if (!req || !out || cap == 0) return false;
    const char *xff = tailhttp_header(req, "X-Forwarded-For");
    if (!xff || !xff[0]) return false;
    const char *last = strrchr(xff, ',');
    const char *p = last ? last + 1 : xff;
    while (*p == ' ' || *p == '\t') p++;
    snprintf(out, cap, "%s", p);
    size_t l = strlen(out);
    while (l > 0 && (out[l - 1] == ' ' || out[l - 1] == '\t')) out[--l] = '\0';
    return out[0] != '\0';
}

static void get_caller_ip(const tr_host_t *host, const tailhttp_req_t *req, bool is_direct_req,
                          char *out, size_t cap) {
    if (!is_direct_req && !host->cfg.direct_mode) {
        if (extract_xff_last_ip(req, out, cap)) {
            return;
        }
    }
    snprintf(out, cap, "%s", req->peer_ip);
}

static bool is_local_request(const tr_host_t *host, const tailhttp_req_t *req, bool is_direct_req) {
    if (!host || !req || is_direct_req || host->cfg.direct_mode) return false;
    if (!is_loopback_ip(req->peer_ip)) return false;
    if (tailhttp_header(req, "X-Forwarded-For") != NULL) return false;
    const char *host_hdr = tailhttp_header(req, "Host");
    if (!host_hdr || !host_hdr[0]) return false;
    uint16_t bound_port = host->http ? tailhttp_port(host->http) : host->cfg.port;
    char expected_host[64];
    snprintf(expected_host, sizeof(expected_host), "127.0.0.1:%u", (unsigned)bound_port);
    return strcmp(host_hdr, expected_host) == 0;
}

static bool is_tailnet_ip(const char *ip) {
    if (!ip || !ip[0]) return false;
    struct in_addr v4;
    if (inet_pton(AF_INET, ip, &v4) == 1) {
        uint32_t addr = ntohl(v4.s_addr);
        return (addr & 0xFFC00000u) == 0x64400000u;
    }
    struct in6_addr v6;
    if (inet_pton(AF_INET6, ip, &v6) == 1) {
        return v6.s6_addr[0] == 0xfd && v6.s6_addr[1] == 0x7a &&
               v6.s6_addr[2] == 0x11 && v6.s6_addr[3] == 0x5c &&
               v6.s6_addr[4] == 0xa1 && v6.s6_addr[5] == 0xe0;
    }
    return false;
}

typedef struct {
    char buf[512];
    size_t len;
} tr_curl_buf_t;

static size_t tr_curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    tr_curl_buf_t *b = (tr_curl_buf_t *)userdata;
    size_t n = size * nmemb;
    if (!b || n == 0) return n;
    size_t avail = sizeof(b->buf) - 1 - b->len;
    size_t take = n < avail ? n : avail;
    if (take > 0) {
        memcpy(b->buf + b->len, ptr, take);
        b->len += take;
        b->buf[b->len] = '\0';
    }
    return n;
}

static bool check_peer_reverse_control(const char *peer_dns, uint16_t https_port, bool switch_direction) {
    if (!peer_dns || !peer_dns[0]) return false;
    void *h = dlopen("libcurl.so.4", RTLD_LAZY | RTLD_LOCAL);
    if (!h) return false;

    void *(*fn_init)(void) = NULL;
    int (*fn_setopt)(void *, int, ...) = NULL;
    int (*fn_perform)(void *) = NULL;
    int (*fn_getinfo)(void *, int, ...) = NULL;
    void (*fn_cleanup)(void *) = NULL;
    void *(*fn_slist_append)(void *, const char *) = NULL;
    void (*fn_slist_free)(void *) = NULL;

    void *s1 = dlsym(h, "curl_easy_init");
    void *s2 = dlsym(h, "curl_easy_setopt");
    void *s3 = dlsym(h, "curl_easy_perform");
    void *s4 = dlsym(h, "curl_easy_getinfo");
    void *s5 = dlsym(h, "curl_easy_cleanup");
    void *s6 = dlsym(h, "curl_slist_append");
    void *s7 = dlsym(h, "curl_slist_free_all");
    if (!s1 || !s2 || !s3 || !s4 || !s5 || !s6 || !s7) {
        dlclose(h);
        return false;
    }
    memcpy(&fn_init, &s1, sizeof(fn_init));
    memcpy(&fn_setopt, &s2, sizeof(fn_setopt));
    memcpy(&fn_perform, &s3, sizeof(fn_perform));
    memcpy(&fn_getinfo, &s4, sizeof(fn_getinfo));
    memcpy(&fn_cleanup, &s5, sizeof(fn_cleanup));
    memcpy(&fn_slist_append, &s6, sizeof(fn_slist_append));
    memcpy(&fn_slist_free, &s7, sizeof(fn_slist_free));

    void *easy = fn_init();
    if (!easy) {
        dlclose(h);
        return false;
    }

    char origin[320];
    char url[384];
    if (https_port == 443) {
        snprintf(origin, sizeof(origin), "https://%s", peer_dns);
    } else {
        snprintf(origin, sizeof(origin), "https://%s:%u", peer_dns, (unsigned)https_port);
    }
    snprintf(url, sizeof(url), "%s/api/control-state", origin);

    tr_curl_buf_t resp;
    memset(&resp, 0, sizeof(resp));
    void *hdrs = NULL;

    fn_setopt(easy, 10002 /* CURLOPT_URL */, url);
    fn_setopt(easy, 10004 /* CURLOPT_PROXY */, "");
    fn_setopt(easy, 99    /* CURLOPT_NOSIGNAL */, 1L);
    fn_setopt(easy, 155   /* CURLOPT_TIMEOUT_MS */, 3000L);
    fn_setopt(easy, 156   /* CURLOPT_CONNECTTIMEOUT_MS */, 2000L);
    fn_setopt(easy, 20011 /* CURLOPT_WRITEFUNCTION */, tr_curl_write_cb);
    fn_setopt(easy, 10001 /* CURLOPT_WRITEDATA */, &resp);

    if (switch_direction) {
        char origin_hdr[352];
        snprintf(origin_hdr, sizeof(origin_hdr), "Origin: %s", origin);
        hdrs = fn_slist_append(hdrs, origin_hdr);
        fn_setopt(easy, 47    /* CURLOPT_POST */, 1L);
        fn_setopt(easy, 60    /* CURLOPT_POSTFIELDSIZE */, 0L);
        fn_setopt(easy, 10023 /* CURLOPT_HTTPHEADER */, hdrs);
    }

    bool viewing = false;
    if (fn_perform(easy) == 0) {
        long code = 0;
        fn_getinfo(easy, 2097154 /* CURLINFO_RESPONSE_CODE */, &code);
        if (code == 200 && resp.len > 0) {
            tr_jv_t *root = tr_json_parse(resp.buf, resp.len);
            if (tr_jv_is_obj(root)) {
                viewing = tr_jv_bool(tr_jv_get(root, "viewing"), false);
            }
            tr_json_free(root);
        }
    }

    if (hdrs) fn_slist_free(hdrs);
    fn_cleanup(easy);
    dlclose(h);
    return viewing && !switch_direction;
}

static bool auth_is_rate_limited(tr_host_t *host, const char *ip) {
    uint64_t now = now_ms();
    bool limited = false;
    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_AUTH_TRACK; ++i) {
        if (host->auth_fails[i].ip[0] && strcmp(host->auth_fails[i].ip, ip) == 0) {
            if (now - host->auth_fails[i].window_start_ms > TR_AUTH_WINDOW_MS) {
                host->auth_fails[i].fails = 0;
            } else if (host->auth_fails[i].fails >= TR_AUTH_MAX_FAILS) {
                limited = true;
            }
            break;
        }
    }
    pthread_mutex_unlock(&host->mu);
    return limited;
}

static void auth_record_failure(tr_host_t *host, const char *ip) {
    uint64_t now = now_ms();
    pthread_mutex_lock(&host->mu);
    int slot = -1;
    for (int i = 0; i < TR_MAX_AUTH_TRACK; ++i) {
        if (host->auth_fails[i].ip[0] && strcmp(host->auth_fails[i].ip, ip) == 0) {
            slot = i;
            break;
        }
        if (!host->auth_fails[i].ip[0] && slot < 0) slot = i;
    }
    if (slot < 0) slot = 0;
    auth_fail_entry_t *e = &host->auth_fails[slot];
    if (strcmp(e->ip, ip) != 0 || now - e->window_start_ms > TR_AUTH_WINDOW_MS) {
        snprintf(e->ip, sizeof(e->ip), "%s", ip);
        e->fails = 1;
        e->window_start_ms = now;
    } else {
        e->fails++;
    }
    pthread_mutex_unlock(&host->mu);
}

static void auth_clear_failures(tr_host_t *host, const char *ip) {
    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_AUTH_TRACK; ++i) {
        if (host->auth_fails[i].ip[0] && strcmp(host->auth_fails[i].ip, ip) == 0) {
            host->auth_fails[i].ip[0] = '\0';
            host->auth_fails[i].fails = 0;
            break;
        }
    }
    pthread_mutex_unlock(&host->mu);
}

static bool is_direct_cookie_valid(tr_host_t *host, const tailhttp_req_t *req, uint64_t *auth_gen_out) {
    char cookie[128] = {0};
    if (!tailhttp_cookie(req, "tr_auth", cookie, sizeof(cookie))) return false;
    char token_copy[65] = {0};
    uint64_t gen = 0;
    pthread_mutex_lock(&host->mu);
    snprintf(token_copy, sizeof(token_copy), "%s", host->direct_token);
    gen = host->direct_auth_gen;
    pthread_mutex_unlock(&host->mu);
    if (!tailhttp_const_time_eq(cookie, token_copy)) return false;
    if (auth_gen_out) *auth_gen_out = gen;
    return true;
}

/* ============================================================================
 * JSON Serialization Helpers
 * ============================================================================ */

static void write_display_json(tr_jb_t *jb, const tr_display_t *d) {
    tr_jb_obj_begin(jb);
    tr_jb_kv_str(jb, "id", d->id);
    tr_jb_kv_str(jb, "name", d->name[0] ? d->name : d->id);
    float scale = (d->scale > 0.1f) ? d->scale : 1.0f;
    int32_t logical_w = (int32_t)lroundf((float)d->width / scale);
    int32_t logical_h = (int32_t)lroundf((float)d->height / scale);
    tr_jb_kv_int(jb, "width", logical_w > 0 ? logical_w : d->width);
    tr_jb_kv_int(jb, "height", logical_h > 0 ? logical_h : d->height);
    tr_jb_kv_int(jb, "pixelWidth", d->width);
    tr_jb_kv_int(jb, "pixelHeight", d->height);
    tr_jb_kv_int(jb, "refreshRate", d->refresh_hz > 0 ? d->refresh_hz : 60);
    tr_jb_kv_bool(jb, "primary", d->primary);
    tr_jb_kv_bool(jb, "isVirtual", d->headless);
    if (!d->headless) {
        tr_jb_kv_arr_begin(jb, "modes");
        tr_jb_arr_end(jb);
    }
    tr_jb_obj_end(jb);
}

static char *build_status_json(tr_host_t *host, const tailhttp_req_t *req, bool is_direct_req, size_t *out_len) {
    tr_display_t displays[TR_MAX_DISPLAYS];
    int disp_count = tr_capture_list_displays(displays, TR_MAX_DISPLAYS);
    if (disp_count < 0) disp_count = 0;

    bool local = is_local_request(host, req, is_direct_req);
    bool hevc = tr_encoder_supports_hevc();

    tr_jb_t jb;
    tr_jb_init(&jb, 2048);
    tr_jb_obj_begin(&jb);

    pthread_mutex_lock(&host->mu);
    tr_jb_kv_str(&jb, "name", host->hostname);
    tr_jb_kv_str(&jb, "platform", "linux");
    tr_jb_kv_str(&jb, "deviceType", host->device_type ? host->device_type : "desktop");
    tr_jb_kv_str(&jb, "language", "en");
    tr_jb_kv_str(&jb, "url", host->url);
    tr_jb_kv_bool(&jb, "screenRecording", disp_count > 0);
    tr_jb_kv_bool(&jb, "accessibility", true);

    tr_jb_kv_arr_begin(&jb, "codecs");
    if (hevc) tr_jb_str(&jb, "H265");
    tr_jb_str(&jb, "H264");
    tr_jb_arr_end(&jb);

    tr_jb_kv_bool(&jb, "sameDevice", local && !host->cfg.allow_local_offer);
    tr_jb_kv_bool(&jb, "localSettings", local);

    tr_jb_kv_arr_begin(&jb, "displays");
    for (int i = 0; i < disp_count; ++i) {
        write_display_json(&jb, &displays[i]);
    }
    tr_jb_arr_end(&jb);

    uint64_t active_count = 0;
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i]) active_count++;
    }
    tr_jb_kv_uint(&jb, "connections", active_count);
    tr_jb_kv_str(&jb, "networkError", host->ts.error);
    tr_jb_kv_bool(&jb, "launchAtLogin", false);
    tr_jb_kv_bool(&jb, "remoteUnlock", false);
    tr_jb_kv_bool(&jb, "displayModes", true);
    tr_jb_kv_bool(&jb, "virtualDisplays", true);
    tr_jb_kv_bool(&jb, "virtualDisplayDriverInstalled", true);

    tr_jb_kv_arr_begin(&jb, "sessions");
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        tr_session_t *s = host->sessions[i];
        if (!s) continue;
        tailrtc_stats_t rstats;
        memset(&rstats, 0, sizeof(rstats));
        if (s->rtc) tailrtc_get_stats(s->rtc, &rstats);

        tr_jb_obj_begin(&jb);
        tr_jb_kv_str(&jb, "id", s->id);
        if (s->owner[0]) tr_jb_kv_str(&jb, "clientIp", s->owner);
        tr_jb_kv_bool(&jb, "direct", s->direct);
        tr_jb_kv_str(&jb, "connectionState", rstats.connected ? "connected" : "connecting");
        tr_jb_kv_str(&jb, "iceState", rstats.ice_connected ? "connected" : "checking");
        tr_jb_kv_uint(&jb, "width", s->frame_width);
        tr_jb_kv_uint(&jb, "height", s->frame_height);
        tr_jb_kv_int(&jb, "fps", s->fps);
        tr_jb_kv_uint(&jb, "framesEncoded", atomic_load(&s->frames_encoded));
        tr_jb_kv_str(&jb, "displayId", s->display_id);
        {
            char actual_disp[64] = {0};
            if (s->cap) {
                tr_capture_actual_display_id(s->cap, actual_disp, sizeof(actual_disp));
            }
            if (actual_disp[0]) {
                tr_jb_kv_str(&jb, "actualDisplay", actual_disp);
            }
        }
        if (s->backend[0]) tr_jb_kv_str(&jb, "encoder", s->backend);
        tr_jb_kv_str(&jb, "capture", atomic_load(&s->capture_dmabuf) ? "dmabuf" : "shm");
        if (!s->direct) {
            char npath[96] = {0};
            if (tr_tailscale_peer_network_path(&host->ts, s->owner, npath, sizeof(npath))) {
                tr_jb_kv_str(&jb, "networkPath", npath);
            }
        }
        tr_jb_obj_end(&jb);
    }
    tr_jb_arr_end(&jb);

    if (host->last_session_error[0]) {
        tr_jb_kv_str(&jb, "lastSessionError", host->last_session_error);
    }

    tr_jb_kv_obj_begin(&jb, "update");
    tr_jb_kv_str(&jb, "current", TAILREMOTE_VERSION);
    tr_jb_kv_str(&jb, "state", "idle");
    tr_jb_obj_end(&jb);

    if (local && !host->cfg.direct_mode) {
        bool dn_enabled = (host->direct_http != NULL);
        uint16_t dn_port = dn_enabled ? host->direct_port : 7444;
        tr_jb_kv_obj_begin(&jb, "direct");
        tr_jb_kv_bool(&jb, "enabled", dn_enabled);
        tr_jb_kv_uint(&jb, "port", dn_port);
        tr_jb_kv_str(&jb, "token", host->direct_token);
        tr_jb_obj_end(&jb);
    } else if (local && host->cfg.direct_mode) {
        tr_jb_kv_obj_begin(&jb, "direct");
        tr_jb_kv_bool(&jb, "enabled", true);
        tr_jb_kv_uint(&jb, "port", host->http ? tailhttp_port(host->http) : host->cfg.port);
        tr_jb_kv_str(&jb, "token", host->direct_token);
        tr_jb_obj_end(&jb);
    }

    if (host->omarchy.detected) {
        tr_jb_kv_obj_begin(&jb, "omarchy");
        tr_jb_kv_str(&jb, "theme", host->omarchy.theme_name);
        if (host->omarchy.bg[0]) tr_jb_kv_str(&jb, "bg", host->omarchy.bg);
        if (host->omarchy.fg[0]) tr_jb_kv_str(&jb, "fg", host->omarchy.fg);
        if (host->omarchy.accent[0]) tr_jb_kv_str(&jb, "accent", host->omarchy.accent);
        if (host->omarchy.surface[0]) tr_jb_kv_str(&jb, "surface", host->omarchy.surface);
        tr_jb_obj_end(&jb);
    }
    pthread_mutex_unlock(&host->mu);

    tr_lan_iface_t lans[16];
    size_t lan_n = tr_wol_active_lan_interfaces(lans, 16);
    tr_jb_kv_arr_begin(&jb, "lan");
    for (size_t i = 0; i < lan_n; ++i) {
        tr_jb_obj_begin(&jb);
        tr_jb_kv_str(&jb, "mac", lans[i].mac);
        tr_jb_kv_str(&jb, "ip", lans[i].ip);
        tr_jb_kv_str(&jb, "broadcast", lans[i].broadcast);
        tr_jb_kv_str(&jb, "subnet", lans[i].subnet);
        tr_jb_obj_end(&jb);
    }
    tr_jb_arr_end(&jb);

    tr_jb_obj_end(&jb);
    return tr_jb_take(&jb, out_len);
}

/* ============================================================================
 * Route Handlers
 * ============================================================================ */

static void handle_index_html(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req,
                              bool is_direct_req, bool inline_status, const char *extra_headers) {
    char idx_path[PATH_MAX];
    snprintf(idx_path, sizeof(idx_path), "%s/index.html", host->web_dir);
    if (!inline_status || strcmp(req->method, "GET") != 0) {
        if (tailhttp_send_file(conn, idx_path, "text/html; charset=utf-8",
                              extra_headers ? extra_headers : "Cache-Control: no-store\r\n") != 0) {
            tailhttp_send_error(conn, 404, "Web UI index.html not found", NULL, false);
        }
        return;
    }

    int fd = open(idx_path, O_RDONLY);
    if (fd < 0) {
        tailhttp_send_error(conn, 404, "Web UI index.html not found", NULL, false);
        return;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 512 * 1024) {
        close(fd);
        tailhttp_send_error(conn, 404, "Web UI index.html not found", NULL, false);
        return;
    }
    char *html = (char *)malloc((size_t)st.st_size + 1);
    if (!html) {
        close(fd);
        tailhttp_send_error(conn, 500, "Out of memory", NULL, false);
        return;
    }
    ssize_t r = read(fd, html, (size_t)st.st_size);
    close(fd);
    if (r != st.st_size) {
        free(html);
        tailhttp_send_error(conn, 500, "Failed to read index.html", NULL, false);
        return;
    }
    html[r] = '\0';

    char *script_pos = strstr(html, "<script");
    if (!script_pos) {
        tailhttp_send_bytes(conn, 200, "text/html; charset=utf-8", html, (size_t)r,
                           extra_headers ? extra_headers : "Cache-Control: no-store\r\n");
        free(html);
        return;
    }

    size_t status_len = 0;
    char *status_json = build_status_json(host, req, is_direct_req, &status_len);
    size_t safe_len = 0;
    char *safe_json = status_json ? tr_json_escape_inline_script(status_json, status_len, &safe_len) : NULL;
    free(status_json);

    if (!safe_json) {
        tailhttp_send_bytes(conn, 200, "text/html; charset=utf-8", html, (size_t)r,
                           extra_headers ? extra_headers : "Cache-Control: no-store\r\n");
        free(html);
        return;
    }

    const char *prefix = "<script>window.__trInitialStatus=";
    const char *suffix = ";</script>";
    size_t head_len = (size_t)(script_pos - html);
    size_t tail_len = (size_t)r - head_len;
    size_t total = head_len + strlen(prefix) + safe_len + strlen(suffix) + tail_len;
    char *out = (char *)malloc(total + 1);
    if (out) {
        char *w = out;
        memcpy(w, html, head_len); w += head_len;
        memcpy(w, prefix, strlen(prefix)); w += strlen(prefix);
        memcpy(w, safe_json, safe_len); w += safe_len;
        memcpy(w, suffix, strlen(suffix)); w += strlen(suffix);
        memcpy(w, script_pos, tail_len); w += tail_len;
        *w = '\0';
        tailhttp_send_bytes(conn, 200, "text/html; charset=utf-8", out, total,
                           extra_headers ? extra_headers : "Cache-Control: no-store\r\n");
        free(out);
    } else {
        tailhttp_send_bytes(conn, 200, "text/html; charset=utf-8", html, (size_t)r,
                           extra_headers ? extra_headers : "Cache-Control: no-store\r\n");
    }
    free(safe_json);
    free(html);
}

static bool parse_valid_fps(const tr_jv_t *v, int *out) {
    if (!tr_jv_is_int(v)) return false;
    int64_t f = tr_jv_i64(v, 0);
    if (f == 30 || f == 60 || f == 90 || f == 120) {
        *out = (int)f;
        return true;
    }
    return false;
}

static bool parse_bitrate_limit(const tr_jv_t *obj, uint32_t *out) {
    const tr_jv_t *v = tr_jv_get(obj, "maxBitrateMbps");
    if (!v || v->type == TR_JV_NULL) {
        *out = 50000000u;
        return true;
    }
    if (!tr_jv_is_num(v)) return false;
    double mbps = tr_jv_num(v, 50.0);
    if (mbps < 1.0) mbps = 1.0;
    if (mbps > 50.0) mbps = 50.0;
    *out = (uint32_t)(mbps * 1000000.0);
    return true;
}

static bool is_desktop_peer_os(const char *os) {
    if (!os || !os[0]) return false;
    return strcasecmp(os, "macos") == 0 ||
           strcasecmp(os, "windows") == 0 ||
           strcasecmp(os, "linux") == 0;
}

static void handle_offer(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req,
                         bool is_direct_req, uint64_t offer_direct_gen) {
    if (!is_direct_req && !host->cfg.allow_local_offer && is_local_request(host, req, is_direct_req)) {
        tailhttp_send_error(conn, 403, "Open TailRemote from another tailnet device", NULL, false);
        return;
    }
    tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
    if (!tr_jv_is_obj(body)) {
        tr_json_free(body);
        tailhttp_send_error(conn, 400, "Invalid JSON body", NULL, false);
        return;
    }

    const char *offer_sdp = tr_jv_str(tr_jv_get(body, "sdp"), NULL);
    const char *display_id = tr_jv_str(tr_jv_get(body, "displayID"), NULL);
    if (!offer_sdp || !offer_sdp[0] || !display_id || !display_id[0]) {
        tr_json_free(body);
        tailhttp_send_error(conn, 400, "Missing sdp or displayID", NULL, false);
        return;
    }

    int fps = 60;
    uint32_t max_bps = 50000000u;
    const tr_jv_t *fps_v = tr_jv_get(body, "fps");
    if (fps_v && !parse_valid_fps(fps_v, &fps)) {
        tr_json_free(body);
        tailhttp_send_error(conn, 400, "Unsupported frame rate", NULL, false);
        return;
    }
    if (!parse_bitrate_limit(body, &max_bps)) {
        tr_json_free(body);
        tailhttp_send_error(conn, 400, "Invalid maxBitrateMbps", NULL, false);
        return;
    }
    bool want_audio = tr_jv_bool(tr_jv_get(body, "audio"), false);
    bool show_cursor = tr_jv_bool(tr_jv_get(body, "showCursor"), false);
    bool switch_direction = tr_jv_bool(tr_jv_get(body, "switchDirection"), false);
    const char *codec_req = tr_jv_str(tr_jv_get(body, "codec"), "");
    const char *pref_codec = tr_jv_str(tr_jv_get(body, "preferredCodec"), "");

    char owner[64];
    get_caller_ip(host, req, is_direct_req, owner, sizeof(owner));

    /* Check capacity and reserve pending offer before reverse-control probe and display enumeration */
    reap_stale_sessions(host);

    bool has_slot = false;
    bool is_stopping = false;
    bool direct_revoked = false;
    uint64_t offer_id = 0;
    pthread_mutex_lock(&host->vdisp_mu);
    pthread_mutex_lock(&host->mu);
    is_stopping = host->stopping;
    if (is_direct_req &&
        ((!host->cfg.direct_mode && !host->direct_http) ||
         host->direct_auth_gen != offer_direct_gen)) {
        direct_revoked = true;
    }
    if (!is_stopping && !direct_revoked) {
        int sess_slot = -1;
        int pend_slot = -1;
        for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
            if (!host->sessions[i] && sess_slot < 0) sess_slot = i;
            if (!host->pending_offers_list[i].active && pend_slot < 0) pend_slot = i;
        }
        if (sess_slot >= 0 && pend_slot >= 0) {
            has_slot = true;
            offer_id = ++host->next_pending_offer_id;
            host->pending_offers_list[pend_slot].active = true;
            host->pending_offers_list[pend_slot].id = offer_id;
            snprintf(host->pending_offers_list[pend_slot].owner,
                     sizeof(host->pending_offers_list[pend_slot].owner), "%s", owner);
            host->pending_offers_list[pend_slot].invalidated = false;
            host->pending_offers++;
            host->idle_since_ms = 0;
        }
    }
    pthread_mutex_unlock(&host->mu);
    pthread_mutex_unlock(&host->vdisp_mu);

    if (is_stopping || direct_revoked || !has_slot) {
        tr_json_free(body);
        if (direct_revoked) {
            tailhttp_send_error(conn, 401, "Direct Network token revoked", NULL, false);
        } else {
            tailhttp_send_error(conn, is_stopping ? 503 : 429,
                                is_stopping ? "Host shutting down" : "Host session limit reached",
                                NULL, false);
        }
        return;
    }

    if (!is_direct_req && !host->cfg.direct_mode) {
        char peer_dns[256] = {0};
        uint16_t https_port = host->cfg.https_port;
        pthread_mutex_lock(&host->mu);
        bool is_self = (host->ts.ipv4[0] && strcmp(host->ts.ipv4, owner) == 0) ||
                       (host->ts.ipv6[0] && strcmp(host->ts.ipv6, owner) == 0);
        if (!is_self && host->ts.running) {
            for (size_t i = 0; i < host->ts.peer_count; ++i) {
                const tr_ts_peer_t *p = &host->ts.peers[i];
                bool ip_match = (p->ipv4[0] && strcmp(p->ipv4, owner) == 0) ||
                                (p->ipv6[0] && strcmp(p->ipv6, owner) == 0);
                if (ip_match && p->dns[0] && is_desktop_peer_os(p->os)) {
                    snprintf(peer_dns, sizeof(peer_dns), "%s", p->dns);
                    break;
                }
            }
        }
        pthread_mutex_unlock(&host->mu);
        if (peer_dns[0] && check_peer_reverse_control(peer_dns, https_port, switch_direction)) {
            release_pending_offer(host, offer_id);
            tr_json_free(body);
            tailhttp_send_error(conn, 409, "The other desktop is controlling this one.",
                                "reverse-control", false);
            return;
        }
    }

    /* Verify display exists */
    tr_display_t displays[TR_MAX_DISPLAYS];
    int dcount = tr_capture_list_displays(displays, TR_MAX_DISPLAYS);
    bool disp_found = false;
    for (int i = 0; i < dcount; ++i) {
        if (strcmp(displays[i].id, display_id) == 0) {
            disp_found = true;
            break;
        }
    }
    if (!disp_found) {
        release_pending_offer(host, offer_id);
        tr_json_free(body);
        tailhttp_send_error(conn, 404, "Display unavailable", NULL, false);
        return;
    }

    /* Collect host IPs for ICE answer */
    char ip_storage[8][64];
    const char *host_ips[8];
    size_t ip_count = 0;
    char ts_ipv4[64] = {0};
    if (!is_direct_req) {
        pthread_mutex_lock(&host->mu);
        snprintf(ts_ipv4, sizeof(ts_ipv4), "%s", host->ts.ipv4);
        pthread_mutex_unlock(&host->mu);
    }
    if (!is_direct_req && ts_ipv4[0]) {
        snprintf(ip_storage[ip_count], 64, "%s", ts_ipv4);
        host_ips[ip_count] = ip_storage[ip_count];
        ip_count++;
    } else {
        size_t n = tr_tailscale_local_ipv4s(ip_storage, 7);
        for (size_t i = 0; i < n; ++i) {
            host_ips[ip_count] = ip_storage[i];
            ip_count++;
        }
        if (ip_count == 0) {
            snprintf(ip_storage[0], 64, "127.0.0.1");
            host_ips[0] = ip_storage[0];
            ip_count = 1;
        }
    }

    tr_session_t *s = (tr_session_t *)calloc(1, sizeof(*s));
    if (!s) {
        release_pending_offer(host, offer_id);
        tr_json_free(body);
        tailhttp_send_error(conn, 500, "Out of memory", NULL, false);
        return;
    }
    s->in_use = true;
    generate_random_hex(s->id, 16);
    snprintf(s->owner, sizeof(s->owner), "%s", owner);
    snprintf(s->display_id, sizeof(s->display_id), "%s", display_id);
    snprintf(s->host_ip, sizeof(s->host_ip), "%s", host_ips[0]);
    s->direct = is_direct_req;
    s->fps = fps;
    s->max_bitrate_bps = max_bps;
    s->target_bitrate_bps = max_bps > 12000000u ? 12000000u : max_bps;
    s->show_cursor = show_cursor;
    s->audio_enabled = want_audio;
    s->host = host;
    s->created_ms = now_ms();
    pthread_mutex_init(&s->media_mu, NULL);
    atomic_init(&s->force_idr, true);
    atomic_init(&s->connected, false);
    atomic_init(&s->pacer_active, false);
    atomic_init(&s->tearing_down, false);
    atomic_init(&s->frames_encoded, 0);
    atomic_init(&s->disconnected_ms, 0);
    s->input = tr_input_create_for_display(s->display_id);

    tailrtc_config_t rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.user_data = s;
    rcfg.on_connected = on_rtc_connected;
    rcfg.on_disconnected = on_rtc_disconnected;
    rcfg.on_request_keyframe = on_rtc_request_keyframe;
    rcfg.on_target_bitrate = on_rtc_target_bitrate;
    rcfg.on_datachannel_open = on_rtc_datachannel_open;
    rcfg.on_datachannel_message = on_rtc_datachannel_message;
    rcfg.max_bitrate_bps = max_bps;
    rcfg.min_bitrate_bps = 300000u;
    rcfg.mtu = 1200;
    rcfg.tailscale_only = (!is_direct_req && !host->cfg.allow_local_offer) ? 1 : 0;

    s->rtc = tailrtc_create(&rcfg);
    if (!s->rtc) {
        teardown_session_resources(s);
        release_pending_offer(host, offer_id);
        tr_json_free(body);
        tailhttp_send_error(conn, 500, "TailRTC initialization failed", NULL, false);
        return;
    }

    const char *want_codec = codec_req[0] ? codec_req : (pref_codec[0] ? pref_codec : "H264");
    if ((strcasecmp(want_codec, "H265") == 0 || strcasecmp(want_codec, "HEVC") == 0) &&
        tr_encoder_supports_hevc()) {
        tailrtc_set_preferred_codec(s->rtc, "H265");
    } else {
        tailrtc_set_preferred_codec(s->rtc, "H264");
    }

    char answer_sdp[16384];
    int rc = tailrtc_handle_offer(s->rtc, offer_sdp, host_ips, ip_count,
                                  answer_sdp, sizeof(answer_sdp));
    tr_json_free(body);

    if (rc != 0) {
        pthread_mutex_lock(&host->mu);
        snprintf(host->last_session_error, sizeof(host->last_session_error),
                 "tailrtc_handle_offer failed (%d)", rc);
        pthread_mutex_unlock(&host->mu);
        teardown_session_resources(s);
        release_pending_offer(host, offer_id);
        tailhttp_send_error(conn, 400, "SDP offer negotiation failed", NULL, false);
        return;
    }

    tailrtc_stats_t rstats;
    tailrtc_get_stats(s->rtc, &rstats);
    s->codec = (rstats.negotiated_codec == TAILRTC_CODEC_H265) ? TR_CODEC_HEVC : TR_CODEC_H264;

    tr_capture_t *new_cap = tr_capture_create(s->display_id, s->fps, on_capture_frame, on_capture_cursor, s);
    if (new_cap) tr_capture_set_show_cursor(new_cap, s->show_cursor);
    /* DMA-BUF frames are only importable by VA-API on the rendering GPU;
     * NVENC on a discrete GPU cannot import the compositor's buffers.
     * Encode-failure downgrade remains as a backstop if encoder creation
     * falls back to a different backend than preferred. */
    if (new_cap && strcmp(tr_encoder_preferred_backend(), "vaapi") != 0) {
        tr_capture_disable_dmabuf(new_cap);
    }
    if (!new_cap || tr_capture_start(new_cap) != 0) {
        if (new_cap) tr_capture_destroy(new_cap);
        pthread_mutex_lock(&host->mu);
        snprintf(host->last_session_error, sizeof(host->last_session_error),
                 "Wayland capture failed to start");
        pthread_mutex_unlock(&host->mu);
        teardown_session_resources(s);
        release_pending_offer(host, offer_id);
        tailhttp_send_error(conn, 500, "Screen capture failed to start", NULL, false);
        return;
    }
    pthread_mutex_lock(&s->media_mu);
    s->cap = new_cap;
    if (atomic_load(&s->connected)) {
        tr_capture_request_settle(new_cap);
    }
    pthread_mutex_unlock(&s->media_mu);

    if (want_audio && rstats.audio_enabled) {
        s->audio = tr_audio_create(on_audio_packet, s);
        if (s->audio) tr_audio_start(s->audio);
    }

    char sid_copy[40];
    snprintf(sid_copy, sizeof(sid_copy), "%s", s->id);

    bool published = false;
    bool stopping_now = false;
    bool offer_invalidated = false;
    direct_revoked = false;
    bool need_wake = false;
    pthread_mutex_lock(&host->mu);
    stopping_now = host->stopping;
    offer_invalidated = release_pending_offer_locked(host, offer_id);
    if (is_direct_req &&
        ((!host->cfg.direct_mode && !host->direct_http) ||
         host->direct_auth_gen != offer_direct_gen)) {
        direct_revoked = true;
    }
    if (!stopping_now && !direct_revoked && !offer_invalidated) {
        for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
            if (!host->sessions[i]) {
                s->created_ms = now_ms();
                host->sessions[i] = s;
                host->idle_since_ms = 0;
                if (host->headless_name[0] && strcmp(s->display_id, host->headless_name) == 0) {
                    host->vdisp_lease_until_ms = 0;
                }
                published = true;
                refresh_idle_inhibit_locked(host);
                break;
            }
        }
    }
    if (!published) {
        need_wake = update_idle_state_locked(host);
    }
    pthread_mutex_unlock(&host->mu);
    if (need_wake) wake_reaper(host);

    if (!published) {
        teardown_session_resources(s);
        if (direct_revoked) {
            tailhttp_send_error(conn, 401, "Direct Network token revoked", NULL, false);
        } else if (offer_invalidated) {
            tailhttp_send_error(conn, 409, "The other desktop is controlling this one.",
                                "reverse-control", false);
        } else {
            tailhttp_send_error(conn, stopping_now ? 503 : 429,
                                stopping_now ? "Host shutting down" : "Host session limit reached",
                                NULL, false);
        }
        return;
    }

    tr_jb_t jb;
    tr_jb_init(&jb, strlen(answer_sdp) + 128);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_str(&jb, "sessionID", sid_copy);
    tr_jb_kv_str(&jb, "sdp", answer_sdp);
    tr_jb_obj_end(&jb);
    size_t jlen = 0;
    char *json = tr_jb_take(&jb, &jlen);
    tailhttp_send_json(conn, 200, json, jlen, NULL);
    free(json);
}

static tr_session_t *find_session_locked(tr_host_t *host, const char *sid, const char *owner) {
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        tr_session_t *s = host->sessions[i];
        if (s && strcmp(s->id, sid) == 0 && strcmp(s->owner, owner) == 0) {
            return s;
        }
    }
    return NULL;
}

static void handle_session_routes(tr_host_t *host, tailhttp_conn_t *conn,
                                  const tailhttp_req_t *req, bool is_direct_req) {
    /* Path: /api/sessions/<id>[/stats|/audio|/stream|/display] */
    const char *rest = req->path + strlen("/api/sessions/");
    const char *slash = strchr(rest, '/');
    char sid[64];
    const char *sub = "";
    if (slash) {
        size_t slen = (size_t)(slash - rest);
        if (slen == 0 || slen >= sizeof(sid)) {
            tailhttp_send_error(conn, 404, "Session closed", NULL, false);
            return;
        }
        memcpy(sid, rest, slen);
        sid[slen] = '\0';
        sub = slash;
    } else {
        snprintf(sid, sizeof(sid), "%s", rest);
    }

    char owner[64];
    get_caller_ip(host, req, is_direct_req, owner, sizeof(owner));

    if (strcmp(req->method, "DELETE") == 0 && sub[0] == '\0') {
        bool need_wake = false;
        pthread_mutex_lock(&host->mu);
        tr_session_t *s = find_session_locked(host, sid, owner);
        if (!s) {
            pthread_mutex_unlock(&host->mu);
            tailhttp_send_error(conn, 404, "Session closed", NULL, false);
            return;
        }
        detach_session_locked(host, s);
        refresh_idle_inhibit_locked(host);
        need_wake = update_idle_state_locked(host);
        pthread_mutex_unlock(&host->mu);
        teardown_session_resources(s);
        if (need_wake) wake_reaper(host);
        tailhttp_send_json(conn, 200, "{}", 2, NULL);
        return;
    }

    if (strcmp(req->method, "GET") == 0 && strcmp(sub, "/stats") == 0) {
        pthread_mutex_lock(&host->mu);
        tr_session_t *s = find_session_locked(host, sid, owner);
        if (!s) {
            pthread_mutex_unlock(&host->mu);
            tailhttp_send_error(conn, 404, "Session closed", NULL, false);
            return;
        }
        tailrtc_stats_t rstats;
        memset(&rstats, 0, sizeof(rstats));
        if (s->rtc) tailrtc_get_stats(s->rtc, &rstats);
        char npath[96] = {0};
        if (!s->direct) {
            tr_tailscale_peer_network_path(&host->ts, s->owner, npath, sizeof(npath));
        }

        tr_jb_t jb;
        tr_jb_init(&jb, 512);
        tr_jb_obj_begin(&jb);
        tr_jb_kv_str(&jb, "encoderImplementation", s->backend[0] ? s->backend : "vaapi");
        tr_jb_kv_bool(&jb, "powerEfficientEncoder", true);
        tr_jb_kv_uint(&jb, "framesEncoded", atomic_load(&s->frames_encoded));
        tr_jb_kv_uint(&jb, "frameWidth", s->frame_width);
        tr_jb_kv_uint(&jb, "frameHeight", s->frame_height);
        tr_jb_kv_uint(&jb, "targetBitrate",
                      rstats.target_bitrate_bps ? rstats.target_bitrate_bps : s->target_bitrate_bps);
        tr_jb_kv_uint(&jb, "maxBitrate", s->max_bitrate_bps);
        tr_jb_kv_int(&jb, "captureFps", s->fps);
        tr_jb_kv_str(&jb, "requestedDisplay", s->display_id);
        {
            char actual_disp[64] = {0};
            if (s->cap) {
                tr_capture_actual_display_id(s->cap, actual_disp, sizeof(actual_disp));
            }
            if (actual_disp[0]) {
                tr_jb_kv_str(&jb, "actualDisplay", actual_disp);
            }
        }
        tr_jb_kv_double(&jb, "totalEncodeTime", s->total_encode_sec);
        tr_jb_kv_str(&jb, "error", s->last_error);
        if (npath[0]) tr_jb_kv_str(&jb, "networkPath", npath);
        tr_jb_obj_end(&jb);
        pthread_mutex_unlock(&host->mu);

        size_t jlen = 0;
        char *json = tr_jb_take(&jb, &jlen);
        tailhttp_send_json(conn, 200, json, jlen, NULL);
        free(json);
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(sub, "/audio") == 0) {
        tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
        const char *offer_sdp = tr_jv_str(tr_jv_get(body, "sdp"), NULL);
        if (!offer_sdp || !offer_sdp[0]) {
            tr_json_free(body);
            tailhttp_send_error(conn, 400, "Missing sdp", NULL, false);
            return;
        }
        pthread_mutex_lock(&host->mu);
        tr_session_t *s = find_session_locked(host, sid, owner);
        if (!s || !s->rtc) {
            pthread_mutex_unlock(&host->mu);
            tr_json_free(body);
            tailhttp_send_error(conn, 404, "Session closed", NULL, false);
            return;
        }
        const char *ips[1] = { s->host_ip };
        char answer_sdp[16384];
        int rc = tailrtc_renegotiate_offer(s->rtc, offer_sdp, ips, 1, answer_sdp, sizeof(answer_sdp));
        if (rc == 0 && !s->audio) {
            s->audio = tr_audio_create(on_audio_packet, s);
            if (s->audio) tr_audio_start(s->audio);
            s->audio_enabled = true;
        }
        pthread_mutex_unlock(&host->mu);
        tr_json_free(body);

        if (rc != 0) {
            tailhttp_send_error(conn, 400, "Audio renegotiation failed", NULL, false);
            return;
        }
        tr_jb_t jb;
        tr_jb_init(&jb, strlen(answer_sdp) + 64);
        tr_jb_obj_begin(&jb);
        tr_jb_kv_str(&jb, "sdp", answer_sdp);
        tr_jb_obj_end(&jb);
        size_t jlen = 0;
        char *json = tr_jb_take(&jb, &jlen);
        tailhttp_send_json(conn, 200, json, jlen, NULL);
        free(json);
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(sub, "/stream") == 0) {
        tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
        if (!tr_jv_is_obj(body)) {
            tr_json_free(body);
            tailhttp_send_error(conn, 400, "Invalid JSON body", NULL, false);
            return;
        }
        pthread_mutex_lock(&host->mu);
        tr_session_t *s = find_session_locked(host, sid, owner);
        if (!s) {
            pthread_mutex_unlock(&host->mu);
            tr_json_free(body);
            tailhttp_send_error(conn, 404, "Session closed", NULL, false);
            return;
        }
        int new_fps = s->fps;
        const tr_jv_t *fv = tr_jv_get(body, "fps");
        if (fv && parse_valid_fps(fv, &new_fps)) s->fps = new_fps;
        if (tr_jv_bool(tr_jv_get(body, "updateBitrate"), false)) {
            uint32_t cap = s->max_bitrate_bps;
            if (parse_bitrate_limit(body, &cap)) {
                s->max_bitrate_bps = cap;
                if (s->rtc) tailrtc_set_bitrate_limits(s->rtc, 300000u, cap);
                pthread_mutex_lock(&s->media_mu);
                if (s->enc) tr_encoder_set_bitrate(s->enc, cap);
                pthread_mutex_unlock(&s->media_mu);
            }
        }
        const tr_jv_t *sc = tr_jv_get(body, "showCursor");
        if (tr_jv_is_bool(sc)) {
            s->show_cursor = tr_jv_bool(sc, s->show_cursor);
            pthread_mutex_lock(&s->media_mu);
            if (s->cap) tr_capture_set_show_cursor(s->cap, s->show_cursor);
            pthread_mutex_unlock(&s->media_mu);
        }
        pthread_mutex_unlock(&host->mu);
        tr_json_free(body);
        tailhttp_send_json(conn, 200, "{}", 2, NULL);
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(sub, "/display") == 0) {
        tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
        if (!tr_jv_is_obj(body)) {
            tr_json_free(body);
            tailhttp_send_error(conn, 400, "Invalid JSON body", NULL, false);
            return;
        }
        const char *disp_id = tr_jv_str(tr_jv_get(body, "displayId"),
                                        tr_jv_str(tr_jv_get(body, "displayID"), ""));
        if (!disp_id[0]) {
            tr_json_free(body);
            tailhttp_send_error(conn, 400, "Missing displayId", NULL, false);
            return;
        }
        pthread_mutex_lock(&host->mu);
        tr_session_t *s = find_session_locked(host, sid, owner);
        if (!s) {
            pthread_mutex_unlock(&host->mu);
            tr_json_free(body);
            tailhttp_send_error(conn, 404, "Session closed", NULL, false);
            return;
        }
        int new_fps = s->fps;
        const tr_jv_t *fv = tr_jv_get(body, "fps");
        if (fv && parse_valid_fps(fv, &new_fps)) s->fps = new_fps;
        pthread_mutex_lock(&s->media_mu);
        tr_capture_t *old_cap = s->cap;
        s->cap = NULL;
        pthread_mutex_unlock(&s->media_mu);
        if (old_cap) {
            tr_capture_stop(old_cap);
            tr_capture_destroy(old_cap);
        }
        snprintf(s->display_id, sizeof(s->display_id), "%s", disp_id);
        if (s->input) {
            tr_input_set_output(s->input, s->display_id);
        }
        tr_capture_t *new_cap = tr_capture_create(s->display_id, s->fps, on_capture_frame, on_capture_cursor, s);
        if (new_cap) tr_capture_set_show_cursor(new_cap, s->show_cursor);
        if (new_cap && strcmp(tr_encoder_preferred_backend(), "vaapi") != 0) {
            tr_capture_disable_dmabuf(new_cap);
        }
        int crc = new_cap ? tr_capture_start(new_cap) : -1;
        if (crc == 0) {
            pthread_mutex_lock(&s->media_mu);
            s->cap = new_cap;
            pthread_mutex_unlock(&s->media_mu);
        } else if (new_cap) {
            tr_capture_destroy(new_cap);
        }
        atomic_store(&s->force_idr, true);
        pthread_mutex_unlock(&host->mu);
        tr_json_free(body);
        if (crc != 0) {
            tailhttp_send_error(conn, 500, "Could not switch display", NULL, false);
            return;
        }
        tailhttp_send_json(conn, 200, "{}", 2, NULL);
        return;
    }

    tailhttp_send_error(conn, 404, "Not found", NULL, false);
}

static void handle_drop_target(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    double nx = 0.0, ny = 0.0;
    char disp[64] = {0};
    bool ok = false;

    if (strcmp(req->method, "GET") == 0) {
        char sx[64] = {0}, sy[64] = {0};
        if (tailhttp_query_param(req, "x", sx, sizeof(sx)) &&
            tailhttp_query_param(req, "y", sy, sizeof(sy))) {
            char *ex = NULL, *ey = NULL;
            nx = strtod(sx, &ex);
            ny = strtod(sy, &ey);
            if (ex && ex != sx && *ex == '\0' && ey && ey != sy && *ey == '\0' &&
                isfinite(nx) && isfinite(ny)) {
                ok = true;
            }
        }
        tailhttp_query_param(req, "display", disp, sizeof(disp));
    } else if (strcmp(req->method, "POST") == 0) {
        tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
        const tr_jv_t *jx = tr_jv_get(body, "x");
        const tr_jv_t *jy = tr_jv_get(body, "y");
        if (tr_jv_is_num(jx) && tr_jv_is_num(jy)) {
            nx = tr_jv_num(jx, 0.0);
            ny = tr_jv_num(jy, 0.0);
            if (isfinite(nx) && isfinite(ny)) ok = true;
        }
        snprintf(disp, sizeof(disp), "%s", tr_jv_str(tr_jv_get(body, "display"), ""));
        tr_json_free(body);
    }

    if (!ok) {
        tailhttp_send_error(conn, 400, "Supply finite x and y coordinates.", NULL, false);
        return;
    }

    tr_drop_target_t probed;
    memset(&probed, 0, sizeof(probed));
    if (tr_drop_target_probe(nx, ny, disp[0] ? disp : NULL, &probed) != 0) {
        probed.kind = TR_DROP_KIND_DEFAULT;
        snprintf(probed.label, sizeof(probed.label), "Downloads");
    }

    const char *kind_str = "downloads";
    if (probed.kind == TR_DROP_KIND_FOLDER && probed.path[0]) {
        if (tr_transfer_register_probed_folder(host->transfer, probed.path)) {
            kind_str = "folder";
        } else {
            probed.path[0] = '\0';
        }
    } else if (probed.kind == TR_DROP_KIND_APP) {
        kind_str = "app";
    }

    tr_jb_t jb;
    tr_jb_init(&jb, 512);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_str(&jb, "kind", kind_str);
    tr_jb_kv_str(&jb, "label", probed.label[0] ? probed.label : "Downloads");
    tr_jb_kv_str(&jb, "pasteShortcut", "Ctrl+V");
    if (strcmp(kind_str, "folder") == 0 && probed.path[0]) {
        tr_jb_kv_str(&jb, "path", probed.path);
    } else if (strcmp(kind_str, "app") == 0 && probed.track_window && probed.window_id[0]) {
        tr_jb_kv_bool(&jb, "trackWindow", true);
        tr_jb_kv_str(&jb, "windowId", probed.window_id);
        tr_jb_kv_int(&jb, "relX", probed.rel_x);
        tr_jb_kv_int(&jb, "relY", probed.rel_y);
        tr_jb_kv_int(&jb, "winW", probed.win_w);
        tr_jb_kv_int(&jb, "winH", probed.win_h);
    }
    tr_jb_obj_end(&jb);
    size_t jlen = 0;
    char *json = tr_jb_take(&jb, &jlen);
    tailhttp_send_json(conn, 200, json, jlen, NULL);
    free(json);
}

static void handle_clipboard(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    if (strcmp(req->method, "GET") == 0) {
        char *text = tr_transfer_clipboard_get_text(host->transfer);
        tr_jb_t jb;
        tr_jb_init(&jb, (text ? strlen(text) : 0) + 64);
        tr_jb_obj_begin(&jb);
        tr_jb_kv_str(&jb, "text", text ? text : "");
        tr_jb_obj_end(&jb);
        free(text);
        size_t jlen = 0;
        char *json = tr_jb_take(&jb, &jlen);
        tailhttp_send_json(conn, 200, json, jlen, NULL);
        free(json);
        return;
    }

    tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
    if (!tr_jv_is_obj(body)) {
        tr_json_free(body);
        tailhttp_send_error(conn, 400, "Invalid JSON body", NULL, false);
        return;
    }

    const tr_jv_t *jhtml = tr_jv_get(body, "html");
    const tr_jv_t *jtext = tr_jv_get(body, "text");
    const tr_jv_t *jfiles = tr_jv_get(body, "files");

    if (tr_jv_is_str(jhtml)) {
        const char *h = tr_jv_str(jhtml, "");
        const char *t = tr_jv_str(jtext, "");
        int rc = tr_transfer_clipboard_set_html(host->transfer, h, strlen(h), t, strlen(t));
        tr_json_free(body);
        if (rc != 0) tailhttp_send_error(conn, 400, "Clipboard write failed.", NULL, false);
        else tailhttp_send_json(conn, 200, "{}", 2, NULL);
        return;
    }
    if (tr_jv_is_str(jtext)) {
        const char *t = tr_jv_str(jtext, "");
        int rc = tr_transfer_clipboard_set_text(host->transfer, t, strlen(t));
        tr_json_free(body);
        if (rc != 0) tailhttp_send_error(conn, 400, "Clipboard write failed.", NULL, false);
        else tailhttp_send_json(conn, 200, "{}", 2, NULL);
        return;
    }
    if (tr_jv_is_arr(jfiles)) {
        size_t n = tr_jv_len(jfiles);
        const char **paths = (const char **)calloc(n ? n : 1, sizeof(const char *));
        size_t valid = 0;
        for (size_t i = 0; i < n; ++i) {
            const char *s = tr_jv_str(tr_jv_at(jfiles, i), NULL);
            if (s && s[0]) paths[valid++] = s;
        }
        bool want_paste = tr_jv_bool(tr_jv_get(body, "paste"), false) &&
                          tr_jv_is_num(tr_jv_get(body, "x")) &&
                          tr_jv_is_num(tr_jv_get(body, "y"));
        char err[256] = {0};

        if (want_paste) {
            double nx = tr_jv_num(tr_jv_get(body, "x"), 0.5);
            double ny = tr_jv_num(tr_jv_get(body, "y"), 0.5);
            char disp[64] = {0};
            snprintf(disp, sizeof(disp), "%s", tr_jv_str(tr_jv_get(body, "display"), ""));

            const char *window_id = tr_jv_str(tr_jv_get(body, "windowId"), "");
            bool has_window_track = (window_id[0] != '\0');
            bool interacted = tr_jv_bool(tr_jv_get(body, "interacted"), false);
            int rel_x = (int)tr_jv_i64(tr_jv_get(body, "relX"), -1);
            int rel_y = (int)tr_jv_i64(tr_jv_get(body, "relY"), -1);
            int win_w = (int)tr_jv_i64(tr_jv_get(body, "winW"), 0);
            int win_h = (int)tr_jv_i64(tr_jv_get(body, "winH"), 0);

            char *uris = NULL;
            size_t uri_len = 0;
            if (tr_transfer_build_uri_list(host->transfer, paths, valid,
                                           &uris, &uri_len, err, sizeof(err)) != 0) {
                free(paths);
                tr_json_free(body);
                tailhttp_send_error(conn, 400, err[0] ? err : "No valid files found.", NULL, false);
                return;
            }

            if (has_window_track) {
                (void)interacted;
                double resolved_nx = 0.0;
                double resolved_ny = 0.0;
                char resolved_disp[64] = {0};
                bool resolved = (tr_drop_target_resolve_tracked_window(
                                     window_id, rel_x, rel_y, win_w, win_h,
                                     &resolved_nx, &resolved_ny,
                                     resolved_disp, sizeof(resolved_disp)) == 0);
                if (resolved) {
                    tr_wl_dnd_result_t dnd_rc = tr_wayland_dnd_drop(
                        resolved_nx, resolved_ny,
                        resolved_disp[0] ? resolved_disp : (disp[0] ? disp : NULL),
                        uris, uri_len);
                    if (dnd_rc == TR_WL_DND_OK || dnd_rc == TR_WL_DND_PENDING) {
                        free(uris);
                        free(paths);
                        tr_json_free(body);
                        const char *ok_json = "{\"pasted\":true,\"dropped\":true}";
                        tailhttp_send_json(conn, 200, ok_json, strlen(ok_json), NULL);
                        return;
                    }
                }
                int clip_rc = tr_clipboard_write("text/uri-list", (const uint8_t *)uris, uri_len);
                free(uris);
                free(paths);
                tr_json_free(body);
                if (clip_rc != 0) {
                    tailhttp_send_error(conn, 400, "Clipboard write failed.", NULL, false);
                    return;
                }
                const char *fb_json = "{\"pasted\":false}";
                tailhttp_send_json(conn, 200, fb_json, strlen(fb_json), NULL);
                return;
            } else {
                tr_drop_target_t probed;
                memset(&probed, 0, sizeof(probed));
                bool have_probe = (tr_drop_target_probe(nx, ny, disp[0] ? disp : NULL, &probed) == 0);
                if (have_probe && probed.kind == TR_DROP_KIND_DEFAULT) {
                    int moved = tr_transfer_move_staged_to_downloads(host->transfer, paths, valid);
                    free(uris);
                    free(paths);
                    tr_json_free(body);
                    if (moved != (int)valid) {
                        tailhttp_send_error(conn, 500, "Could not save files to Downloads.", NULL, false);
                        return;
                    }
                    const char *fb_json = "{\"pasted\":false,\"savedToDownloads\":true}";
                    tailhttp_send_json(conn, 200, fb_json, strlen(fb_json), NULL);
                    return;
                }

                tr_wl_dnd_result_t dnd_rc = tr_wayland_dnd_drop(
                    nx, ny, disp[0] ? disp : NULL, uris, uri_len);
                if (dnd_rc == TR_WL_DND_OK || dnd_rc == TR_WL_DND_PENDING) {
                    free(uris);
                    free(paths);
                    tr_json_free(body);
                    const char *ok_json = "{\"pasted\":true,\"dropped\":true}";
                    tailhttp_send_json(conn, 200, ok_json, strlen(ok_json), NULL);
                    return;
                }
            }

            int clip_rc = tr_clipboard_write("text/uri-list", (const uint8_t *)uris, uri_len);
            free(uris);
            free(paths);
            if (clip_rc != 0) {
                tr_json_free(body);
                tailhttp_send_error(conn, 400, "Clipboard write failed.", NULL, false);
                return;
            }
            bool pasted = false;
            if (host->input) {
                tr_input_set_output(host->input, disp[0] ? disp : NULL);
                tr_input_mouse_move(host->input, nx, ny);
                tr_input_key(host->input, "ControlLeft", true, TR_MOD_CTRL);
                tr_input_key(host->input, "KeyV", true, TR_MOD_CTRL);
                tr_input_key(host->input, "KeyV", false, TR_MOD_CTRL);
                tr_input_key(host->input, "ControlLeft", false, 0);
                pasted = true;
            }
            tr_json_free(body);
            tailhttp_send_json(conn, 200, pasted ? "{\"pasted\":true}" : "{\"pasted\":false}",
                              pasted ? 15 : 16, NULL);
            return;
        }

        int rc = tr_transfer_clipboard_set_files(host->transfer, paths, valid, err, sizeof(err));
        free(paths);
        if (rc != 0) {
            tr_json_free(body);
            tailhttp_send_error(conn, 400, err[0] ? err : "Clipboard write failed.", NULL, false);
            return;
        }
        tr_json_free(body);
        tailhttp_send_json(conn, 200, "{}", 2, NULL);
        return;
    }

    tr_json_free(body);
    tailhttp_send_error(conn, 400, "Expected clipboard text, html, or files", NULL, false);
}

typedef struct {
    int fd;
    tailhttp_conn_t *conn;
    uint64_t bytes;
    bool ok;
} upload_write_ctx_t;

static bool upload_write_chunk(const uint8_t *data, size_t len, void *userdata) {
    upload_write_ctx_t *ctx = (upload_write_ctx_t *)userdata;
    if (ctx->fd < 0) return true;
    tailhttp_pacer_pace(ctx->conn, len, true);
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(ctx->fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            ctx->ok = false;
            return false;
        }
        off += (size_t)w;
        ctx->bytes += (uint64_t)w;
    }
    return true;
}

static void handle_upload(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    const char *filename = tailhttp_header(req, "X-Filename");
    const char *rel_path = tailhttp_header(req, "X-Relative-Path");
    const char *transfer_id = tailhttp_header(req, "X-Transfer-Id");
    const char *entry_type = tailhttp_header(req, "X-Entry-Type");
    const char *dest_hdr = tailhttp_header(req, "X-Destination");
    const char *dest_path = tailhttp_header(req, "X-Destination-Path");

    bool is_dir = (entry_type && strcasecmp(entry_type, "directory") == 0);
    const char *dest = "downloads";
    if (dest_hdr) {
        if (strcasecmp(dest_hdr, "desktop") == 0) dest = "desktop";
        else if (strcasecmp(dest_hdr, "clipboard") == 0) dest = "clipboard";
        else if (strcasecmp(dest_hdr, "folder") == 0) dest = "folder";
    }

    tr_upload_handle_t uh;
    int status = 500;
    char err[256] = {0};
    if (tr_transfer_begin_upload(host->transfer,
                                 filename ? filename : "file",
                                 dest, rel_path, transfer_id, dest_path, is_dir,
                                 &uh, &status, err, sizeof(err)) != 0) {
        tailhttp_send_error(conn, status, err[0] ? err : "Upload failed", NULL, false);
        return;
    }

    upload_write_ctx_t wctx = { .fd = uh.fd, .conn = conn, .bytes = 0, .ok = true };
    int stream_rc = tailhttp_stream_body(conn, upload_write_chunk, &wctx);
    if (stream_rc != 0 || !wctx.ok) {
        tr_transfer_abort_upload(host->transfer, &uh);
        tailhttp_send_error(conn, 500, "File upload failed", NULL, false);
        return;
    }

    if (tr_transfer_finish_upload(host->transfer, &uh) != 0) {
        tailhttp_send_error(conn, 500, "File upload failed", NULL, false);
        return;
    }

    tr_jb_t jb;
    tr_jb_init(&jb, 512);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_str(&jb, "name", uh.leaf_name);
    tr_jb_kv_str(&jb, "path", uh.rel_path[0] ? uh.rel_path : uh.leaf_name);
    tr_jb_kv_str(&jb, "destination", dest);
    tr_jb_kv_uint(&jb, "size", is_dir ? 0 : wctx.bytes);
    tr_jb_obj_end(&jb);
    size_t jlen = 0;
    char *json = tr_jb_take(&jb, &jlen);
    tailhttp_send_json(conn, 200, json, jlen, NULL);
    free(json);
}

static void handle_download(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    char token[128] = {0};
    if (!tailhttp_query_param(req, "token", token, sizeof(token)) || !token[0]) {
        tailhttp_send_error(conn, 404, "File is no longer available.", NULL, false);
        return;
    }
    char path[PATH_MAX] = {0};
    char name[256] = {0};
    if (!tr_transfer_lookup_download(host->transfer, token, path, sizeof(path), name, sizeof(name))) {
        tailhttp_send_error(conn, 404, "File is no longer available.", NULL, false);
        return;
    }

    char ascii[256];
    char encoded[768];
    size_t ai = 0, ei = 0;
    for (size_t i = 0; name[i] && ai + 1 < sizeof(ascii) && ei + 4 < sizeof(encoded); ++i) {
        unsigned char c = (unsigned char)name[i];
        ascii[ai++] = (c >= 32 && c < 127 && c != '"' && c != '\\') ? (char)c : '_';
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            encoded[ei++] = (char)c;
        } else {
            ei += (size_t)snprintf(encoded + ei, 4, "%%%02X", (unsigned)c);
        }
    }
    ascii[ai] = '\0';
    encoded[ei] = '\0';

    char extra[1280];
    snprintf(extra, sizeof(extra),
             "X-Frame-Options: DENY\r\n"
             "Content-Disposition: attachment; filename=\"%s\"; filename*=UTF-8''%s\r\n",
             ascii, encoded);
    if (tailhttp_send_file(conn, path, "application/octet-stream", extra) != 0) {
        tailhttp_send_error(conn, 404, "File is no longer available.", NULL, false);
    }
}

static void compute_virtual_pixels(int logical_w, int logical_h, bool hidpi,
                                   int *pw_out, int *ph_out, float *scale_out) {
    int scale_int = hidpi ? 2 : 1;
    int pw = logical_w * scale_int;
    int ph = logical_h * scale_int;
    if (pw < 640) pw = 640;
    if (pw > 7680) pw = 7680;
    if (ph < 480) ph = 480;
    if (ph > 4320) ph = 4320;
    pw &= ~1;
    ph &= ~1;
    *pw_out = pw;
    *ph_out = ph;
    *scale_out = (float)scale_int;
}

static bool is_virtual_display_id(tr_host_t *host, const char *id) {
    if (!id || !id[0]) return false;
    if (strcmp(id, "virtual") == 0 || strcmp(id, "TAILREMOTE") == 0) return true;
    pthread_mutex_lock(&host->mu);
    bool match_headless = host->headless_name[0] && strcmp(id, host->headless_name) == 0;
    pthread_mutex_unlock(&host->mu);
    if (match_headless) return true;

    tr_display_t displays[TR_MAX_DISPLAYS];
    int n = tr_capture_list_displays(displays, TR_MAX_DISPLAYS);
    for (int i = 0; i < n; ++i) {
        if (displays[i].headless &&
            (strcmp(displays[i].id, id) == 0 || strcmp(displays[i].name, id) == 0)) {
            return true;
        }
    }
    return false;
}

static void send_virtual_display_response(tailhttp_conn_t *conn, const char *out_name,
                                          int pw, int ph, float scale) {
    tr_display_t displays[TR_MAX_DISPLAYS];
    int n = tr_capture_list_displays(displays, TR_MAX_DISPLAYS);
    for (int i = 0; i < n; ++i) {
        if (strcmp(displays[i].id, out_name) == 0 || strcmp(displays[i].name, out_name) == 0) {
            tr_jb_t jb;
            tr_jb_init(&jb, 256);
            write_display_json(&jb, &displays[i]);
            size_t jlen = 0;
            char *json = tr_jb_take(&jb, &jlen);
            tailhttp_send_json(conn, 200, json, jlen, NULL);
            free(json);
            return;
        }
    }
    tr_display_t synth;
    memset(&synth, 0, sizeof(synth));
    snprintf(synth.id, sizeof(synth.id), "%s", out_name[0] ? out_name : "TAILREMOTE");
    snprintf(synth.name, sizeof(synth.name), "%s", synth.id);
    synth.width = pw;
    synth.height = ph;
    synth.refresh_hz = 60;
    synth.scale = scale;
    synth.headless = true;
    tr_jb_t jb;
    tr_jb_init(&jb, 256);
    write_display_json(&jb, &synth);
    size_t jlen = 0;
    char *json = tr_jb_take(&jb, &jlen);
    tailhttp_send_json(conn, 200, json, jlen, NULL);
    free(json);
}

static void handle_displays(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/displays") == 0) {
        tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
        int w = (int)tr_jv_i64(tr_jv_get(body, "width"), 1920);
        int h = (int)tr_jv_i64(tr_jv_get(body, "height"), 1080);
        bool hidpi = tr_jv_bool(tr_jv_get(body, "hiDPI"), false);
        tr_json_free(body);

        if (w < 640 || w > 7680 || h < 480 || h > 4320) {
            tailhttp_send_error(conn, 400, "Invalid display dimensions", NULL, false);
            return;
        }
        int pw = 0, ph = 0;
        float scale = 1.0f;
        compute_virtual_pixels(w, h, hidpi, &pw, &ph, &scale);

        char out_name[64] = {0};
        pthread_mutex_lock(&host->vdisp_mu);
        int ensure_rc = tr_capture_ensure_headless(pw, ph, 60, scale, out_name, sizeof(out_name));
        if (ensure_rc != 0) {
            pthread_mutex_unlock(&host->vdisp_mu);
            tailhttp_send_error(conn, 500, "Could not create headless virtual display.", NULL, false);
            return;
        }
        pthread_mutex_lock(&host->mu);
        snprintf(host->headless_name, sizeof(host->headless_name), "%s", out_name);
        host->dynamic_headless = true;
        host->vdisp_lease_until_ms = now_ms() + TR_VDISP_CREATE_LEASE_MS;
        for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
            tr_session_t *s = host->sessions[i];
            if (s && s->input && strcmp(s->display_id, out_name) == 0) {
                tr_input_set_output(s->input, s->display_id);
            }
        }
        bool need_wake = update_idle_state_locked(host);
        pthread_mutex_unlock(&host->mu);
        pthread_mutex_unlock(&host->vdisp_mu);
        if (need_wake) wake_reaper(host);

        send_virtual_display_response(conn, out_name, pw, ph, scale);
        return;
    }

    if (strcmp(req->method, "DELETE") == 0 && strncmp(req->path, "/api/displays/", 14) == 0) {
        const char *id = req->path + 14;
        pthread_mutex_lock(&host->vdisp_mu);
        if (tr_capture_remove_headless(id) != 0) {
            pthread_mutex_unlock(&host->vdisp_mu);
            tailhttp_send_error(conn, 404, "Virtual display not found.", NULL, false);
            return;
        }
        pthread_mutex_lock(&host->mu);
        if (host->headless_name[0] &&
            (strcmp(host->headless_name, id) == 0 ||
             strcmp(id, "virtual") == 0 ||
             strcmp(id, "TAILREMOTE") == 0)) {
            host->headless_name[0] = '\0';
            host->dynamic_headless = false;
            host->idle_since_ms = 0;
            host->vdisp_lease_until_ms = 0;
        }
        pthread_mutex_unlock(&host->mu);
        pthread_mutex_unlock(&host->vdisp_mu);
        tailhttp_send_json(conn, 200, "{}", 2, NULL);
        return;
    }

    /* /api/displays/{id}/modes or /api/displays/{id}/mode */
    if (strncmp(req->path, "/api/displays/", 14) == 0) {
        const char *rest = req->path + 14;
        const char *slash = strchr(rest, '/');
        if (slash && strcmp(slash, "/modes") == 0 && strcmp(req->method, "GET") == 0) {
            tailhttp_send_json(conn, 200, "[]", 2, NULL);
            return;
        }
        if (slash && strcmp(slash, "/mode") == 0 && strcmp(req->method, "POST") == 0) {
            char disp_id[64] = {0};
            size_t id_len = (size_t)(slash - rest);
            if (id_len >= sizeof(disp_id)) id_len = sizeof(disp_id) - 1;
            memcpy(disp_id, rest, id_len);
            disp_id[id_len] = '\0';
            if (!is_virtual_display_id(host, disp_id)) {
                tailhttp_send_error(conn, 422, "Display mode changes are only supported on virtual displays.", NULL, false);
                return;
            }

            tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
            int w = (int)tr_jv_i64(tr_jv_get(body, "width"), 1920);
            int h = (int)tr_jv_i64(tr_jv_get(body, "height"), 1080);
            bool hidpi = tr_jv_bool(tr_jv_get(body, "hiDPI"), false);
            tr_json_free(body);

            if (w < 640 || w > 7680 || h < 480 || h > 4320) {
                tailhttp_send_error(conn, 400, "Invalid display dimensions", NULL, false);
                return;
            }
            int pw = 0, ph = 0;
            float scale = 1.0f;
            compute_virtual_pixels(w, h, hidpi, &pw, &ph, &scale);

            char out_name[64] = {0};
            pthread_mutex_lock(&host->vdisp_mu);
            if (tr_capture_ensure_headless(pw, ph, 60, scale, out_name, sizeof(out_name)) != 0) {
                pthread_mutex_unlock(&host->vdisp_mu);
                tailhttp_send_error(conn, 422, "Could not apply display mode.", NULL, false);
                return;
            }
            pthread_mutex_lock(&host->mu);
            snprintf(host->headless_name, sizeof(host->headless_name), "%s", out_name);
            host->dynamic_headless = true;
            host->vdisp_lease_until_ms = now_ms() + TR_VDISP_CREATE_LEASE_MS;
            for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
                tr_session_t *s = host->sessions[i];
                if (s && s->input && strcmp(s->display_id, out_name) == 0) {
                    tr_input_set_output(s->input, s->display_id);
                }
            }
            bool need_wake = update_idle_state_locked(host);
            pthread_mutex_unlock(&host->mu);
            pthread_mutex_unlock(&host->vdisp_mu);
            if (need_wake) wake_reaper(host);

            send_virtual_display_response(conn, out_name, pw, ph, scale);
            return;
        }
    }

    tailhttp_send_error(conn, 404, "Not found", NULL, false);
}

/* ============================================================================
 * Main HTTP Dispatcher
 * ============================================================================ */

static bool host_is_streaming(const tailhttp_req_t *req, void *userdata) {
    (void)userdata;
    return strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/files/upload") == 0;
}

static void host_on_direct_request(tailhttp_conn_t *conn, const tailhttp_req_t *req, void *userdata);

static void handle_direct_control(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
    const tr_jv_t *en_val = tr_jv_get(body, "enabled");
    bool want_rotate = tr_jv_bool(tr_jv_get(body, "rotate"), false) ||
                       tr_jv_bool(tr_jv_get(body, "rotateToken"), false);
    bool has_enabled = (en_val != NULL);
    bool want_enabled = has_enabled ? tr_jv_bool(en_val, false) : false;
    tr_json_free(body);

    tailhttp_server_t *to_stop = NULL;
    tr_session_t *to_close[TR_MAX_SESSIONS];
    int close_count = 0;
    bool need_wake = false;
    bool ok = true;

    pthread_mutex_lock(&host->mu);
    if (want_rotate) {
        generate_random_hex(host->direct_token, 16);
    }
    if (has_enabled && !host->cfg.direct_mode) {
        if (want_enabled && !host->direct_http) {
            tailhttp_config_t dcfg;
            memset(&dcfg, 0, sizeof(dcfg));
            dcfg.bind_addr = "0.0.0.0";
            dcfg.port = 7444;
            dcfg.on_request = host_on_direct_request;
            dcfg.is_streaming = host_is_streaming;
            dcfg.userdata = host;
            tailhttp_server_t *srv = tailhttp_create(&dcfg);
            if (srv && tailhttp_start(srv) == 0) {
                host->direct_http = srv;
                host->direct_port = tailhttp_port(srv);
            } else {
                if (srv) tailhttp_destroy(srv);
                ok = false;
            }
        } else if (!want_enabled && host->direct_http) {
            to_stop = host->direct_http;
            host->direct_http = NULL;
            host->direct_port = 0;
        }
    }
    if (want_rotate || (has_enabled && !want_enabled)) {
        host->direct_auth_gen++;
        for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
            tr_session_t *s = host->sessions[i];
            if (s && s->direct) {
                detach_session_locked(host, s);
                to_close[close_count++] = s;
            }
        }
        if (close_count > 0) {
            refresh_idle_inhibit_locked(host);
            need_wake = update_idle_state_locked(host);
        }
    }
    bool enabled = host->cfg.direct_mode || (host->direct_http != NULL);
    uint16_t port = host->cfg.direct_mode
                        ? (host->http ? tailhttp_port(host->http) : host->cfg.port)
                        : (host->direct_http ? host->direct_port : 7444);
    char tok[65];
    snprintf(tok, sizeof(tok), "%s", host->direct_token);
    pthread_mutex_unlock(&host->mu);

    for (int i = 0; i < close_count; ++i) {
        teardown_session_resources(to_close[i]);
    }
    if (need_wake) wake_reaper(host);
    if (to_stop) {
        tailhttp_stop(to_stop);
        tailhttp_destroy(to_stop);
    }

    if (!ok) {
        tailhttp_send_error(conn, 500, "Failed to bind Direct Network port 7444.", NULL, false);
        return;
    }

    tr_jb_t jb;
    tr_jb_init(&jb, 192);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_bool(&jb, "enabled", enabled);
    tr_jb_kv_uint(&jb, "port", port);
    tr_jb_kv_str(&jb, "token", tok);
    tr_jb_obj_end(&jb);
    size_t jlen = 0;
    char *json = tr_jb_take(&jb, &jlen);
    tailhttp_send_json(conn, 200, json, jlen, NULL);
    free(json);
}

static void host_handle_request(tr_host_t *host, tailhttp_conn_t *conn,
                                const tailhttp_req_t *req, bool is_direct_req) {
    /* Reject public Tailscale Funnel requests */
    if (tailhttp_header(req, "Tailscale-Funnel-Request") != NULL) {
        tailhttp_send_error(conn, 403, "Private connection required.", NULL, false);
        return;
    }

    const char *host_hdr = tailhttp_header(req, "Host");
    if (!host_hdr || !host_hdr[0]) {
        tailhttp_send_error(conn, 403, "Host header required.", NULL, false);
        return;
    }

    bool local = is_local_request(host, req, is_direct_req);
    char expected_origin[320];
    expected_origin[0] = '\0';

    if (is_direct_req) {
        snprintf(expected_origin, sizeof(expected_origin), "http://%s", host_hdr);
    } else if (local) {
        uint16_t bound_port = host->http ? tailhttp_port(host->http) : host->cfg.port;
        snprintf(expected_origin, sizeof(expected_origin), "http://127.0.0.1:%u",
                 (unsigned)bound_port);
    } else {
        char caller_ip[64] = {0};
        if (!is_loopback_ip(req->peer_ip) || !extract_xff_last_ip(req, caller_ip, sizeof(caller_ip))) {
            tailhttp_send_error(conn, 403, "Private connection required.", NULL, false);
            return;
        }
        bool allowed = false;
        pthread_mutex_lock(&host->mu);
        if (strncmp(host->ts.url, "https://", 8) == 0 && host->ts.url[8] != '\0') {
            const char *ts_authority = host->ts.url + 8;
            if (strcmp(host_hdr, ts_authority) == 0 && is_tailnet_ip(caller_ip)) {
                snprintf(expected_origin, sizeof(expected_origin), "%s", host->ts.url);
                allowed = true;
            }
        }
        pthread_mutex_unlock(&host->mu);
        if (!allowed) {
            tailhttp_send_error(conn, 403, "Unknown host.", NULL, false);
            return;
        }
    }

    /* Enforce Origin match on state-changing API requests */
    if (strcmp(req->method, "POST") == 0 || strcmp(req->method, "DELETE") == 0 ||
        strcmp(req->method, "PUT") == 0 || strcmp(req->method, "PATCH") == 0) {
        const char *origin = tailhttp_header(req, "Origin");
        if (!tailhttp_origin_matches(origin, expected_origin)) {
            tailhttp_send_error(conn, 403, "Open this action from TailRemote.", NULL, false);
            return;
        }
    }

    /* Direct Network authentication */
    uint64_t direct_auth_gen = 0;
    if (is_direct_req) {
        char qtok[128] = {0};
        if (strcmp(req->method, "GET") == 0 && strncmp(req->path, "/api/", 5) != 0 &&
            tailhttp_query_param(req, "token", qtok, sizeof(qtok)) && qtok[0]) {
            if (auth_is_rate_limited(host, req->peer_ip)) {
                tailhttp_send_error(conn, 429, "Too many failed attempts. Try again in a minute.", NULL, true);
                return;
            }
            char cur_tok[65] = {0};
            pthread_mutex_lock(&host->mu);
            snprintf(cur_tok, sizeof(cur_tok), "%s", host->direct_token);
            pthread_mutex_unlock(&host->mu);
            if (tailhttp_const_time_eq(qtok, cur_tok)) {
                auth_clear_failures(host, req->peer_ip);
                char cookie_hdr[256];
                snprintf(cookie_hdr, sizeof(cookie_hdr),
                         "Cache-Control: no-store\r\n"
                         "Referrer-Policy: no-referrer\r\n"
                         "Set-Cookie: tr_auth=%s; HttpOnly; SameSite=Strict; Path=/\r\n",
                         cur_tok);
                handle_index_html(host, conn, req, is_direct_req, true, cookie_hdr);
                return;
            }
            auth_record_failure(host, req->peer_ip);
        }

        if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/auth") == 0) {
            if (auth_is_rate_limited(host, req->peer_ip)) {
                tailhttp_send_error(conn, 429, "Too many failed attempts. Try again in a minute.", NULL, true);
                return;
            }
            tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
            const char *tok = tr_jv_str(tr_jv_get(body, "token"), "");
            char cur_tok[65] = {0};
            pthread_mutex_lock(&host->mu);
            snprintf(cur_tok, sizeof(cur_tok), "%s", host->direct_token);
            pthread_mutex_unlock(&host->mu);
            bool valid = tailhttp_const_time_eq(tok, cur_tok);
            tr_json_free(body);
            if (!valid) {
                auth_record_failure(host, req->peer_ip);
                tailhttp_send_error(conn, 401, "Invalid access token.", NULL, true);
                return;
            }
            auth_clear_failures(host, req->peer_ip);
            char cookie_hdr[256];
            snprintf(cookie_hdr, sizeof(cookie_hdr),
                     "Set-Cookie: tr_auth=%s; HttpOnly; SameSite=Strict; Path=/\r\n",
                     cur_tok);
            tailhttp_send_json(conn, 200, "{}", 2, cookie_hdr);
            return;
        }

        if (strncmp(req->path, "/api/", 5) == 0 && !is_direct_cookie_valid(host, req, &direct_auth_gen)) {
            tailhttp_send_error(conn, 401, "Authentication required.", NULL, true);
            return;
        }
    }

    /* API Routes */
    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/api/device") == 0) {
        char caller[64];
        get_caller_ip(host, req, is_direct_req, caller, sizeof(caller));
        reap_stale_sessions(host);
        bool viewing = false;
        char hostname[128] = {0};
        pthread_mutex_lock(&host->mu);
        snprintf(hostname, sizeof(hostname), "%s", host->hostname);
        for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
            if (host->sessions[i] && strcmp(host->sessions[i]->owner, caller) == 0) {
                viewing = true;
                break;
            }
        }
        pthread_mutex_unlock(&host->mu);
        tr_jb_t jb;
        tr_jb_init(&jb, 256);
        tr_jb_obj_begin(&jb);
        tr_jb_kv_str(&jb, "service", "tailremote");
        tr_jb_kv_str(&jb, "name", hostname);
        tr_jb_kv_str(&jb, "deviceType", host->device_type ? host->device_type : "desktop");
        tr_jb_kv_str(&jb, "language", "en");
        tr_jb_kv_bool(&jb, "viewing", viewing);
        if (!is_direct_req) {
            tr_lan_iface_t lans[16];
            size_t lan_n = tr_wol_active_lan_interfaces(lans, 16);
            tr_jb_kv_arr_begin(&jb, "lan");
            for (size_t i = 0; i < lan_n; ++i) {
                tr_jb_obj_begin(&jb);
                tr_jb_kv_str(&jb, "mac", lans[i].mac);
                tr_jb_kv_str(&jb, "ip", lans[i].ip);
                tr_jb_kv_str(&jb, "broadcast", lans[i].broadcast);
                tr_jb_kv_str(&jb, "subnet", lans[i].subnet);
                tr_jb_obj_end(&jb);
            }
            tr_jb_arr_end(&jb);
        }
        tr_jb_obj_end(&jb);
        size_t jlen = 0;
        char *json = tr_jb_take(&jb, &jlen);
        tailhttp_send_json(conn, 200, json, jlen, NULL);
        free(json);
        return;
    }

    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/api/status") == 0) {
        reap_stale_sessions(host);
        size_t jlen = 0;
        char *json = build_status_json(host, req, is_direct_req, &jlen);
        tailhttp_send_json(conn, 200, json, jlen, NULL);
        free(json);
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/wake") == 0) {
        tr_lan_iface_t lans[16];
        size_t lan_n = tr_wol_active_lan_interfaces(lans, 16);
        char mac[18] = {0};
        char bcast[16] = {0};
        char err[192] = {0};
        int status = 400;
        if (tr_wol_validate_request(is_direct_req, local,
                                    req->body ? req->body : "", req->body_len,
                                    lans, lan_n, mac, bcast,
                                    err, sizeof(err), &status) != 0) {
            tailhttp_send_error(conn, status, err[0] ? err : "Invalid wake request.", NULL, false);
            return;
        }
        if (tr_wol_send_magic_packet(mac, bcast[0] ? bcast : NULL,
                                     lans, lan_n, err, sizeof(err), &status) != 0) {
            tailhttp_send_error(conn, status, err[0] ? err : "Could not send Wake-on-LAN packet.", NULL, false);
            return;
        }
        char hostname[128] = {0};
        pthread_mutex_lock(&host->mu);
        snprintf(hostname, sizeof(hostname), "%s", host->hostname);
        pthread_mutex_unlock(&host->mu);
        tr_jb_t jb;
        tr_jb_init(&jb, 192);
        tr_jb_obj_begin(&jb);
        tr_jb_kv_bool(&jb, "ok", true);
        tr_jb_kv_str(&jb, "mac", mac);
        tr_jb_kv_str(&jb, "via", hostname);
        tr_jb_kv_bool(&jb, "relayed", false);
        tr_jb_obj_end(&jb);
        size_t jlen = 0;
        char *json = tr_jb_take(&jb, &jlen);
        tailhttp_send_json(conn, 200, json, jlen, NULL);
        free(json);
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/direct") == 0) {
        if (!local || is_direct_req) {
            tailhttp_send_error(conn, 403, "Local access required.", NULL, false);
            return;
        }
        handle_direct_control(host, conn, req);
        return;
    }

    if ((strcmp(req->method, "GET") == 0 || strcmp(req->method, "POST") == 0) &&
        strcmp(req->path, "/api/control-state") == 0) {
        char caller[64];
        get_caller_ip(host, req, is_direct_req, caller, sizeof(caller));
        bool active = false;
        bool need_wake = false;
        tr_session_t *to_close[TR_MAX_SESSIONS];
        int close_count = 0;
        pthread_mutex_lock(&host->mu);
        for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
            tr_session_t *s = host->sessions[i];
            if (s && strcmp(s->owner, caller) == 0) {
                if (strcmp(req->method, "POST") == 0) {
                    if (s->rtc) tailrtc_send_datachannel(s->rtc, "direction-switched", 18);
                    detach_session_locked(host, s);
                    to_close[close_count++] = s;
                } else {
                    active = true;
                }
            }
            pending_offer_t *po = &host->pending_offers_list[i];
            if (po->active && !po->invalidated && strcmp(po->owner, caller) == 0) {
                if (strcmp(req->method, "POST") == 0) {
                    po->invalidated = true;
                } else {
                    active = true;
                }
            }
        }
        if (close_count > 0) {
            refresh_idle_inhibit_locked(host);
            need_wake = update_idle_state_locked(host);
        }
        pthread_mutex_unlock(&host->mu);
        for (int i = 0; i < close_count; ++i) {
            teardown_session_resources(to_close[i]);
        }
        if (need_wake) wake_reaper(host);
        tailhttp_send_json(conn, 200, active ? "{\"viewing\":true}" : "{\"viewing\":false}",
                          active ? 16 : 17, NULL);
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/offer") == 0) {
        handle_offer(host, conn, req, is_direct_req, direct_auth_gen);
        return;
    }

    if (strncmp(req->path, "/api/sessions/", 14) == 0) {
        handle_session_routes(host, conn, req, is_direct_req);
        return;
    }

    if (strcmp(req->path, "/api/displays") == 0 || strncmp(req->path, "/api/displays/", 14) == 0) {
        handle_displays(host, conn, req);
        return;
    }

    if (strcmp(req->path, "/api/drop-target") == 0) {
        handle_drop_target(host, conn, req);
        return;
    }

    if (strcmp(req->path, "/api/clipboard") == 0) {
        handle_clipboard(host, conn, req);
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/files/upload") == 0) {
        handle_upload(host, conn, req);
        return;
    }

    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/api/files/download") == 0) {
        handle_download(host, conn, req);
        return;
    }

    if (strncmp(req->path, "/api/", 5) == 0) {
        tailhttp_send_error(conn, 404, "Endpoint not implemented", NULL, false);
        return;
    }

    /* SPA entry points & static web/ assets */
    if (strcmp(req->path, "/") == 0 || strcmp(req->path, "/index.html") == 0 ||
        strncmp(req->path, "/display/", 9) == 0) {
        bool allow_inline = !is_direct_req || is_direct_cookie_valid(host, req, NULL);
        handle_index_html(host, conn, req, is_direct_req, allow_inline, NULL);
        return;
    }

    tailhttp_serve_static(conn, host->web_dir, req->path);
}

static void host_on_request(tailhttp_conn_t *conn, const tailhttp_req_t *req, void *userdata) {
    tr_host_t *host = (tr_host_t *)userdata;
    host_handle_request(host, conn, req, host->cfg.direct_mode);
}

static void host_on_direct_request(tailhttp_conn_t *conn, const tailhttp_req_t *req, void *userdata) {
    tr_host_t *host = (tr_host_t *)userdata;
    host_handle_request(host, conn, req, true);
}

/* ============================================================================
 * Host Lifecycle
 * ============================================================================ */

tr_host_t *tr_host_create(const tr_host_config_t *cfg) {
    if (!cfg) return NULL;
    tr_host_t *host = (tr_host_t *)calloc(1, sizeof(*host));
    if (!host) return NULL;

    host->cfg = *cfg;
    if (host->cfg.https_port == 0) host->cfg.https_port = TR_TS_DEFAULT_HTTPS_PORT;
    if (host->cfg.port == 0) host->cfg.port = 7442;

    if (cfg->web_dir && cfg->web_dir[0]) {
        snprintf(host->web_dir, sizeof(host->web_dir), "%s", cfg->web_dir);
    } else {
        snprintf(host->web_dir, sizeof(host->web_dir), "web");
    }

    if (gethostname(host->hostname, sizeof(host->hostname) - 1) != 0 || !host->hostname[0]) {
        snprintf(host->hostname, sizeof(host->hostname), "linux-host");
    }
    host->device_type = detect_device_type();

    if (cfg->direct_token && cfg->direct_token[0]) {
        snprintf(host->direct_token, sizeof(host->direct_token), "%s", cfg->direct_token);
    } else {
        generate_random_hex(host->direct_token, 16);
    }

    pthread_mutex_init(&host->mu, NULL);
    pthread_mutex_init(&host->vdisp_mu, NULL);
    pthread_mutex_init(&host->reaper_mu, NULL);
    pthread_condattr_t cv_attr;
    pthread_condattr_init(&cv_attr);
    pthread_condattr_setclock(&cv_attr, CLOCK_MONOTONIC);
    pthread_cond_init(&host->reaper_cv, &cv_attr);
    pthread_condattr_destroy(&cv_attr);
    tr_sleep_inhibit_init(&host->sleep_inhibit);
    host->transfer = tr_transfer_create();
    host->input = tr_input_create();
    tr_omarchy_read_theme(&host->omarchy);
    return host;
}

int tr_host_start(tr_host_t *host) {
    if (!host) return -1;

    pthread_mutex_lock(&host->mu);
    host->stopping = false;
    pthread_mutex_unlock(&host->mu);

    if (host->cfg.headless) {
        tr_display_t d[4];
        if (tr_capture_list_displays(d, 4) <= 0) {
            tr_capture_ensure_headless(1920, 1080, 60, 1.0f,
                                       host->headless_name, sizeof(host->headless_name));
        }
    }

    tr_tailscale_query(&host->ts, host->cfg.https_port);
    if (host->ts.hostname[0]) {
        snprintf(host->hostname, sizeof(host->hostname), "%s", host->ts.hostname);
    }

    tailhttp_config_t hcfg;
    memset(&hcfg, 0, sizeof(hcfg));
    hcfg.bind_addr = host->cfg.direct_mode ? "0.0.0.0" : "127.0.0.1";
    hcfg.port = host->cfg.port;
    hcfg.on_request = host_on_request;
    hcfg.is_streaming = host_is_streaming;
    hcfg.userdata = host;

    host->http = tailhttp_create(&hcfg);
    if (!host->http || tailhttp_start(host->http) != 0) {
        return -1;
    }

    uint16_t bound_port = tailhttp_port(host->http);
    if (host->cfg.direct_mode) {
        char ips[4][64];
        size_t n = tr_tailscale_local_ipv4s(ips, 4);
        snprintf(host->url, sizeof(host->url), "http://%s:%u/?token=%s",
                 n > 0 ? ips[0] : "127.0.0.1", (unsigned)bound_port, host->direct_token);
    } else if (host->ts.running && host->ts.url[0] && !host->cfg.no_serve) {
        char serr[256] = {0};
        if (tr_tailscale_serve_start(bound_port, host->cfg.https_port, serr, sizeof(serr)) == 0) {
            host->serve_started = true;
            host->serve_owned = true;
            snprintf(host->url, sizeof(host->url), "%s", host->ts.url);
        } else {
            snprintf(host->ts.error, sizeof(host->ts.error), "%s", serr);
            snprintf(host->url, sizeof(host->url), "http://127.0.0.1:%u", (unsigned)bound_port);
        }
    } else if (host->ts.running && host->ts.url[0]) {
        snprintf(host->url, sizeof(host->url), "%s", host->ts.url);
    } else {
        if (host->ts.running && !host->ts.url[0] && !host->ts.error[0]) {
            snprintf(host->ts.error, sizeof(host->ts.error), "Tailscale MagicDNS URL unavailable");
        }
        snprintf(host->url, sizeof(host->url), "http://127.0.0.1:%u", (unsigned)bound_port);
    }

    host->reaper_stop = false;
    if (pthread_create(&host->reaper_thread, NULL, reaper_thread_main, host) == 0) {
        host->reaper_started = true;
    }

    char note[384];
    snprintf(note, sizeof(note), "Listening at %s", host->url);
    tr_omarchy_notify("TailRemote ready", note);
    return 0;
}

void tr_host_stop(tr_host_t *host) {
    if (!host) return;
    pthread_mutex_lock(&host->mu);
    host->stopping = true;
    pthread_mutex_unlock(&host->mu);
    if (host->reaper_started) {
        pthread_mutex_lock(&host->reaper_mu);
        host->reaper_stop = true;
        pthread_cond_broadcast(&host->reaper_cv);
        pthread_mutex_unlock(&host->reaper_mu);
        pthread_join(host->reaper_thread, NULL);
        host->reaper_started = false;
    }
    /* Stop main control server before direct_http */
    if (host->http) {
        tailhttp_stop(host->http);
        tailhttp_destroy(host->http);
        host->http = NULL;
    }
    if (host->direct_http) {
        tailhttp_stop(host->direct_http);
        tailhttp_destroy(host->direct_http);
        host->direct_http = NULL;
        host->direct_port = 0;
    }
    if (host->serve_owned || host->serve_started) {
        tr_tailscale_serve_stop(host->cfg.https_port);
        host->serve_started = false;
        host->serve_owned = false;
    }
    tr_session_t *to_close[TR_MAX_SESSIONS];
    int close_count = 0;
    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i]) {
            tr_session_t *s = host->sessions[i];
            detach_session_locked(host, s);
            to_close[close_count++] = s;
        }
    }
    refresh_idle_inhibit_locked(host);
    pthread_mutex_unlock(&host->mu);

    for (int i = 0; i < close_count; ++i) {
        teardown_session_resources(to_close[i]);
    }

    if (host->headless_name[0]) {
        tr_capture_remove_headless(host->headless_name);
        host->headless_name[0] = '\0';
    }
}

void tr_host_destroy(tr_host_t *host) {
    if (!host) return;
    tr_host_stop(host);
    if (host->input) tr_input_destroy(host->input);
    if (host->transfer) tr_transfer_destroy(host->transfer);
    pthread_cond_destroy(&host->reaper_cv);
    pthread_mutex_destroy(&host->reaper_mu);
    pthread_mutex_destroy(&host->vdisp_mu);
    pthread_mutex_destroy(&host->mu);
    free(host);
}

uint16_t tr_host_http_port(const tr_host_t *host) {
    return (host && host->http) ? tailhttp_port(host->http) : 0;
}

const char *tr_host_url(const tr_host_t *host) {
    return host ? host->url : "";
}

const char *tr_host_direct_token(const tr_host_t *host) {
    return host ? host->direct_token : "";
}
