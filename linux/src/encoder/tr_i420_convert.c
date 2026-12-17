#include "tr_i420_convert.h"

#include <stdlib.h>
#include <string.h>

#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ARGB8888 TR_FOURCC('A', 'R', '2', '4')
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')

static bool is_rgbx_order(uint32_t drm_format) {
    return drm_format == TR_DRM_FORMAT_ABGR8888 || drm_format == TR_DRM_FORMAT_XBGR8888;
}

bool tr_i420_format_supported(uint32_t drm_format) {
    return is_rgbx_order(drm_format) ||
           drm_format == TR_DRM_FORMAT_ARGB8888 || drm_format == TR_DRM_FORMAT_XRGB8888;
}

static void axis_free(tr_i420_axis_t *a) {
    free(a->start);
    free(a->count);
    free(a->weights);
    memset(a, 0, sizeof(*a));
}

/* Output i covers source span [i * src / dst, (i + 1) * src / dst). */
static bool axis_init(tr_i420_axis_t *a, uint32_t src, uint32_t dst) {
    a->max_taps = src / dst + 2U;
    a->start    = (uint32_t *)malloc((size_t)dst * sizeof(*a->start));
    a->count    = (uint32_t *)malloc((size_t)dst * sizeof(*a->count));
    a->weights  = (uint16_t *)calloc((size_t)dst * a->max_taps, sizeof(*a->weights));
    if (!a->start || !a->count || !a->weights) {
        return false;
    }
    for (uint32_t i = 0; i < dst; i++) {
        /* Positions are in units of 1/dst source samples, so they are exact. */
        uint64_t lo    = (uint64_t)i * src;
        uint64_t hi    = lo + src;
        uint32_t first = (uint32_t)(lo / dst);
        uint32_t last  = (uint32_t)((hi - 1U) / dst);
        uint32_t prev  = 0;
        a->start[i] = first;
        a->count[i] = last - first + 1U;
        for (uint32_t k = first; k <= last; k++) {
            uint64_t end = ((uint64_t)k + 1U) * dst;
            if (end > hi) end = hi;
            /* Rounding the running total keeps each set of weights at exactly 256. */
            uint32_t cum = (uint32_t)(((end - lo) * 256U + src / 2U) / src);
            a->weights[(size_t)i * a->max_taps + (k - first)] = (uint16_t)(cum - prev);
            prev = cum;
        }
    }
    return true;
}

void tr_i420_converter_free(tr_i420_converter_t *c) {
    if (!c) {
        return;
    }
    axis_free(&c->ax);
    axis_free(&c->ay);
    free(c->acc);
    free(c->mixed);
    free(c->rows[0]);
    free(c->rows[1]);
    memset(c, 0, sizeof(*c));
}

static bool converter_prepare(tr_i420_converter_t *c, uint32_t src_w, uint32_t src_h,
                              uint32_t dst_w, uint32_t dst_h) {
    if (c->src_w == src_w && c->src_h == src_h && c->dst_w == dst_w && c->dst_h == dst_h) {
        return true;
    }
    tr_i420_converter_free(c);
    if (src_w != dst_w || src_h != dst_h) {
        c->acc     = (uint16_t *)malloc((size_t)src_w * 4U * sizeof(*c->acc));
        c->mixed   = (uint8_t *)malloc((size_t)src_w * 4U);
        c->rows[0] = (uint8_t *)malloc((size_t)dst_w * 4U);
        c->rows[1] = (uint8_t *)malloc((size_t)dst_w * 4U);
        if (!c->acc || !c->mixed || !c->rows[0] || !c->rows[1] ||
            !axis_init(&c->ax, src_w, dst_w) || !axis_init(&c->ay, src_h, dst_h)) {
            tr_i420_converter_free(c);
            return false;
        }
    }
    c->src_w = src_w;
    c->src_h = src_h;
    c->dst_w = dst_w;
    c->dst_h = dst_h;
    return true;
}

static const uint8_t *source_row(const tr_frame_t *f, uint32_t stride, uint32_t y) {
    return f->shm_data + (size_t)(f->y_invert ? f->height - 1U - y : y) * stride;
}

