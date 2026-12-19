#include "encoder/tr_vaapi_internal.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            abort();                                                           \
        }                                                                      \
    } while (0)

typedef struct {
    VAEncSequenceParameterBufferHEVC seq;
    bool                             has_seq;
    VAEncPictureParameterBufferHEVC  pic;
    bool                             has_pic;
    VAEncSliceParameterBufferHEVC    slice;
    bool                             has_slice;
    uint8_t                          packed_seq[512];
    size_t                           packed_seq_len;
    uint8_t                          packed_pps[128];
    size_t                           packed_pps_len;
    VAEncPackedHeaderType            last_packed_type;
    bool                             expect_packed_data;
    VABufferID                       next_id;
} mock_va_t;

static mock_va_t g_mock;

static VAStatus mock_vaCreateBuffer(VADisplay dpy, VAContextID ctx,
                                    VABufferType type, unsigned int size,
                                    unsigned int num_elements, void *data,
                                    VABufferID *buf_id) {
    (void)dpy;
    (void)ctx;
    (void)num_elements;
    *buf_id = ++g_mock.next_id;
    if (type == VAEncSequenceParameterBufferType && size == sizeof(g_mock.seq)) {
        memcpy(&g_mock.seq, data, sizeof(g_mock.seq));
        g_mock.has_seq = true;
    } else if (type == VAEncPictureParameterBufferType && size == sizeof(g_mock.pic)) {
        memcpy(&g_mock.pic, data, sizeof(g_mock.pic));
        g_mock.has_pic = true;
    } else if (type == VAEncSliceParameterBufferType && size == sizeof(g_mock.slice)) {
        memcpy(&g_mock.slice, data, sizeof(g_mock.slice));
        g_mock.has_slice = true;
    } else if (type == VAEncPackedHeaderParameterBufferType &&
               size == sizeof(VAEncPackedHeaderParameterBuffer)) {
        const VAEncPackedHeaderParameterBuffer *hdr =
            (const VAEncPackedHeaderParameterBuffer *)data;
        g_mock.last_packed_type   = hdr->type;
        g_mock.expect_packed_data = true;
    } else if (type == VAEncPackedHeaderDataBufferType && g_mock.expect_packed_data) {
        if (g_mock.last_packed_type == VAEncPackedHeaderSequence &&
            size <= sizeof(g_mock.packed_seq)) {
            memcpy(g_mock.packed_seq, data, size);
            g_mock.packed_seq_len = size;
        } else if (g_mock.last_packed_type == VAEncPackedHeaderPicture &&
                   size <= sizeof(g_mock.packed_pps)) {
            memcpy(g_mock.packed_pps, data, size);
            g_mock.packed_pps_len = size;
        }
        g_mock.expect_packed_data = false;
    }
    return VA_STATUS_SUCCESS;
}

typedef struct {
    uint8_t buf[512];
    size_t  len;
    size_t  bit_pos;
} rbsp_reader_t;

static void rbsp_from_nal_hdr(const uint8_t *nal, size_t nal_len, size_t hdr_len, rbsp_reader_t *r) {
    memset(r, 0, sizeof(*r));
    CHECK(nal_len > hdr_len);
    int zeros = 0;
    for (size_t i = hdr_len; i < nal_len && r->len < sizeof(r->buf); i++) {
        uint8_t b = nal[i];
        if (zeros == 2 && b == 0x03U) {
            zeros = 0;
            continue;
        }
        r->buf[r->len++] = b;
        zeros = (b == 0x00U) ? (zeros + 1) : 0;
    }
}

static void rbsp_from_nal(const uint8_t *nal, size_t nal_len, rbsp_reader_t *r) {
    rbsp_from_nal_hdr(nal, nal_len, 2U, r);
}

static uint32_t rbsp_u(rbsp_reader_t *r, int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        CHECK(r->bit_pos < r->len * 8U);
        uint32_t bit = (r->buf[r->bit_pos >> 3] >> (7U - (r->bit_pos & 7U))) & 1U;
        r->bit_pos++;
        v = (v << 1) | bit;
    }
    return v;
}

