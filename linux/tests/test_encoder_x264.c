#include "tr_encoder.h"
#include "encoder/tr_i420_convert.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The backend is tested directly so the result does not depend on the GPU. */
extern void *tr_x264_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata);
extern int tr_x264_encode(void *ctx, const tr_frame_t *frame, bool force_idr);
extern int tr_x264_set_bitrate(void *ctx, uint32_t bitrate_bps);
extern void tr_x264_output_size(const void *ctx, uint32_t *width, uint32_t *height);
extern void tr_x264_destroy(void *ctx);
extern bool tr_x264_supports_hevc(void);

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
            exit(1);                                                            \
        }                                                                       \
    } while (0)

#define FMT_XRGB 0x34325258u
#define FMT_ARGB 0x34325241u
#define FMT_XBGR 0x34324258u
#define FRAME_US 33333

typedef struct {
    int      packets;
    size_t   bytes;
    int64_t  last_pts;
    bool     last_key;
    bool     has_sps, has_pps, has_idr, has_p, has_other;
    uint8_t  profile_idc;
} sink_t;

static uint32_t read_bits(const uint8_t *p, size_t *pos, int n) {
    uint32_t v = 0;
    while (n-- > 0) {
        v = (v << 1) | ((p[*pos >> 3] >> (7 - (*pos & 7))) & 1u);
        (*pos)++;
    }
    return v;
}

static uint32_t read_ue(const uint8_t *p, size_t *pos) {
    int zeros = 0;
    while (zeros < 31 && read_bits(p, pos, 1) == 0) zeros++;
    return (1u << zeros) - 1u + read_bits(p, pos, zeros);
}

static void on_packet(const tr_encoded_pkt_t *pkt, void *userdata) {
    sink_t *s = (sink_t *)userdata;
    s->packets++;
    s->bytes += pkt->size;
    s->last_pts = pkt->pts_us;
    s->last_key = pkt->is_keyframe;
    s->has_sps = s->has_pps = s->has_idr = s->has_p = s->has_other = false;
    CHECK(pkt->size > 8);
    /* Annex-B: must open with a start code, not a length prefix. */
    CHECK(pkt->data[0] == 0 && pkt->data[1] == 0 &&
          (pkt->data[2] == 1 || (pkt->data[2] == 0 && pkt->data[3] == 1)));
    for (size_t i = 0; i + 8 < pkt->size; i++) {
        const uint8_t *p = pkt->data + i;
        if (p[0] != 0 || p[1] != 0 || p[2] != 1) continue;
        const uint8_t type = p[3] & 0x1f;
        if (type == 7) {
            s->has_sps = true;
            s->profile_idc = p[4];
        } else if (type == 8) {
            s->has_pps = true;
        } else if (type == 1 || type == 5) {
            size_t pos = 0;
            (void)read_ue(p + 4, &pos); /* first_mb_in_slice */
            const uint32_t slice_type = read_ue(p + 4, &pos) % 5u;
            CHECK(slice_type == 0 || slice_type == 2); /* P or I, never B */
            if (type == 5) s->has_idr = true;
            else s->has_p = true;
        } else if (type != 6) {
            s->has_other = true;
        }
    }
}

static tr_frame_t make_frame(const uint8_t *data, uint32_t w, uint32_t h, uint32_t stride) {
    tr_frame_t f;
    memset(&f, 0, sizeof(f));
    f.width      = w;
    f.height     = h;
    f.stride     = stride;
    f.drm_format = FMT_XRGB;
    f.dmabuf_fd  = -1;
    f.shm_data   = data;
    f.shm_size   = (size_t)stride * h;
    return f;
}

static void put_px(uint8_t *p, uint8_t r, uint8_t g, uint8_t b) {
    p[0] = b;
    p[1] = g;
    p[2] = r;
    p[3] = 0;
}

static bool near(int a, int b, int tol) {
    return abs(a - b) <= tol;
}

