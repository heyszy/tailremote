#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* CPU H.264 fallback through libx264, for machines without NVENC or VA-API.
 * libx264 is loaded at runtime like the hardware drivers. x264 puts its ABI
 * number in both the soname and the x264_encoder_open symbol, so a library that
 * does not match the x264.h used at build time is never loaded. */

#include "tr_encoder.h"
#include "host/tr_capture_fit.h"
#include "tr_i420_convert.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <x264.h>

#define TR_STR2(x) #x
#define TR_STR(x)  TR_STR2(x)
#define TR_X264_SONAME "libx264.so." TR_STR(X264_BUILD)

/* H.264 Level 3.1: 1280x720 at 30 fps, in either orientation. */
static const tr_capture_limits_t k_x264_limits = {16, 3600, 3600 * TR_SOFTWARE_ENCODER_MAX_FPS, 1280u};

#define TR_X264_MAX_BITRATE_BPS 12000000u
#define TR_X264_MIN_BITRATE_BPS 100000u
/* Capture timestamps jitter by a few ms; do not drop a frame for being slightly early. */
#define TR_X264_PACE_SLACK_US 6000

typedef struct {
    void *so;
    __typeof__(&x264_param_default_preset) param_default_preset;
    __typeof__(&x264_param_apply_profile)  param_apply_profile;
    __typeof__(&x264_picture_init)         picture_init;
    __typeof__(&x264_encoder_open)         encoder_open;
    __typeof__(&x264_encoder_reconfig)     encoder_reconfig;
    __typeof__(&x264_encoder_encode)       encoder_encode;
    __typeof__(&x264_encoder_close)        encoder_close;
} x264_lib_t;

typedef struct {
    x264_lib_t          lib;
    pthread_mutex_t     lock;
    x264_t             *h;
    x264_param_t        param;
    tr_i420_converter_t conv;
    uint8_t            *i420;
    uint8_t            *planes[3];
    int                 strides[3];
    uint32_t            enc_w;
    uint32_t            enc_h;
    int64_t             frame_index;
    int64_t             next_due_us;
    bool                want_idr;
    tr_packet_cb        on_pkt;
    void               *userdata;
} tr_x264_ctx_t;

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void x264_lib_unload(x264_lib_t *l) {
    if (l->so) {
        dlclose(l->so);
    }
    memset(l, 0, sizeof(*l));
}

static bool x264_lib_load(x264_lib_t *l) {
    memset(l, 0, sizeof(*l));
    l->so = dlopen(TR_X264_SONAME, RTLD_LAZY | RTLD_LOCAL);
    if (!l->so) {
        /* Usually x264 was upgraded to a new ABI and TailRemote needs a rebuild. */
        static atomic_flag logged = ATOMIC_FLAG_INIT;
        const char *err = dlerror();
        if (!atomic_flag_test_and_set(&logged)) {
            fprintf(stderr, "[x264] CPU encoder unavailable: %s\n", err ? err : TR_X264_SONAME);
        }
        return false;
    }
#define LOAD(field, sym)                                         \
    do {                                                         \
        void *p = dlsym(l->so, TR_STR(sym));                     \
        if (!p) {                                                \
            x264_lib_unload(l);                                  \
            return false;                                        \
        }                                                        \
        memcpy(&l->field, &p, sizeof(p));                        \
    } while (0)
    LOAD(param_default_preset, x264_param_default_preset);
    LOAD(param_apply_profile, x264_param_apply_profile);
    LOAD(picture_init, x264_picture_init);
    LOAD(encoder_open, x264_encoder_open);
    LOAD(encoder_reconfig, x264_encoder_reconfig);
    LOAD(encoder_encode, x264_encoder_encode);
    LOAD(encoder_close, x264_encoder_close);
#undef LOAD
    return true;
}

static void set_rate(x264_param_t *p, uint32_t bps) {
    if (bps < TR_X264_MIN_BITRATE_BPS) bps = TR_X264_MIN_BITRATE_BPS;
    if (bps > TR_X264_MAX_BITRATE_BPS) bps = TR_X264_MAX_BITRATE_BPS;
    const int kbps = (int)(bps / 1000U);
    p->rc.i_bitrate         = kbps;
    p->rc.i_vbv_max_bitrate = kbps;
    p->rc.i_vbv_buffer_size = kbps / 4; /* 250 ms, as in the VA-API backend */
}