static uint32_t rbsp_ue(rbsp_reader_t *r) {
    int lz = 0;
    while (rbsp_u(r, 1) == 0U) {
        lz++;
        CHECK(lz < 31);
    }
    if (lz == 0) {
        return 0U;
    }
    return ((1U << lz) - 1U) + rbsp_u(r, lz);
}

static int32_t rbsp_se(rbsp_reader_t *r) {
    uint32_t c = rbsp_ue(r);
    return (c & 1U) ? (int32_t)((c + 1U) >> 1) : -(int32_t)(c >> 1);
}

static const uint8_t *find_hevc_nal(const uint8_t *buf, size_t len, uint8_t nal_type,
                                    size_t *out_len) {
    for (size_t i = 0; i + 5U < len; i++) {
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1) {
            size_t start = i + 4U;
            uint8_t t = (uint8_t)((buf[start] >> 1) & 0x3FU);
            size_t end = len;
            for (size_t j = start + 2U; j + 3U < len; j++) {
                if (buf[j] == 0 && buf[j + 1] == 0 && buf[j + 2] == 0 && buf[j + 3] == 1) {
                    end = j;
                    break;
                }
            }
            if (t == nal_type) {
                *out_len = end - start;
                return buf + start;
            }
        }
    }
    return NULL;
}

static void parse_sps_geom(const uint8_t *sps_nal, size_t sps_len,
                           uint32_t *out_min_cb_m3, uint32_t *out_diff_cb,
                           uint32_t *out_min_tb_m2, uint32_t *out_diff_tb,
                           uint32_t *out_depth_inter, uint32_t *out_depth_intra) {
    rbsp_reader_t r;
    rbsp_from_nal(sps_nal, sps_len, &r);
    (void)rbsp_u(&r, 4); /* sps_video_parameter_set_id */
    (void)rbsp_u(&r, 3); /* sps_max_sub_layers_minus1 */
    (void)rbsp_u(&r, 1); /* sps_temporal_id_nesting_flag */
    /* profile_tier_level(1, 0): 12 bytes = 96 bits */
    for (int i = 0; i < 12; i++) {
        (void)rbsp_u(&r, 8);
    }
    (void)rbsp_ue(&r); /* sps_seq_parameter_set_id */
    (void)rbsp_ue(&r); /* chroma_format_idc */
    (void)rbsp_ue(&r); /* pic_width_in_luma_samples */
    (void)rbsp_ue(&r); /* pic_height_in_luma_samples */
    if (rbsp_u(&r, 1) != 0U) {
        (void)rbsp_ue(&r);
        (void)rbsp_ue(&r);
        (void)rbsp_ue(&r);
        (void)rbsp_ue(&r);
    }
    (void)rbsp_ue(&r); /* bit_depth_luma_minus8 */
    (void)rbsp_ue(&r); /* bit_depth_chroma_minus8 */
    (void)rbsp_ue(&r); /* log2_max_pic_order_cnt_lsb_minus4 */
    (void)rbsp_u(&r, 1);
    (void)rbsp_ue(&r);
    (void)rbsp_ue(&r);
    (void)rbsp_ue(&r);
    *out_min_cb_m3   = rbsp_ue(&r);
    *out_diff_cb     = rbsp_ue(&r);
    *out_min_tb_m2   = rbsp_ue(&r);
    *out_diff_tb     = rbsp_ue(&r);
    *out_depth_inter = rbsp_ue(&r);
    *out_depth_intra = rbsp_ue(&r);

    CHECK(rbsp_u(&r, 1) == 0U); /* scaling_list_enabled_flag */
    (void)rbsp_u(&r, 1);        /* amp_enabled_flag */
    (void)rbsp_u(&r, 1);        /* sample_adaptive_offset_enabled_flag */
    CHECK(rbsp_u(&r, 1) == 0U); /* pcm_enabled_flag */
    uint32_t num_rps = rbsp_ue(&r);
    CHECK(num_rps == 1U);
    uint32_t num_neg = rbsp_ue(&r);
    uint32_t num_pos = rbsp_ue(&r);
    for (uint32_t i = 0; i < num_neg + num_pos; i++) {
        (void)rbsp_ue(&r);
        (void)rbsp_u(&r, 1);
    }
    CHECK(rbsp_u(&r, 1) == 0U); /* long_term_ref_pics_present_flag */
    (void)rbsp_u(&r, 1);        /* sps_temporal_mvp_enabled_flag */
    (void)rbsp_u(&r, 1);        /* strong_intra_smoothing_enabled_flag */

    CHECK(rbsp_u(&r, 1) == 1U); /* vui_parameters_present_flag */
    CHECK(rbsp_u(&r, 1) == 0U); /* aspect_ratio_info_present_flag */
    CHECK(rbsp_u(&r, 1) == 0U); /* overscan_info_present_flag */
    CHECK(rbsp_u(&r, 1) == 1U); /* video_signal_type_present_flag */
    CHECK(rbsp_u(&r, 3) == 5U); /* video_format */
    CHECK(rbsp_u(&r, 1) == 0U); /* video_full_range_flag = limited */
    CHECK(rbsp_u(&r, 1) == 1U); /* colour_description_present_flag */
    CHECK(rbsp_u(&r, 8) == 1U); /* colour_primaries = BT.709 */
    CHECK(rbsp_u(&r, 8) == 13U); /* transfer_characteristics = sRGB */
    CHECK(rbsp_u(&r, 8) == 1U); /* matrix_coefficients = BT.709 */
}

