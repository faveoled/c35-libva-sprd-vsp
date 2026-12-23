/* SPDX-License-Identifier: MIT */
/*
 * H.264 VA-API stateless -> Annex-B bitstream reconstructor
 *
 * Synthesizes spec-compliant ISO/IEC 14496-10 SPS (NAL 7) and PPS (NAL 8)
 * from VA-API picture/slice/IQ buffers and wraps slice payloads with
 * Annex-B 4-byte start codes (00 00 00 01) for UNISOC VSP IP20.
 */

#ifndef H264_BITSTREAM_H
#define H264_BITSTREAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef H264_BITSTREAM_STANDALONE
/*
 * Minimal ABI-compatible VA-API H.264 typedefs for running host unit tests
 * without system libva headers installed.
 */
typedef uint32_t VASurfaceID;

/*
 * VAProfileH264Baseline is marked deprecated in libva headers, but its ABI
 * value is frozen; reference it numerically so -Werror=deprecated-declarations
 * does not break the build while still accepting the profile.
 */
#define VSP_VA_PROFILE_H264_BASELINE 5

typedef enum {
	VAProfileH264Baseline = 5,
	VAProfileH264Main = 6,
	VAProfileH264High = 7,
	VAProfileH264ConstrainedBaseline = 13,
} VAProfile;

typedef struct _VAPictureH264 {
	VASurfaceID picture_id;
	uint32_t frame_idx;
	uint32_t flags;
	int32_t TopFieldOrderCnt;
	int32_t BottomFieldOrderCnt;
} VAPictureH264;

typedef struct _VAPictureParameterBufferH264 {
	VAPictureH264 CurrPic;
	VAPictureH264 ReferenceFrames[16];
	uint16_t picture_width_in_mbs_minus1;
	uint16_t picture_height_in_mbs_minus1;
	uint8_t bit_depth_luma_minus8;
	uint8_t bit_depth_chroma_minus8;
	uint8_t num_ref_frames;
	union {
		struct {
			uint32_t chroma_format_idc : 2;
			uint32_t residual_colour_transform_flag : 1;
			uint32_t gaps_in_frame_num_value_allowed_flag : 1;
			uint32_t frame_mbs_only_flag : 1;
			uint32_t mb_adaptive_frame_field_flag : 1;
			uint32_t direct_8x8_inference_flag : 1;
			uint32_t MinLumaBiPredSize8x8 : 1;
			uint32_t log2_max_frame_num_minus4 : 4;
			uint32_t pic_order_cnt_type : 2;
			uint32_t log2_max_pic_order_cnt_lsb_minus4 : 4;
			uint32_t delta_pic_order_always_zero_flag : 1;
		} bits;
		uint32_t value;
	} seq_fields;
	uint8_t num_slice_groups_minus1;
	uint8_t slice_group_map_type;
	uint16_t slice_group_change_rate_minus1;
	int8_t pic_init_qp_minus26;
	int8_t pic_init_qs_minus26;
	int8_t chroma_qp_index_offset;
	int8_t second_chroma_qp_index_offset;
	union {
		struct {
			uint32_t entropy_coding_mode_flag : 1;
			uint32_t weighted_pred_flag : 1;
			uint32_t weighted_bipred_idc : 2;
			uint32_t transform_8x8_mode_flag : 1;
			uint32_t field_pic_flag : 1;
			uint32_t constrained_intra_pred_flag : 1;
			uint32_t pic_order_present_flag : 1;
			uint32_t deblocking_filter_control_present_flag : 1;
			uint32_t redundant_pic_cnt_present_flag : 1;
			uint32_t reference_pic_flag : 1;
		} bits;
		uint32_t value;
	} pic_fields;
	uint16_t frame_num;
} VAPictureParameterBufferH264;

typedef struct _VAIQMatrixBufferH264 {
	uint8_t ScalingList4x4[6][16];
	uint8_t ScalingList8x8[2][64];
} VAIQMatrixBufferH264;