/* Top half red, bottom half blue; poison in the stride padding must never show up. */
static void test_convert(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh) {
    const uint32_t stride = sw * 4u + 64u;
    uint8_t *src = malloc((size_t)stride * sh);
    uint8_t *dst = malloc((size_t)(dw + 8u) * dh * 2u);
    CHECK(src && dst);
    memset(src, 0xa5, (size_t)stride * sh);
    for (uint32_t y = 0; y < sh; y++) {
        for (uint32_t x = 0; x < sw; x++) {
            put_px(src + (size_t)y * stride + x * 4u, y < sh / 2u ? 255 : 0, 0, y < sh / 2u ? 0 : 255);
        }
    }
    const int strides[3] = {(int)dw + 8, (int)dw / 2 + 4, (int)dw / 2 + 4};
    uint8_t *planes[3] = {dst, dst + (size_t)strides[0] * dh, NULL};
    planes[2] = planes[1] + (size_t)strides[1] * (dh / 2u);

    tr_i420_converter_t conv;
    memset(&conv, 0, sizeof(conv));
    /* BT.709 limited range: red = 63/102/240, blue = 32/240/118 */
    const int red[3] = {63, 102, 240}, blue[3] = {32, 240, 118};
    for (int pass = 0; pass < 3; pass++) {
        tr_frame_t f = make_frame(src, sw, sh, stride);
        const int *top = red, *bottom = blue;
        if (pass == 1) {
            f.y_invert = true;
            top = blue;
            bottom = red;
        } else if (pass == 2) {
            f.drm_format = FMT_XBGR; /* same bytes, R and B swapped */
            top = blue;
            bottom = red;
        }
        CHECK(tr_i420_convert(&conv, &f, dw, dh, planes, strides) == 0);
        for (int c = 0; c < 3; c++) {
            const uint32_t pw = c ? dw / 2u : dw, ph = c ? dh / 2u : dh;
            for (uint32_t y = 0; y < ph; y++) {
                if (y + 1u >= ph / 2u && y <= ph / 2u + 1u) continue; /* blended edge */
                const int want = y < ph / 2u ? top[c] : bottom[c];
                for (uint32_t x = 0; x < pw; x++) {
                    CHECK(near(planes[c][(size_t)y * (size_t)strides[c] + x], want, 2));
                }
            }
        }
    }
    tr_i420_converter_free(&conv);
    free(src);
    free(dst);
}

/* Downscaling must average, not skip, source pixels: 1px stripes become mid-grey. */
static void test_convert_averages(void) {
    enum { SW = 64, SH = 32 };
    uint8_t src[SW * SH * 4], y[32 * 16], u[16 * 8], v[16 * 8];
    for (int i = 0; i < SW * SH; i++) {
        const uint8_t l = (i % SW) & 1 ? 255 : 0;
        put_px(src + i * 4, l, l, l);
    }
    uint8_t *planes[3] = {y, u, v};
    const int strides[3] = {32, 16, 16};
    tr_i420_converter_t conv;
    memset(&conv, 0, sizeof(conv));
    tr_frame_t f = make_frame(src, SW, SH, SW * 4);
    f.drm_format = FMT_ARGB;
    CHECK(tr_i420_convert(&conv, &f, 32, 16, planes, strides) == 0);
    for (int i = 0; i < 32 * 16; i++) CHECK(near(y[i], 126, 2));
    for (int i = 0; i < 16 * 8; i++) CHECK(near(u[i], 128, 1) && near(v[i], 128, 1));

    /* Rejected input */
    f.drm_format = 0x30335258u; /* XR30: 10-bit */
    CHECK(tr_i420_convert(&conv, &f, 32, 16, planes, strides) == -1);
    f.drm_format = FMT_ARGB;
    f.shm_size--;
    CHECK(tr_i420_convert(&conv, &f, 32, 16, planes, strides) == -1);
    f.shm_size++;
    f.stride = SW * 4 - 4;
    CHECK(tr_i420_convert(&conv, &f, 32, 16, planes, strides) == -1);
    tr_i420_converter_free(&conv);
}

static void fill_noise(uint8_t *p, size_t n, uint32_t seed) {
    for (size_t i = 0; i < n; i++) {
        seed = seed * 1664525u + 1013904223u;
        p[i] = (uint8_t)(seed >> 24);
    }
}

static tr_encoder_cfg_t make_cfg(uint32_t w, uint32_t h, uint32_t fps) {
    tr_encoder_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec            = TR_CODEC_H264;
    cfg.width            = w;
    cfg.height           = h;
    cfg.fps              = fps;
    cfg.bitrate_bps      = 4000000;
    cfg.h264_profile_idc = 100;
    return cfg;
}