static void check_h264_sps_vui(VAProfile profile) {
    memset(&g_mock, 0, sizeof(g_mock));
    tr_vaapi_ctx_t enc;
    memset(&enc, 0, sizeof(enc));
    enc.libs.vaCreateBuffer = mock_vaCreateBuffer;
    enc.codec               = TR_CODEC_H264;
    enc.va_profile          = profile;
    enc.va_entrypoint       = VAEntrypointEncSlice;
    enc.rc_mode             = VA_RC_CBR;
    enc.packed_hdr_caps     = VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE;
    enc.enc_w               = 1920;
    enc.enc_h               = 1080;
    enc.aligned_w           = 1920;
    enc.aligned_h           = 1088;
    enc.fps                 = 60;
    enc.bitrate_bps         = 8000000;
    enc.level_idc           = 42;

    VABufferID bufs[16];
    int nbufs = 0;
    CHECK(tr_vaapi_build_h264_buffers(&enc, true, bufs, &nbufs, 16) == 0);
    CHECK(g_mock.packed_seq_len > 5U);
    CHECK(g_mock.packed_seq[0] == 0 && g_mock.packed_seq[1] == 0 &&
          g_mock.packed_seq[2] == 0 && g_mock.packed_seq[3] == 1);
    CHECK((g_mock.packed_seq[4] & 0x1FU) == 7U);

    rbsp_reader_t r;
    rbsp_from_nal_hdr(g_mock.packed_seq + 4U, g_mock.packed_seq_len - 4U, 1U, &r);
    uint32_t profile_idc = rbsp_u(&r, 8);
    (void)rbsp_u(&r, 8); /* constraint flags + reserved */
    (void)rbsp_u(&r, 8); /* level_idc */
    (void)rbsp_ue(&r);   /* seq_parameter_set_id */
    if (profile_idc == 100U) {
        (void)rbsp_ue(&r);          /* chroma_format_idc */
        (void)rbsp_ue(&r);          /* bit_depth_luma_minus8 */
        (void)rbsp_ue(&r);          /* bit_depth_chroma_minus8 */
        (void)rbsp_u(&r, 1);        /* qpprime_y_zero_transform_bypass_flag */
        CHECK(rbsp_u(&r, 1) == 0U); /* seq_scaling_matrix_present_flag */
    }
    (void)rbsp_ue(&r);              /* log2_max_frame_num_minus4 */
    CHECK(rbsp_ue(&r) == 0U);       /* pic_order_cnt_type */
    (void)rbsp_ue(&r);              /* log2_max_pic_order_cnt_lsb_minus4 */
    (void)rbsp_ue(&r);              /* max_num_ref_frames */
    (void)rbsp_u(&r, 1);            /* gaps_in_frame_num_value_allowed_flag */
    (void)rbsp_ue(&r);              /* pic_width_in_mbs_minus1 */
    (void)rbsp_ue(&r);              /* pic_height_in_map_units_minus1 */
    CHECK(rbsp_u(&r, 1) == 1U);     /* frame_mbs_only_flag */
    (void)rbsp_u(&r, 1);            /* direct_8x8_inference_flag */
    if (rbsp_u(&r, 1) != 0U) {
        (void)rbsp_ue(&r);
        (void)rbsp_ue(&r);
        (void)rbsp_ue(&r);
        (void)rbsp_ue(&r);
    }
    CHECK(rbsp_u(&r, 1) == 1U);     /* vui_parameters_present_flag */
    CHECK(rbsp_u(&r, 1) == 0U);     /* aspect_ratio_info_present_flag */
    CHECK(rbsp_u(&r, 1) == 0U);     /* overscan_info_present_flag */
    CHECK(rbsp_u(&r, 1) == 1U);     /* video_signal_type_present_flag */
    CHECK(rbsp_u(&r, 3) == 5U);     /* video_format */
    CHECK(rbsp_u(&r, 1) == 0U);     /* video_full_range_flag = limited */
    CHECK(rbsp_u(&r, 1) == 1U);     /* colour_description_present_flag */
    CHECK(rbsp_u(&r, 8) == 1U);     /* colour_primaries = BT.709 */
    CHECK(rbsp_u(&r, 8) == 13U);    /* transfer_characteristics = sRGB */
    CHECK(rbsp_u(&r, 8) == 1U);     /* matrix_coefficients = BT.709 */
}