typedef struct _VASliceParameterBufferH264 {
	uint32_t slice_data_size;
	uint32_t slice_data_offset;
	uint32_t slice_data_flag;
	uint16_t slice_data_bit_offset;
	uint16_t first_mb_in_slice;
	uint8_t slice_type;
	uint8_t direct_spatial_mv_pred_flag;
	uint8_t num_ref_idx_l0_active_minus1;
	uint8_t num_ref_idx_l1_active_minus1;
	uint8_t cabac_init_idc;
	int8_t slice_qp_delta;
	uint8_t disable_deblocking_filter_idc;
	int8_t slice_alpha_c0_offset_div2;
	int8_t slice_beta_offset_div2;
	VAPictureH264 RefPicList0[32];
	VAPictureH264 RefPicList1[32];
	uint8_t luma_log2_weight_denom;
	uint8_t chroma_log2_weight_denom;
	uint8_t luma_weight_l0_flag;
	int16_t luma_weight_l0[32];
	int16_t luma_offset_l0[32];
	uint8_t chroma_weight_l0_flag;
	int16_t chroma_weight_l0[32][2];
	int16_t chroma_offset_l0[32][2];
	uint8_t luma_weight_l1_flag;
	int16_t luma_weight_l1[32];
	int16_t luma_offset_l1[32];
	uint8_t chroma_weight_l1_flag;
	int16_t chroma_weight_l1[32][2];
	int16_t chroma_offset_l1[32][2];
} VASliceParameterBufferH264;
#else
#include <va/va.h>

/* See the standalone branch above: keep the deprecated ABI value numeric. */
#define VSP_VA_PROFILE_H264_BASELINE 5
#endif

struct h264_bitwriter {
	uint8_t *buf;
	size_t cap;
	size_t bit_pos;
	bool overflow;
};

struct h264_slice_input {
	const VASliceParameterBufferH264 *param;
	const uint8_t *data;
	size_t data_len;
};

struct h264_annexb_buf {
	uint8_t *data;
	size_t size;
	size_t capacity;
};

/* Exp-Golomb bitwriter primitives */
void h264_bitwriter_init(struct h264_bitwriter *bw, uint8_t *buf, size_t cap);
int h264_bitwriter_put_bits(struct h264_bitwriter *bw, uint32_t val, int nbits);
int h264_bitwriter_put_ue(struct h264_bitwriter *bw, uint32_t val);
int h264_bitwriter_put_se(struct h264_bitwriter *bw, int32_t val);
int h264_bitwriter_rbsp_trailing_bits(struct h264_bitwriter *bw);
size_t h264_bitwriter_byte_size(const struct h264_bitwriter *bw);

/* Emulation-prevention byte (00 00 03) encoder + 00 00 00 01 Annex-B framing */
int h264_rbsp_to_annexb_nal(uint8_t nal_header,
			    const uint8_t *rbsp, size_t rbsp_len,
			    uint8_t *out, size_t out_cap, size_t *out_len);

/* Peek pic_parameter_set_id from a raw or start-code-prefixed slice NAL */
uint32_t h264_peek_slice_pps_id(const uint8_t *slice_data, size_t slice_len);

/* Synthesize Annex-B SPS (type 7) and PPS (type 8) NAL units */
int h264_build_sps_nal(VAProfile profile,
		       uint32_t visible_width, uint32_t visible_height,
		       const VAPictureParameterBufferH264 *pic,
		       uint8_t *out, size_t out_cap, size_t *out_len);

int h264_build_pps_nal(VAProfile profile,
		       uint32_t pps_id,
		       const VAPictureParameterBufferH264 *pic,
		       const VASliceParameterBufferH264 *first_slice,
		       const VAIQMatrixBufferH264 *iq_matrix,
		       uint8_t *out, size_t out_cap, size_t *out_len);

/* Dynamic Annex-B buffer helpers */
void h264_annexb_buf_reset(struct h264_annexb_buf *buf);
void h264_annexb_buf_free(struct h264_annexb_buf *buf);
int h264_annexb_buf_append(struct h264_annexb_buf *buf, const uint8_t *data, size_t len);

/*
 * Assemble a complete Annex-B access unit from VA-API picture/IQ/slice buffers.
 * When emit_sps_pps is true, prepends reconstructed SPS + PPS NAL units.
 * Each slice payload is stripped of any pre-existing 3/4-byte start code and
 * prefixed with 00 00 00 01.
 */
int h264_assemble_frame(VAProfile profile,
			uint32_t visible_width, uint32_t visible_height,
			const VAPictureParameterBufferH264 *pic,
			const VAIQMatrixBufferH264 *iq_matrix,
			const struct h264_slice_input *slices, size_t num_slices,
			bool emit_sps_pps,
			struct h264_annexb_buf *out);

/*
 * Iterate NAL units inside an Annex-B buffer.
 * Set *cursor = 0 initially. On each call returning true, *nal_ptr points to
 * the first byte AFTER the start code (the NAL header byte), and *nal_len is
 * the NAL byte length (excluding start codes).
 */
bool h264_next_annexb_nal(const uint8_t *data, size_t len, size_t *cursor,
			  const uint8_t **nal_ptr, size_t *nal_len);

#endif /* H264_BITSTREAM_H */
