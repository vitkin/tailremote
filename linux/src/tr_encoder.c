#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_encoder.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* NVENC backend entrypoints (tr_encoder_nvenc.c) */
extern void *tr_nvenc_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata);
extern int tr_nvenc_encode(void *ctx, const tr_frame_t *frame, bool force_idr);
extern int tr_nvenc_set_bitrate(void *ctx, uint32_t bitrate_bps);
extern const char *tr_nvenc_backend_name(const void *ctx);
extern void tr_nvenc_destroy(void *ctx);
extern bool tr_nvenc_supports_hevc(void);
extern bool tr_nvenc_probe(bool *has_h264, bool *has_hevc);

#ifdef TAILREMOTE_HAS_VAAPI
/* VA-API backend entrypoints (tr_encoder_vaapi.c) */
extern void *tr_vaapi_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata);
extern int tr_vaapi_encode(void *ctx, const tr_frame_t *frame, bool force_idr);
extern int tr_vaapi_set_bitrate(void *ctx, uint32_t bitrate_bps);
extern const char *tr_vaapi_backend_name(const void *ctx);
extern void tr_vaapi_destroy(void *ctx);
extern bool tr_vaapi_supports_hevc(void);
extern bool tr_vaapi_probe(bool *has_h264, bool *has_hevc, char *vendor_out, size_t vendor_cap);
#endif

typedef struct tr_encoder_ops {
    void *(*create)(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata);
    int (*encode)(void *ctx, const tr_frame_t *frame, bool force_idr);
    int (*set_bitrate)(void *ctx, uint32_t bitrate_bps);
    const char *(*backend_name)(const void *ctx);
    void (*destroy)(void *ctx);
    bool (*supports_hevc)(void);
} tr_encoder_ops_t;

static const tr_encoder_ops_t k_nvenc_ops = {
    .create        = tr_nvenc_create,
    .encode        = tr_nvenc_encode,
    .set_bitrate   = tr_nvenc_set_bitrate,
    .backend_name  = tr_nvenc_backend_name,
    .destroy       = tr_nvenc_destroy,
    .supports_hevc = tr_nvenc_supports_hevc,
};

#ifdef TAILREMOTE_HAS_VAAPI
static const tr_encoder_ops_t k_vaapi_ops = {
    .create        = tr_vaapi_create,
    .encode        = tr_vaapi_encode,
    .set_bitrate   = tr_vaapi_set_bitrate,
    .backend_name  = tr_vaapi_backend_name,
    .destroy       = tr_vaapi_destroy,
    .supports_hevc = tr_vaapi_supports_hevc,
};
#endif

static const tr_encoder_ops_t *const k_backends[] = {
    &k_nvenc_ops,
#ifdef TAILREMOTE_HAS_VAAPI
    &k_vaapi_ops,
#endif
};

struct tr_encoder {
    const tr_encoder_ops_t *ops;
    void                   *impl;
};

/* $TAILREMOTE_ENCODER=nvenc|vaapi: operator preference for one backend,
 * e.g. VA-API on the iGPU of a hybrid laptop (desktop rendered by Intel,
 * discrete NVIDIA also present). Invalid values warn once and are ignored. */
static const char *forced_backend_name(void) {
    const char *e = getenv("TAILREMOTE_ENCODER");
    if (!e || !e[0]) {
        return NULL;
    }
    if (strcmp(e, "nvenc") == 0) {
        return "nvenc";
    }
#ifdef TAILREMOTE_HAS_VAAPI
    if (strcmp(e, "vaapi") == 0) {
        return "vaapi";
    }
#endif
    static atomic_flag warned = ATOMIC_FLAG_INIT;
    if (!atomic_flag_test_and_set(&warned)) {
        fprintf(stderr, "[encoder] ignoring invalid TAILREMOTE_ENCODER='%s' (expected nvenc|vaapi)\n", e);
    }
    return NULL;
}

static const char *g_preferred_backend;
static pthread_once_t g_preferred_once = PTHREAD_ONCE_INIT;

static void resolve_preferred_backend(void) {
    bool nv_h264 = false, nv_hevc = false;
    bool nv = tr_nvenc_probe(&nv_h264, &nv_hevc);
    bool va = false;
#ifdef TAILREMOTE_HAS_VAAPI
    bool va_h264 = false, va_hevc = false;
    va = tr_vaapi_probe(&va_h264, &va_hevc, NULL, 0);
#endif

    const char *forced = forced_backend_name();
    if (forced && strcmp(forced, "nvenc") == 0 && nv) {
        g_preferred_backend = "nvenc";
    } else if (forced && strcmp(forced, "vaapi") == 0 && va) {
        g_preferred_backend = "vaapi";
    } else {
        if (forced) {
            fprintf(stderr,
                    "[encoder] TAILREMOTE_ENCODER=%s requested but backend unavailable; auto-detecting\n",
                    forced);
        }
        g_preferred_backend = nv ? "nvenc" : va ? "vaapi" : "none";
    }
}