static uint32_t parse_pps_diff_cu_qp_delta_depth(const uint8_t *pps_nal, size_t pps_len) {
    rbsp_reader_t r;
    rbsp_from_nal(pps_nal, pps_len, &r);
    (void)rbsp_ue(&r);   /* pps_pic_parameter_set_id */
    (void)rbsp_ue(&r);   /* pps_seq_parameter_set_id */
    (void)rbsp_u(&r, 1); /* dependent_slice_segments_enabled_flag */
    (void)rbsp_u(&r, 1); /* output_flag_present_flag */
    (void)rbsp_u(&r, 3); /* num_extra_slice_header_bits */
    (void)rbsp_u(&r, 1); /* sign_data_hiding_enabled_flag */
    (void)rbsp_u(&r, 1); /* cabac_init_present_flag */
    (void)rbsp_ue(&r);   /* num_ref_idx_l0_default_active_minus1 */
    (void)rbsp_ue(&r);   /* num_ref_idx_l1_default_active_minus1 */
    (void)rbsp_se(&r);   /* init_qp_minus26 */
    (void)rbsp_u(&r, 1); /* constrained_intra_pred_flag */
    (void)rbsp_u(&r, 1); /* transform_skip_enabled_flag */
    uint32_t enabled = rbsp_u(&r, 1);
    CHECK(enabled == 1U);
    return rbsp_ue(&r);
}

static void check_default_geom(const tr_vaapi_hevc_geom_t *g) {
    CHECK(g->ctu_log2 == 6U && g->ctu_size == 64U && g->min_cb_size == 8U);
    CHECK(g->log2_min_luma_cb_size_minus3 == 0U && g->log2_diff_max_min_luma_cb_size == 3U);
    CHECK(g->log2_min_luma_tb_size_minus2 == 0U && g->log2_diff_max_min_luma_tb_size == 3U);
    CHECK(g->max_transform_hierarchy_depth_inter == 2U);
    CHECK(g->max_transform_hierarchy_depth_intra == 2U);
    CHECK(g->diff_cu_qp_delta_depth == 3U);
}