/* Leave one core for the compositor, which is software-rendering on these machines. */
static int encoder_threads(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN) - 1;
    if (n < 1) n = 1;
    if (n > 4) n = 4;
    return (int)n;
}

void tr_x264_destroy(void *ctx_ptr) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx_ptr;
    if (!enc) {
        return;
    }
    if (enc->h) {
        enc->lib.encoder_close(enc->h);
    }
    tr_i420_converter_free(&enc->conv);
    free(enc->i420);
    x264_lib_unload(&enc->lib);
    pthread_mutex_destroy(&enc->lock);
    free(enc);
}

void *tr_x264_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata) {
    if (!cfg || !on_pkt || cfg->codec != TR_CODEC_H264 || cfg->width == 0 || cfg->height == 0) {
        return NULL;
    }
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)calloc(1, sizeof(*enc));
    if (!enc) {
        return NULL;
    }
    pthread_mutex_init(&enc->lock, NULL);
    enc->on_pkt   = on_pkt;
    enc->userdata = userdata;
    if (!x264_lib_load(&enc->lib)) {
        tr_x264_destroy(enc);
        return NULL;
    }

    uint32_t fps = cfg->fps > 0 ? cfg->fps : TR_SOFTWARE_ENCODER_MAX_FPS;
    if (fps > TR_SOFTWARE_ENCODER_MAX_FPS) fps = TR_SOFTWARE_ENCODER_MAX_FPS;
    tr_capture_fit_size(cfg->width, cfg->height, (int)fps, &k_x264_limits, 0, 0,
                        &enc->enc_w, &enc->enc_h);

    x264_param_t *p = &enc->param;
    if (enc->lib.param_default_preset(p, "ultrafast", "zerolatency") < 0) {
        tr_x264_destroy(enc);
        return NULL;
    }
    p->i_log_level      = X264_LOG_ERROR;
    p->i_csp            = X264_CSP_I420;
    p->i_width          = (int)enc->enc_w;
    p->i_height         = (int)enc->enc_h;
    p->i_fps_num        = fps;
    p->i_fps_den        = 1;
    p->b_vfr_input      = 0;
    p->i_threads        = encoder_threads();
    p->i_bframe         = 0;
    p->i_keyint_max     = X264_KEYINT_MAX_INFINITE; /* IDR on request only */
    p->i_scenecut_threshold = 0;
    p->b_repeat_headers = 1;
    p->b_annexb         = 1;
    p->b_aud            = 0;
    p->vui.b_fullrange  = 0;
    p->vui.i_colorprim  = 1; /* BT.709 */
    p->vui.i_transfer   = 1;
    p->vui.i_colmatrix  = 1;
    p->rc.i_rc_method   = X264_RC_ABR;
    set_rate(p, cfg->bitrate_bps > 0 ? cfg->bitrate_bps : 4000000U);
    /* ultrafast uses no Main/High tools, so label the stream as the Baseline it is.
     * Every H.264 decoder accepts it, whatever profile was negotiated. */
    if (enc->lib.param_apply_profile(p, "baseline") < 0) {
        tr_x264_destroy(enc);
        return NULL;
    }

    const size_t luma = (size_t)enc->enc_w * enc->enc_h;
    enc->i420 = (uint8_t *)malloc(luma * 3U / 2U);
    if (!enc->i420) {
        tr_x264_destroy(enc);
        return NULL;
    }
    enc->planes[0]  = enc->i420;
    enc->planes[1]  = enc->i420 + luma;
    enc->planes[2]  = enc->planes[1] + luma / 4U;
    enc->strides[0] = (int)enc->enc_w;
    enc->strides[1] = enc->strides[2] = (int)(enc->enc_w / 2U);

    enc->h = enc->lib.encoder_open(p);
    if (!enc->h) {
        fprintf(stderr, "[x264] encoder open failed for %ux%u@%u\n", enc->enc_w, enc->enc_h, fps);
        tr_x264_destroy(enc);
        return NULL;
    }
    enc->want_idr = true;
    fprintf(stderr, "[x264] software H.264 %ux%u -> %ux%u@%u, %d threads\n",
            cfg->width, cfg->height, enc->enc_w, enc->enc_h, fps, p->i_threads);
    return enc;
}

/* Returns true when this frame would exceed the frame-rate cap. Dropping is safe:
 * the capture thread re-sends the latest frame a few times once the screen settles. */
