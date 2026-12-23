/* SPDX-License-Identifier: MIT */
/*
 * HEVC VA-API stateless -> Annex-B parameter-set reconstructor
 *
 * Synthesizes ISO/IEC 23008-2 VPS (NAL 32), SPS (NAL 33) and PPS (NAL 34)
 * from the fields VA-API exposes in VAPictureParameterBufferHEVC.  The slice
 * NAL units handed to the driver by the client already carry the complete
 * slice segment header (slice_data_size counts from the NAL header), so they
 * are forwarded verbatim with a 4-byte start code, exactly like H.264.
 *
 * Limitation: VA-API does not expose the contents of the short-term RPS list
 * that a stream may carry in its SPS (num_short_term_ref_pic_sets > 0).  Only
 * streams with num_short_term_ref_pic_sets == 0 (RPS coded inline in each
 * slice header, which is what x265 emits for the verified P5Y6 fixture) can
 * be reconstructed; callers must reject the rest.
 */

#ifndef HEVC_BITSTREAM_H
#define HEVC_BITSTREAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct hevc_sps_params {
	uint8_t  vps_id;
	uint8_t  max_sub_layers_minus1;
	uint32_t pic_width_in_luma_samples;
	uint32_t pic_height_in_luma_samples;
	uint8_t  chroma_format_idc;
	bool     separate_colour_plane_flag;
	uint8_t  bit_depth_luma_minus8;
	uint8_t  bit_depth_chroma_minus8;
	uint8_t  log2_max_pic_order_cnt_lsb_minus4;
	uint8_t  max_dec_pic_buffering_minus1;
	uint8_t  max_num_reorder_pics;
	uint8_t  max_latency_increase_plus1;
	uint8_t  log2_min_luma_coding_block_size_minus3;
	uint8_t  log2_diff_max_min_luma_coding_block_size;
	uint8_t  log2_min_luma_transform_block_size_minus2;
	uint8_t  log2_diff_max_min_luma_transform_block_size;
	uint8_t  max_transform_hierarchy_depth_inter;
	uint8_t  max_transform_hierarchy_depth_intra;
	bool     scaling_list_enabled_flag;
	bool     amp_enabled_flag;
	bool     sao_enabled_flag;
	bool     pcm_enabled_flag;
	uint8_t  pcm_sample_bit_depth_luma_minus1;
	uint8_t  pcm_sample_bit_depth_chroma_minus1;
	uint8_t  log2_min_pcm_luma_coding_block_size_minus3;
	uint8_t  log2_diff_max_min_pcm_luma_coding_block_size;
	bool     pcm_loop_filter_disabled_flag;
	uint8_t  num_short_term_ref_pic_sets;
	bool     long_term_ref_pics_present_flag;
	uint8_t  num_long_term_ref_pics_sps;
	bool     temporal_mvp_enabled_flag;
	bool     strong_intra_smoothing_enabled_flag;
	uint8_t  level_idc;
};

struct hevc_pps_params {
	uint8_t  pps_id;
	uint8_t  sps_id;
	bool     dependent_slice_segments_enabled_flag;
	bool     output_flag_present_flag;
	uint8_t  num_extra_slice_header_bits;
	bool     sign_data_hiding_enabled_flag;
	bool     cabac_init_present_flag;
	uint8_t  num_ref_idx_l0_default_active_minus1;
	uint8_t  num_ref_idx_l1_default_active_minus1;
	int8_t   init_qp_minus26;
	bool     constrained_intra_pred_flag;
	bool     transform_skip_enabled_flag;
	bool     cu_qp_delta_enabled_flag;
	uint8_t  diff_cu_qp_delta_depth;
	int8_t   pps_cb_qp_offset;
	int8_t   pps_cr_qp_offset;
	bool     pps_slice_chroma_qp_offsets_present_flag;
	bool     weighted_pred_flag;
	bool     weighted_bipred_flag;
	bool     transquant_bypass_enabled_flag;
	bool     tiles_enabled_flag;
	bool     entropy_coding_sync_enabled_flag;
	uint8_t  num_tile_columns_minus1;
	uint8_t  num_tile_rows_minus1;
	uint16_t column_width_minus1[19];
	uint16_t row_height_minus1[21];
	bool     loop_filter_across_tiles_enabled_flag;
	bool     pps_loop_filter_across_slices_enabled_flag;
	bool     deblocking_filter_override_enabled_flag;
	bool     pps_deblocking_filter_disabled_flag;
	int8_t   pps_beta_offset_div2;
	int8_t   pps_tc_offset_div2;
	bool     lists_modification_present_flag;
	uint8_t  log2_parallel_merge_level_minus2;
	bool     slice_segment_header_extension_present_flag;
};

/* Build a complete Annex-B NAL (4-byte start code + 2-byte NAL header + RBSP) */
int hevc_build_vps_nal(const struct hevc_sps_params *sps,
		       uint8_t *out, size_t out_cap, size_t *out_len);
int hevc_build_sps_nal(const struct hevc_sps_params *sps,
		       uint8_t *out, size_t out_cap, size_t *out_len);
int hevc_build_pps_nal(const struct hevc_pps_params *pps,
		       uint8_t *out, size_t out_cap, size_t *out_len);

/* Peek slice_pic_parameter_set_id from a slice NAL (with or without start code) */
uint32_t hevc_peek_slice_pps_id(const uint8_t *slice_data, size_t slice_len);

/* True when the NAL header denotes an IRAP (BLA/IDR/CRA) picture */
bool hevc_nal_is_irap(const uint8_t *nal, size_t nal_len);

#endif /* HEVC_BITSTREAM_H */