static void check_ctu32_geom(const tr_vaapi_hevc_geom_t *g) {
    CHECK(g->ctu_log2 == 5U && g->ctu_size == 32U && g->min_cb_size == 8U);
    CHECK(g->log2_min_luma_cb_size_minus3 == 0U && g->log2_diff_max_min_luma_cb_size == 2U);
    CHECK(g->log2_min_luma_tb_size_minus2 == 0U && g->log2_diff_max_min_luma_tb_size == 3U);
    CHECK(g->max_transform_hierarchy_depth_inter == 2U);
    CHECK(g->max_transform_hierarchy_depth_intra == 2U);
    CHECK(g->diff_cu_qp_delta_depth == 2U);
}

static const char *kVendorIntelIhd  = "Intel iHD driver for Intel(R) Gen Graphics - 26.3.5 ()";
static const char *kVendorIntelI965 = "Intel i965 driver for Intel(R) Kaby Lake - 2.4.1";
static const char *kVendorAmdMesa   = "Mesa Gallium driver 24.2.0 for AMD Radeon Graphics (radeonsi)";

static void test_select_geom(void) {
    tr_vaapi_hevc_geom_t g;

    /* Fallback matrix on VA_ATTRIB_NOT_SUPPORTED and 0 */
    tr_vaapi_hevc_select_geom(VA_ATTRIB_NOT_SUPPORTED, VAEntrypointEncSlice, NULL, &g);
    check_default_geom(&g);

    tr_vaapi_hevc_select_geom(0U, VAEntrypointEncSlice, "", &g);
    check_default_geom(&g);

    tr_vaapi_hevc_select_geom(VA_ATTRIB_NOT_SUPPORTED, VAEntrypointEncSlice, kVendorAmdMesa, &g);
    check_default_geom(&g);

    tr_vaapi_hevc_select_geom(VA_ATTRIB_NOT_SUPPORTED, VAEntrypointEncSliceLP, kVendorIntelIhd, &g);
    check_default_geom(&g);

    tr_vaapi_hevc_select_geom(VA_ATTRIB_NOT_SUPPORTED, VAEntrypointEncSlice, kVendorIntelIhd, &g);
    check_ctu32_geom(&g);

    tr_vaapi_hevc_select_geom(0U, VAEntrypointEncSlice, kVendorIntelI965, &g);
    check_ctu32_geom(&g);

    /* Explicit 32px CTU */
    VAConfigAttribValEncHEVCBlockSizes gen9;
    gen9.value = 0;
    gen9.bits.log2_max_coding_tree_block_size_minus3    = 2; /* 32 */
    gen9.bits.log2_min_coding_tree_block_size_minus3    = 2; /* 32 */
    gen9.bits.log2_min_luma_coding_block_size_minus3    = 0; /* 8 */
    gen9.bits.log2_max_luma_transform_block_size_minus2 = 3; /* 32 */
    gen9.bits.log2_min_luma_transform_block_size_minus2 = 0; /* 4 */
    gen9.bits.max_max_transform_hierarchy_depth_inter   = 2;
    gen9.bits.min_max_transform_hierarchy_depth_inter   = 0;
    gen9.bits.max_max_transform_hierarchy_depth_intra   = 2;
    gen9.bits.min_max_transform_hierarchy_depth_intra   = 0;
    tr_vaapi_hevc_select_geom(gen9.value, VAEntrypointEncSlice, kVendorIntelIhd, &g);
    check_ctu32_geom(&g);

    /* Explicit 64px CTU remains authoritative even for Intel EncSlice */
    VAConfigAttribValEncHEVCBlockSizes modern = gen9;
    modern.bits.log2_max_coding_tree_block_size_minus3 = 3; /* 64 */
    modern.bits.log2_min_coding_tree_block_size_minus3 = 1; /* 16 */
    tr_vaapi_hevc_select_geom(modern.value, VAEntrypointEncSlice, kVendorIntelIhd, &g);
    CHECK(g.ctu_log2 == 6U && g.ctu_size == 64U && g.diff_cu_qp_delta_depth == 3U);

    /* High min TB lower bound: 32px CTU, 8px min CB, 8..32px TB -> raises min CB to 16px */
    VAConfigAttribValEncHEVCBlockSizes min_tb8 = gen9;
    min_tb8.bits.log2_min_luma_transform_block_size_minus2 = 1; /* 8 */
    tr_vaapi_hevc_select_geom(min_tb8.value, VAEntrypointEncSlice, kVendorIntelIhd, &g);
    CHECK(g.ctu_log2 == 5U && g.ctu_size == 32U && g.min_cb_size == 16U);
    CHECK(g.log2_min_luma_cb_size_minus3 == 1U && g.log2_diff_max_min_luma_cb_size == 1U);
    CHECK(g.log2_min_luma_tb_size_minus2 == 1U && g.log2_diff_max_min_luma_tb_size == 2U);
    CHECK(g.max_transform_hierarchy_depth_inter == 2U);
    CHECK(g.max_transform_hierarchy_depth_intra == 2U);
    CHECK(g.diff_cu_qp_delta_depth == 1U);

    /* Constrained driver: 16px CTU, intra depth max 1, max_tb clamped to 16px */
    VAConfigAttribValEncHEVCBlockSizes tight;
    tight.value = 0;
    tight.bits.log2_max_coding_tree_block_size_minus3    = 1; /* 16 */
    tight.bits.log2_min_coding_tree_block_size_minus3    = 1; /* 16 */
    tight.bits.log2_min_luma_coding_block_size_minus3    = 0; /* 8 */
    tight.bits.log2_max_luma_transform_block_size_minus2 = 3; /* 32 -> clamped to 16 */
    tight.bits.log2_min_luma_transform_block_size_minus2 = 0; /* 4 */
    tight.bits.max_max_transform_hierarchy_depth_inter   = 3; /* clamped to 4-2 = 2 */
    tight.bits.max_max_transform_hierarchy_depth_intra   = 1;
    tr_vaapi_hevc_select_geom(tight.value, VAEntrypointEncSlice, kVendorAmdMesa, &g);
    CHECK(g.ctu_log2 == 4U && g.ctu_size == 16U && g.min_cb_size == 8U);
    CHECK(g.log2_diff_max_min_luma_cb_size == 1U && g.diff_cu_qp_delta_depth == 1U);
    CHECK(g.log2_diff_max_min_luma_tb_size == 2U); /* 4..16 */
    CHECK(g.max_transform_hierarchy_depth_inter == 2U);
    CHECK(g.max_transform_hierarchy_depth_intra == 1U);

    /* Malformed/contradictory capabilities must fall back safely without underflow */
    VAConfigAttribValEncHEVCBlockSizes bad = gen9;
    bad.bits.log2_max_coding_tree_block_size_minus3 = 0; /* 8px CTU: illegal in HEVC Main */
    tr_vaapi_hevc_select_geom(bad.value, VAEntrypointEncSlice, kVendorAmdMesa, &g);
    check_default_geom(&g);
    tr_vaapi_hevc_select_geom(bad.value, VAEntrypointEncSlice, kVendorIntelIhd, &g);
    check_ctu32_geom(&g);

    bad = gen9;
    bad.bits.log2_min_luma_transform_block_size_minus2 = 3; /* 32px min TB >= 32px CTU */
    tr_vaapi_hevc_select_geom(bad.value, VAEntrypointEncSlice, kVendorAmdMesa, &g);
    check_default_geom(&g);

    bad = gen9;
    bad.bits.log2_min_luma_coding_block_size_minus3 = 3; /* 64px min CB > 32px CTU */
    tr_vaapi_hevc_select_geom(bad.value, VAEntrypointEncSlice, kVendorAmdMesa, &g);
    check_default_geom(&g);

    bad = gen9;
    bad.bits.log2_min_luma_transform_block_size_minus2 = 2; /* 16px min TB */
    bad.bits.log2_max_luma_transform_block_size_minus2 = 1; /* 8px max TB < min TB */
    tr_vaapi_hevc_select_geom(bad.value, VAEntrypointEncSlice, kVendorAmdMesa, &g);
    check_default_geom(&g);
}

