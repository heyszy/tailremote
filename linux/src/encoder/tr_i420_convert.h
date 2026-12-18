#pragma once

#include "tr_capture.h"

#include <stdbool.h>
#include <stdint.h>

/* One resampling axis: output i averages count[i] source samples from start[i],
 * weighted by weights[i * max_taps ...], which always sum to 256. */
typedef struct {
    uint32_t *start;
    uint32_t *count;
    uint16_t *weights;
    uint32_t  max_taps;
} tr_i420_axis_t;

/* Cached tables and scratch rows. Zero-initialise before first use. */
typedef struct {
    uint32_t       src_w, src_h, dst_w, dst_h;
    tr_i420_axis_t ax, ay;
    uint16_t      *acc;     /* src_w * 4 vertical accumulator */
    uint8_t       *mixed;   /* src_w * 4 vertically filtered row */
    uint8_t       *rows[2]; /* dst_w * 4 scaled rows */
} tr_i420_converter_t;

/* True for XRGB8888 / ARGB8888 / XBGR8888 / ABGR8888. */
bool tr_i420_format_supported(uint32_t drm_format);

/* Convert an SHM 32-bit RGB frame to BT.709 limited-range I420, area-averaging
 * it to dst_w x dst_h (both even) when the size differs. Honours frame->stride
 * and frame->y_invert. Returns 0 on success, -1 on bad input or no memory. */
int tr_i420_convert(tr_i420_converter_t *c, const tr_frame_t *frame,
                    uint32_t dst_w, uint32_t dst_h,
                    uint8_t *const planes[3], const int strides[3]);

void tr_i420_converter_free(tr_i420_converter_t *c);