static void scale_row(tr_i420_converter_t *c, const tr_frame_t *f, uint32_t stride,
                      uint32_t dy, uint8_t *restrict out) {
    const uint32_t  n   = c->src_w * 4U;
    uint16_t *restrict acc = c->acc;
    const uint16_t *wy  = c->ay.weights + (size_t)dy * c->ay.max_taps;

    for (uint32_t k = 0; k < c->ay.count[dy]; k++) {
        const uint8_t *restrict src = source_row(f, stride, c->ay.start[dy] + k);
        const uint16_t w = wy[k];
        if (k == 0) {
            for (uint32_t i = 0; i < n; i++) acc[i] = (uint16_t)(src[i] * w);
        } else {
            for (uint32_t i = 0; i < n; i++) acc[i] = (uint16_t)(acc[i] + src[i] * w);
        }
    }
    uint8_t *restrict mixed = c->mixed;
    for (uint32_t i = 0; i < n; i++) mixed[i] = (uint8_t)((acc[i] + 128U) >> 8);

    for (uint32_t dx = 0; dx < c->dst_w; dx++) {
        const uint8_t  *p  = mixed + (size_t)c->ax.start[dx] * 4U;
        const uint16_t *wx = c->ax.weights + (size_t)dx * c->ax.max_taps;
        uint32_t s0 = 128U, s1 = 128U, s2 = 128U;
        for (uint32_t k = 0; k < c->ax.count[dx]; k++, p += 4) {
            s0 += (uint32_t)p[0] * wx[k];
            s1 += (uint32_t)p[1] * wx[k];
            s2 += (uint32_t)p[2] * wx[k];
        }
        out[dx * 4U]      = (uint8_t)(s0 >> 8);
        out[dx * 4U + 1U] = (uint8_t)(s1 >> 8);
        out[dx * 4U + 2U] = (uint8_t)(s2 >> 8);
        out[dx * 4U + 3U] = 0xff;
    }
}

/* Same BT.709 limited-range coefficients as the VA-API upload path. The results
 * stay inside 16..235 / 16..240 without clamping. */
static inline void luma_row(const uint8_t *restrict src, uint8_t *restrict dst,
                            uint32_t width, int r, int b) {
    for (uint32_t x = 0; x < width; x++) {
        const uint8_t *p = src + (size_t)x * 4U;
        dst[x] = (uint8_t)(((47U * p[r] + 157U * p[1] + 16U * p[b] + 128U) >> 8) + 16U);
    }
}

static inline void chroma_row(const uint8_t *restrict a, const uint8_t *restrict b2,
                              uint8_t *restrict u, uint8_t *restrict v,
                              uint32_t width, int r, int b) {
    for (uint32_t x = 0; x < width / 2U; x++) {
        const uint8_t *p = a + (size_t)x * 8U;
        const uint8_t *q = b2 + (size_t)x * 8U;
        int ra = (p[r] + p[r + 4] + q[r] + q[r + 4] + 2) >> 2;
        int ga = (p[1] + p[5] + q[1] + q[5] + 2) >> 2;
        int ba = (p[b] + p[b + 4] + q[b] + q[b + 4] + 2) >> 2;
        u[x] = (uint8_t)(((-26 * ra - 86 * ga + 112 * ba + 128) >> 8) + 128);
        v[x] = (uint8_t)(((112 * ra - 102 * ga - 10 * ba + 128) >> 8) + 128);
    }
}

int tr_i420_convert(tr_i420_converter_t *c, const tr_frame_t *frame,
                    uint32_t dst_w, uint32_t dst_h,
                    uint8_t *const planes[3], const int strides[3]) {
    if (!c || !frame || frame->is_dmabuf || !frame->shm_data ||
        !tr_i420_format_supported(frame->drm_format) ||
        frame->width == 0 || frame->height == 0 ||
        frame->width > 16384U || frame->height > 16384U ||
        dst_w < 2U || dst_h < 2U || (dst_w & 1U) || (dst_h & 1U)) {
        return -1;
    }
    const uint32_t stride = frame->stride ? frame->stride : frame->width * 4U;
    if (stride < frame->width * 4U ||
        frame->shm_size < (size_t)stride * (frame->height - 1U) + (size_t)frame->width * 4U) {
        return -1;
    }
    if (!converter_prepare(c, frame->width, frame->height, dst_w, dst_h)) {
        return -1;
    }

    const bool scaled = frame->width != dst_w || frame->height != dst_h;
    const bool rgbx   = is_rgbx_order(frame->drm_format);

    for (uint32_t y = 0; y < dst_h; y += 2U) {
        const uint8_t *row[2];
        for (uint32_t i = 0; i < 2U; i++) {
            if (scaled) {
                scale_row(c, frame, stride, y + i, c->rows[i]);
                row[i] = c->rows[i];
            } else {
                row[i] = source_row(frame, stride, y + i);
            }
        }
        uint8_t *dy0 = planes[0] + (size_t)y * (size_t)strides[0];
        uint8_t *dy1 = dy0 + strides[0];
        uint8_t *du  = planes[1] + (size_t)(y / 2U) * (size_t)strides[1];
        uint8_t *dv  = planes[2] + (size_t)(y / 2U) * (size_t)strides[2];
        /* Constant channel offsets let the compiler vectorise both orders. */
        if (rgbx) {
            luma_row(row[0], dy0, dst_w, 0, 2);
            luma_row(row[1], dy1, dst_w, 0, 2);
            chroma_row(row[0], row[1], du, dv, dst_w, 0, 2);
        } else {
            luma_row(row[0], dy0, dst_w, 2, 0);
            luma_row(row[1], dy1, dst_w, 2, 0);
            chroma_row(row[0], row[1], du, dv, dst_w, 2, 0);
        }
    }
    return 0;
}