static void check_buffers_and_bitstream(uint32_t bs_attr, VAEntrypoint ep, const char *vendor,
                                        uint32_t enc_w, uint32_t enc_h,
                                        uint32_t expect_ctu, uint32_t expect_num_ctu) {
    memset(&g_mock, 0, sizeof(g_mock));
    tr_vaapi_ctx_t enc;
    memset(&enc, 0, sizeof(enc));
    enc.libs.vaCreateBuffer = mock_vaCreateBuffer;
    enc.codec               = TR_CODEC_HEVC;
    enc.va_entrypoint       = ep;
    enc.rc_mode             = VA_RC_CBR;
    enc.packed_hdr_caps     = VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE;
    enc.enc_w               = enc_w;
    enc.enc_h               = enc_h;
    enc.aligned_w           = (enc_w + 15U) & ~15U;
    enc.aligned_h           = (enc_h + 15U) & ~15U;
    enc.fps                 = 60;
    enc.bitrate_bps         = 8000000;
    enc.level_idc           = 123;
    tr_vaapi_hevc_select_geom(bs_attr, ep, vendor, &enc.hevc_geom);

    VABufferID bufs[16];
    int nbufs = 0;
    int rc = tr_vaapi_build_hevc_buffers(&enc, true, bufs, &nbufs, 16);
    CHECK(rc == 0);
    CHECK(g_mock.has_seq && g_mock.has_pic && g_mock.has_slice);
    CHECK(enc.hevc_geom.ctu_size == expect_ctu);
    CHECK(g_mock.slice.num_ctu_in_slice == expect_num_ctu);
    CHECK(g_mock.seq.log2_min_luma_coding_block_size_minus3 == enc.hevc_geom.log2_min_luma_cb_size_minus3);
    CHECK(g_mock.seq.log2_diff_max_min_luma_coding_block_size == enc.hevc_geom.log2_diff_max_min_luma_cb_size);
    CHECK(g_mock.seq.log2_min_transform_block_size_minus2 == enc.hevc_geom.log2_min_luma_tb_size_minus2);
    CHECK(g_mock.seq.log2_diff_max_min_transform_block_size == enc.hevc_geom.log2_diff_max_min_luma_tb_size);
    CHECK(g_mock.seq.max_transform_hierarchy_depth_inter == enc.hevc_geom.max_transform_hierarchy_depth_inter);
    CHECK(g_mock.seq.max_transform_hierarchy_depth_intra == enc.hevc_geom.max_transform_hierarchy_depth_intra);
    CHECK(g_mock.pic.diff_cu_qp_delta_depth == enc.hevc_geom.diff_cu_qp_delta_depth);

    size_t sps_len = 0;
    const uint8_t *sps = find_hevc_nal(g_mock.packed_seq, g_mock.packed_seq_len, 33U, &sps_len);
    CHECK(sps != NULL);
    uint32_t min_cb_m3, diff_cb, min_tb_m2, diff_tb, d_inter, d_intra;
    parse_sps_geom(sps, sps_len, &min_cb_m3, &diff_cb, &min_tb_m2, &diff_tb, &d_inter, &d_intra);
    CHECK(min_cb_m3 == g_mock.seq.log2_min_luma_coding_block_size_minus3);
    CHECK(diff_cb == g_mock.seq.log2_diff_max_min_luma_coding_block_size);
    CHECK(min_tb_m2 == g_mock.seq.log2_min_transform_block_size_minus2);
    CHECK(diff_tb == g_mock.seq.log2_diff_max_min_transform_block_size);
    CHECK(d_inter == g_mock.seq.max_transform_hierarchy_depth_inter);
    CHECK(d_intra == g_mock.seq.max_transform_hierarchy_depth_intra);

    size_t pps_len = 0;
    const uint8_t *pps = find_hevc_nal(g_mock.packed_pps, g_mock.packed_pps_len, 34U, &pps_len);
    CHECK(pps != NULL);
    uint32_t pps_diff_qp = parse_pps_diff_cu_qp_delta_depth(pps, pps_len);
    CHECK(pps_diff_qp == g_mock.pic.diff_cu_qp_delta_depth);
}