const char *tr_encoder_preferred_backend(void) {
    pthread_once(&g_preferred_once, resolve_preferred_backend);
    return g_preferred_backend;
}

static const tr_encoder_ops_t *preferred_ops(void) {
    const char *pref = tr_encoder_preferred_backend();
    if (strcmp(pref, "nvenc") == 0) {
        return &k_nvenc_ops;
    }
#ifdef TAILREMOTE_HAS_VAAPI
    if (strcmp(pref, "vaapi") == 0) {
        return &k_vaapi_ops;
    }
#endif
    (void)pref;
    return NULL;
}

static tr_encoder_t *wrap_encoder(const tr_encoder_ops_t *ops, void *impl) {
    tr_encoder_t *enc = (tr_encoder_t *)calloc(1, sizeof(*enc));
    if (!enc) {
        ops->destroy(impl);
        return NULL;
    }
    enc->ops  = ops;
    enc->impl = impl;
    return enc;
}

tr_encoder_t *tr_encoder_create(const tr_encoder_cfg_t *cfg,
                                tr_packet_cb on_pkt, void *userdata) {
    if (!cfg || !on_pkt) {
        return NULL;
    }

    const tr_encoder_ops_t *pref = preferred_ops();
    if (pref) {
        void *impl = pref->create(cfg, on_pkt, userdata);
        if (impl) {
            return wrap_encoder(pref, impl);
        }
        fprintf(stderr, "[encoder] preferred backend unavailable at create; falling back\n");
    }

    size_t count = sizeof(k_backends) / sizeof(k_backends[0]);
    for (size_t i = 0; i < count; i++) {
        if (k_backends[i] == pref) {
            continue;
        }
        void *impl = k_backends[i]->create(cfg, on_pkt, userdata);
        if (impl) {
            return wrap_encoder(k_backends[i], impl);
        }
    }
    return NULL;
}

int tr_encoder_encode(tr_encoder_t *enc, const tr_frame_t *frame, bool force_idr) {
    if (!enc || !enc->ops || !enc->impl) {
        return -1;
    }
    return enc->ops->encode(enc->impl, frame, force_idr);
}

int tr_encoder_set_bitrate(tr_encoder_t *enc, uint32_t bitrate_bps) {
    if (!enc || !enc->ops || !enc->impl) {
        return -1;
    }
    return enc->ops->set_bitrate(enc->impl, bitrate_bps);
}

const char *tr_encoder_backend_name(const tr_encoder_t *enc) {
    if (!enc || !enc->ops || !enc->impl) {
        return "none";
    }
    return enc->ops->backend_name(enc->impl);
}

bool tr_encoder_supports_hevc(void) {
    size_t count = sizeof(k_backends) / sizeof(k_backends[0]);
    for (size_t i = 0; i < count; i++) {
        if (k_backends[i]->supports_hevc && k_backends[i]->supports_hevc()) {
            return true;
        }
    }
    return false;
}

void tr_encoder_probe(tr_encoder_probe_t *out) {
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->backend = "none";

    const char *pref = tr_encoder_preferred_backend();
    if (strcmp(pref, "nvenc") == 0 && tr_nvenc_probe(&out->h264, &out->hevc)) {
        out->backend = "nvenc";
        return;
    }
#ifdef TAILREMOTE_HAS_VAAPI
    if (strcmp(pref, "vaapi") == 0 &&
        tr_vaapi_probe(&out->h264, &out->hevc, out->vendor, sizeof(out->vendor))) {
        out->backend = "vaapi";
        return;
    }
#endif
    /* Preferred backend vanished between resolution and now: cascade. */
    out->h264 = out->hevc = false;
    out->vendor[0] = '\0';
    if (tr_nvenc_probe(&out->h264, &out->hevc)) {
        out->backend = "nvenc";
        return;
    }
#ifdef TAILREMOTE_HAS_VAAPI
    if (tr_vaapi_probe(&out->h264, &out->hevc, out->vendor, sizeof(out->vendor))) {
        out->backend = "vaapi";
        return;
    }
#endif
}

void tr_encoder_destroy(tr_encoder_t *enc) {
    if (!enc) {
        return;
    }
    if (enc->ops && enc->impl) {
        enc->ops->destroy(enc->impl);
    }
    free(enc);
}