static bool over_frame_rate(tr_x264_ctx_t *enc, int64_t pts_us) {
    const int64_t interval = 1000000LL / (int64_t)enc->param.i_fps_num;
    if (enc->next_due_us != 0 && pts_us < enc->next_due_us - TR_X264_PACE_SLACK_US &&
        pts_us > enc->next_due_us - 2 * interval) {
        return true;
    }
    /* Advance from the schedule, not from this frame, so the average stays on target. */
    int64_t base = enc->next_due_us;
    if (base == 0 || pts_us > base + interval || pts_us < base - interval) {
        base = pts_us;
    }
    enc->next_due_us = base + interval;
    return false;
}

int tr_x264_encode(void *ctx_ptr, const tr_frame_t *frame, bool force_idr) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx_ptr;
    if (!enc || !frame) {
        return -1;
    }
    pthread_mutex_lock(&enc->lock);
    /* Keep the request across dropped and failed frames. */
    if (force_idr) {
        enc->want_idr = true;
    }
    int rc = -1;
    if (frame->is_dmabuf) {
        goto done; /* the host switches capture to SHM on this error */
    }
    const bool early = over_frame_rate(enc, frame->pts_us);
    if (early && !enc->want_idr) {
        rc = 0;
        goto done;
    }

    const double t0 = mono_ms();
    if (tr_i420_convert(&enc->conv, frame, enc->enc_w, enc->enc_h,
                        enc->planes, enc->strides) != 0) {
        goto done;
    }

    x264_picture_t in, out;
    enc->lib.picture_init(&in);
    in.i_type       = enc->want_idr ? X264_TYPE_IDR : X264_TYPE_AUTO;
    in.i_pts        = enc->frame_index;
    in.img.i_csp    = X264_CSP_I420;
    in.img.i_plane  = 3;
    for (int i = 0; i < 3; i++) {
        in.img.plane[i]    = enc->planes[i];
        in.img.i_stride[i] = enc->strides[i];
    }

    x264_nal_t *nals = NULL;
    int nnal = 0;
    int size = enc->lib.encoder_encode(enc->h, &nals, &nnal, &in, &out);
    if (size <= 0 || nnal <= 0) {
        fprintf(stderr, "[x264] encode failed: %d\n", size);
        goto done;
    }
    enc->frame_index++;
    enc->want_idr = false;

    tr_encoded_pkt_t pkt;
    pkt.data        = nals[0].p_payload; /* x264 lays all NALs out contiguously */
    pkt.size        = (size_t)size;
    pkt.pts_us      = frame->pts_us;
    pkt.is_keyframe = out.b_keyframe != 0;
    pkt.encode_ms   = mono_ms() - t0;
    enc->on_pkt(&pkt, enc->userdata);
    rc = 0;

done:
    pthread_mutex_unlock(&enc->lock);
    return rc;
}

int tr_x264_set_bitrate(void *ctx_ptr, uint32_t bitrate_bps) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx_ptr;
    if (!enc || bitrate_bps == 0) {
        return -1;
    }
    pthread_mutex_lock(&enc->lock);
    const int prev = enc->param.rc.i_bitrate;
    int rc = 0;
    set_rate(&enc->param, bitrate_bps);
    if (enc->param.rc.i_bitrate != prev) {
        rc = enc->lib.encoder_reconfig(enc->h, &enc->param) < 0 ? -1 : 0;
        if (rc != 0) {
            set_rate(&enc->param, (uint32_t)prev * 1000U);
        }
    }
    pthread_mutex_unlock(&enc->lock);
    return rc;
}

void tr_x264_output_size(const void *ctx_ptr, uint32_t *width, uint32_t *height) {
    const tr_x264_ctx_t *enc = (const tr_x264_ctx_t *)ctx_ptr;
    *width  = enc->enc_w;
    *height = enc->enc_h;
}

const char *tr_x264_backend_name(const void *ctx_ptr) {
    (void)ctx_ptr;
    return "x264_h264";
}

bool tr_x264_supports_hevc(void) {
    return false;
}

bool tr_x264_probe(bool *has_h264, bool *has_hevc, char *vendor_out, size_t vendor_cap) {
    x264_lib_t lib;
    const bool ok = x264_lib_load(&lib);
    x264_lib_unload(&lib);
    if (has_h264) *has_h264 = ok;
    if (has_hevc) *has_hevc = false;
    if (vendor_out && vendor_cap > 0) {
        snprintf(vendor_out, vendor_cap, "%s", ok ? "CPU, " TR_X264_SONAME : "");
    }
    return ok;
}