int main(void) {
    test_select_geom();

    VAConfigAttribValEncHEVCBlockSizes gen9;
    gen9.value = 0;
    gen9.bits.log2_max_coding_tree_block_size_minus3    = 2; /* 32 */
    gen9.bits.log2_min_coding_tree_block_size_minus3    = 2; /* 32 */
    gen9.bits.log2_min_luma_coding_block_size_minus3    = 0; /* 8 */
    gen9.bits.log2_max_luma_transform_block_size_minus2 = 3; /* 32 */
    gen9.bits.log2_min_luma_transform_block_size_minus2 = 0; /* 4 */
    gen9.bits.max_max_transform_hierarchy_depth_inter   = 2;
    gen9.bits.max_max_transform_hierarchy_depth_intra   = 2;

    check_buffers_and_bitstream(gen9.value, VAEntrypointEncSlice, kVendorIntelIhd, 1280, 720, 32, 920);
    check_buffers_and_bitstream(gen9.value, VAEntrypointEncSlice, kVendorIntelIhd, 1920, 1080, 32, 2040);
    check_buffers_and_bitstream(gen9.value, VAEntrypointEncSlice, kVendorIntelIhd, 1920, 1088, 32, 2040);
    check_buffers_and_bitstream(gen9.value, VAEntrypointEncSlice, kVendorIntelIhd, 3024, 1964, 32, 5890);

    check_buffers_and_bitstream(VA_ATTRIB_NOT_SUPPORTED, VAEntrypointEncSlice, kVendorIntelIhd, 1280, 720, 32, 920);
    check_buffers_and_bitstream(VA_ATTRIB_NOT_SUPPORTED, VAEntrypointEncSlice, kVendorIntelIhd, 1920, 1080, 32, 2040);
    check_buffers_and_bitstream(VA_ATTRIB_NOT_SUPPORTED, VAEntrypointEncSlice, kVendorIntelIhd, 1920, 1088, 32, 2040);
    check_buffers_and_bitstream(VA_ATTRIB_NOT_SUPPORTED, VAEntrypointEncSlice, kVendorIntelIhd, 3024, 1964, 32, 5890);

    check_buffers_and_bitstream(VA_ATTRIB_NOT_SUPPORTED, VAEntrypointEncSliceLP, kVendorIntelIhd, 1280, 720, 64, 240);
    check_buffers_and_bitstream(VA_ATTRIB_NOT_SUPPORTED, VAEntrypointEncSliceLP, kVendorIntelIhd, 1920, 1080, 64, 510);
    check_buffers_and_bitstream(VA_ATTRIB_NOT_SUPPORTED, VAEntrypointEncSliceLP, kVendorIntelIhd, 1920, 1088, 64, 510);
    check_buffers_and_bitstream(VA_ATTRIB_NOT_SUPPORTED, VAEntrypointEncSliceLP, kVendorIntelIhd, 3024, 1964, 64, 1488);

    check_buffers_and_bitstream(VA_ATTRIB_NOT_SUPPORTED, VAEntrypointEncSlice, kVendorAmdMesa, 1280, 720, 64, 240);
    check_buffers_and_bitstream(VA_ATTRIB_NOT_SUPPORTED, VAEntrypointEncSlice, kVendorAmdMesa, 1920, 1080, 64, 510);
    check_buffers_and_bitstream(VA_ATTRIB_NOT_SUPPORTED, VAEntrypointEncSlice, kVendorAmdMesa, 1920, 1088, 64, 510);
    check_buffers_and_bitstream(VA_ATTRIB_NOT_SUPPORTED, VAEntrypointEncSlice, kVendorAmdMesa, 3024, 1964, 64, 1488);

    check_h264_sps_vui(VAProfileH264High);
    check_h264_sps_vui(VAProfileH264ConstrainedBaseline);

    puts("test_vaapi_hevc_geom: all checks passed");
    return 0;
}