static void test_stream(void) {
    enum { W = 640, H = 360 };
    const size_t size = (size_t)W * H * 4;
    uint8_t *px = malloc(size);
    CHECK(px);
    sink_t s;
    memset(&s, 0, sizeof(s));
    tr_encoder_cfg_t cfg = make_cfg(W, H, 30);
    void *enc = tr_x264_create(&cfg, on_packet, &s);
    CHECK(enc);

    tr_frame_t f = make_frame(px, W, H, W * 4);
    int64_t pts = 1000000;

    /* DMA-BUF is refused so the host falls back to SHM; the first SHM frame is still an IDR. */
    tr_frame_t dma = f;
    dma.is_dmabuf = true;
    dma.shm_data  = NULL;
    CHECK(tr_x264_encode(enc, &dma, true) != 0);
    CHECK(s.packets == 0);

    /* Every frame comes out at once, with its own timestamp; only the first is a keyframe. */
    for (int i = 0; i < 10; i++, pts += FRAME_US) {
        memset(px, i * 20, size);
        f.pts_us = pts;
        CHECK(tr_x264_encode(enc, &f, false) == 0);
        CHECK(s.packets == i + 1);
        CHECK(s.last_pts == pts);
        CHECK(s.last_key == (i == 0));
        CHECK(!s.has_other);
        if (i == 0) CHECK(s.has_sps && s.has_pps && s.has_idr && !s.has_p && s.profile_idc == 66);
        else CHECK(!s.has_sps && !s.has_idr && s.has_p);
    }

    /* Forced keyframe carries its own parameter sets. */
    f.pts_us = pts;
    CHECK(tr_x264_encode(enc, &f, true) == 0);
    CHECK(s.last_key && s.has_sps && s.has_pps && s.has_idr);
    pts += FRAME_US;

    /* Bitrate changes take effect: noise cannot be compressed below the target. */
    size_t sizes[2];
    const uint32_t rates[2] = {8000000, 1000000};
    for (int r = 0; r < 2; r++) {
        CHECK(tr_x264_set_bitrate(enc, rates[r]) == 0);
        for (int i = 0; i < 60; i++, pts += FRAME_US) {
            if (i == 30) s.bytes = 0;
            fill_noise(px, size, (uint32_t)(r * 100 + i + 1));
            f.pts_us = pts;
            CHECK(tr_x264_encode(enc, &f, false) == 0);
        }
        sizes[r] = s.bytes;
    }
    CHECK(sizes[0] > 3u * sizes[1]);
    CHECK(tr_x264_set_bitrate(enc, 0) != 0);

    /* 60 fps input leaves at 30 fps, and a keyframe request is never dropped with a frame. */
    memset(px, 0, size);
    pts += 1000000;
    int before = s.packets;
    for (int i = 0; i < 120; i++, pts += 16667) {
        f.pts_us = pts;
        CHECK(tr_x264_encode(enc, &f, false) == 0);
    }
    CHECK(near(s.packets - before, 60, 2));
    for (int i = 0; i < 4; i++, pts += 1000) {
        f.pts_us = pts;
        before = s.packets;
        CHECK(tr_x264_encode(enc, &f, true) == 0);
        CHECK(s.packets == before + 1 && s.last_key);
    }
    tr_x264_destroy(enc);
    free(px);
}

static void test_limits(void) {
    static const uint32_t sizes[][2] = {
        {3840, 2160}, {1920, 1080}, {1920, 1200}, {1080, 1920}, {3440, 1440}, {1366, 768}, {800, 600},
    };
    sink_t s;
    memset(&s, 0, sizeof(s));
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        tr_encoder_cfg_t cfg = make_cfg(sizes[i][0], sizes[i][1], 120);
        void *enc = tr_x264_create(&cfg, on_packet, &s);
        CHECK(enc);
        uint32_t w = 0, h = 0;
        tr_x264_output_size(enc, &w, &h);
        CHECK(w <= 1280 && h <= 1280 && !(w & 1) && !(h & 1));
        CHECK(((w + 15) / 16) * ((h + 15) / 16) <= 3600);
        const double in = (double)cfg.width / cfg.height, out = (double)w / h;
        CHECK(out / in > 0.99 && out / in < 1.01);
        if (cfg.width == 1920 && cfg.height == 1080) CHECK(w == 1280 && h == 720);
        if (cfg.width == 800) CHECK(w == 800 && h == 600);
        tr_x264_destroy(enc);
    }
    tr_encoder_cfg_t hevc = make_cfg(1280, 720, 30);
    hevc.codec = TR_CODEC_HEVC;
    CHECK(tr_x264_create(&hevc, on_packet, &s) == NULL);
    CHECK(!tr_x264_supports_hevc());
}

/* The public API must reach the backend on machines without hardware encoders. */
static void test_dispatch(void) {
    tr_encoder_probe_t probe;
    tr_encoder_probe(&probe);
    if (!tr_encoder_is_software_only()) {
        printf("hardware encoder present (%s): dispatch test skipped\n", probe.backend);
        return;
    }
    CHECK(strcmp(probe.backend, "x264") == 0 && probe.h264 && !probe.hevc);
    CHECK(!tr_encoder_supports_hevc());
    sink_t s;
    memset(&s, 0, sizeof(s));
    tr_encoder_cfg_t cfg = make_cfg(1920, 1080, 60);
    tr_encoder_t *enc = tr_encoder_create(&cfg, on_packet, &s);
    CHECK(enc);
    CHECK(strcmp(tr_encoder_backend_name(enc), "x264_h264") == 0);
    /* The host keys the 30 fps cap and SHM capture off this; it must agree with the probe. */
    CHECK(tr_encoder_is_software(enc));
    CHECK(!tr_encoder_is_software(NULL));
    uint32_t w = 0, h = 0;
    tr_encoder_output_size(enc, &w, &h);
    CHECK(w == 1280 && h == 720);
    tr_encoder_destroy(enc);
}

int main(void) {
    test_convert(64, 64, 64, 64);
    test_convert(192, 108, 128, 72);
    test_convert(400, 300, 100, 76);
    test_convert_averages();
    test_stream();
    test_limits();
    test_dispatch();
    printf("test_encoder_x264: ok\n");
    return 0;
}
