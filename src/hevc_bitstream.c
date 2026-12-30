/* SPDX-License-Identifier: MIT */
/*
 * HEVC VA-API stateless -> Annex-B parameter-set reconstructor
 *
 * Self-contained: only ISO/IEC 23008-2 syntax, no libva dependency, so it can
 * be unit-tested on the host.
 */

#include "hevc_bitstream.h"

#include <errno.h>
#include <string.h>

/* ---------- Exp-Golomb Bitwriter ---------- */

struct hevc_bw {
	uint8_t *buf;
	size_t cap;
	size_t bit_pos;
	bool overflow;
};

static void bw_init(struct hevc_bw *bw, uint8_t *buf, size_t cap)
{
	bw->buf = buf;
	bw->cap = cap;
	bw->bit_pos = 0;
	bw->overflow = false;
	if (buf && cap > 0)
		memset(buf, 0, cap);
}

static int bw_put(struct hevc_bw *bw, uint32_t val, int nbits)
{
	int i;

	if (nbits < 0 || nbits > 32)
		return -EINVAL;
	if (bw->overflow)
		return -ENOSPC;

	for (i = nbits - 1; i >= 0; i--) {
		size_t byte_idx = bw->bit_pos >> 3;
		unsigned int shift = 7U - (unsigned int)(bw->bit_pos & 7U);
		if (byte_idx >= bw->cap) {
			bw->overflow = true;
			return -ENOSPC;
		}
		if ((val >> i) & 1U)
			bw->buf[byte_idx] |= (uint8_t)(1U << shift);
		bw->bit_pos++;
	}
	return 0;
}

static int bw_ue(struct hevc_bw *bw, uint32_t val)
{
	uint64_t v = (uint64_t)val + 1ULL;
	int zeros = 0;
	uint64_t tmp = v;
	int rc;

	while (tmp > 1ULL) {
		tmp >>= 1;
		zeros++;
	}
	if ((rc = bw_put(bw, 0, zeros)) < 0)
		return rc;
	if (zeros + 1 <= 32)
		return bw_put(bw, (uint32_t)v, zeros + 1);
	if ((rc = bw_put(bw, (uint32_t)(v >> 16), zeros + 1 - 16)) < 0)
		return rc;
	return bw_put(bw, (uint32_t)(v & 0xffffU), 16);
}

static int bw_se(struct hevc_bw *bw, int32_t val)
{
	uint32_t code_num;

	if (val > 0)
		code_num = (uint32_t)val * 2U - 1U;
	else
		code_num = (uint32_t)(-(int64_t)val) * 2U;
	return bw_ue(bw, code_num);
}

static int bw_trailing_bits(struct hevc_bw *bw)
{
	int rc = bw_put(bw, 1, 1);
	if (rc < 0)
		return rc;
	while ((bw->bit_pos & 7U) != 0) {
		rc = bw_put(bw, 0, 1);
		if (rc < 0)
			return rc;
	}
	return 0;
}

static size_t bw_bytes(const struct hevc_bw *bw)
{
	return (bw->bit_pos + 7U) >> 3;
}

/* ---------- NAL Framing (2-byte HEVC NAL header + EPB + start code) ---------- */

static int hevc_nal_to_annexb(uint8_t nal_type, const uint8_t *rbsp, size_t rbsp_len,
			      uint8_t *out, size_t out_cap, size_t *out_len)
{
	size_t pos = 0, i;
	int zero_run = 0;

	if (!out || !out_len || (rbsp_len > 0 && !rbsp))
		return -EINVAL;
	if (out_cap < 8)
		return -ENOSPC;

	out[pos++] = 0x00;
	out[pos++] = 0x00;
	out[pos++] = 0x00;
	out[pos++] = 0x01;
	/* forbidden_zero_bit=0, nal_unit_type, nuh_layer_id=0, nuh_temporal_id_plus1=1 */
	out[pos++] = (uint8_t)((nal_type & 0x3fU) << 1);
	out[pos++] = 0x01;

	for (i = 0; i < rbsp_len; i++) {
		uint8_t b = rbsp[i];

		if (zero_run >= 2 && b <= 0x03) {
			if (pos >= out_cap)
				return -ENOSPC;
			out[pos++] = 0x03;
			zero_run = 0;
		}
		if (pos >= out_cap)
			return -ENOSPC;
		out[pos++] = b;
		zero_run = (b == 0x00) ? (zero_run + 1) : 0;
	}

	*out_len = pos;
	return 0;
}

/* ---------- profile_tier_level ---------- */

static uint8_t hevc_level_for_size(uint32_t width, uint32_t height)
{
	uint64_t samples = (uint64_t)width * (uint64_t)height;

	if (samples <= 36864ULL)
		return 30;   /* 1 */
	if (samples <= 122880ULL)
		return 60;   /* 2 */
	if (samples <= 245760ULL)
		return 63;   /* 2.1 */
	if (samples <= 552960ULL)
		return 90;   /* 3 */
	if (samples <= 983040ULL)
		return 93;   /* 3.1 */
	if (samples <= 2228224ULL)
		return 120;  /* 4.0 (1920x1080) */
	return 150;          /* 5.0 */
}

static int write_ptl(struct hevc_bw *bw, uint8_t level_idc)
{
	int rc;

	/* general_profile_space=0, general_tier_flag=0, general_profile_idc=1 (Main) */
	if ((rc = bw_put(bw, 0x01, 8)) < 0 ||
	    /* general_profile_compatibility_flag: Main + Main10 compatible */
	    (rc = bw_put(bw, 0x60000000U, 32)) < 0 ||
	    /* progressive_source=1, interlaced=0, non_packed=0, frame_only=1 */
	    (rc = bw_put(bw, 0x9, 4)) < 0 ||
	    /* 44 reserved/constraint bits (43 + inbld) */
	    (rc = bw_put(bw, 0, 32)) < 0 ||
	    (rc = bw_put(bw, 0, 12)) < 0 ||
	    (rc = bw_put(bw, level_idc, 8)) < 0)
		return rc;
	return 0;
}

/* ---------- VPS (NAL 32) ---------- */

int hevc_build_vps_nal(const struct hevc_sps_params *sps,
		       uint8_t *out, size_t out_cap, size_t *out_len)
{
	uint8_t rbsp[64];
	struct hevc_bw bw;
	uint8_t level_idc;
	int rc;

	if (!sps || !out || !out_len)
		return -EINVAL;

	/* The VPS carries its own profile_tier_level; use the same level as the
	 * SPS.  VA-API exposes no level for decode, so fall back on the size. */
	level_idc = sps->level_idc ? sps->level_idc :
		    hevc_level_for_size(sps->pic_width_in_luma_samples,
					sps->pic_height_in_luma_samples);

	bw_init(&bw, rbsp, sizeof(rbsp));

	/* vps_video_parameter_set_id u(4), base_layer_internal=1, available=1,
	 * vps_max_layers_minus1 u(6)=0, vps_max_sub_layers_minus1 u(3)=0,
	 * vps_temporal_id_nesting_flag u(1)=1 */
	if ((rc = bw_put(&bw, sps->vps_id & 0xfU, 4)) < 0 ||
	    (rc = bw_put(&bw, 0x3, 2)) < 0 ||
	    (rc = bw_put(&bw, 0, 6)) < 0 ||
	    (rc = bw_put(&bw, sps->max_sub_layers_minus1 & 0x7U, 3)) < 0 ||
	    (rc = bw_put(&bw, 1, 1)) < 0 ||
	    (rc = bw_put(&bw, 0xffff, 16)) < 0 ||
	    (rc = write_ptl(&bw, level_idc)) < 0)
		return rc;

	/* vps_sub_layer_ordering_info_present_flag=1 (only layer 0 exists) */
	if ((rc = bw_put(&bw, 1, 1)) < 0 ||
	    (rc = bw_ue(&bw, sps->max_dec_pic_buffering_minus1)) < 0 ||
	    (rc = bw_ue(&bw, sps->max_num_reorder_pics)) < 0 ||
	    (rc = bw_ue(&bw, sps->max_latency_increase_plus1)) < 0 ||
	    /* vps_max_layer_id=0, vps_num_layer_sets_minus1=0 */
	    (rc = bw_put(&bw, 0, 6)) < 0 ||
	    (rc = bw_ue(&bw, 0)) < 0 ||
	    /* vps_timing_info_present_flag=0, vps_extension_flag=0 */
	    (rc = bw_put(&bw, 0, 2)) < 0 ||
	    (rc = bw_trailing_bits(&bw)) < 0)
		return rc;

	return hevc_nal_to_annexb(32, rbsp, bw_bytes(&bw), out, out_cap, out_len);
}

/* ---------- SPS (NAL 33) ---------- */

int hevc_build_sps_nal(const struct hevc_sps_params *sps,
		       uint8_t *out, size_t out_cap, size_t *out_len)
{
	uint8_t rbsp[512];
	struct hevc_bw bw;
	uint8_t level_idc;
	int rc;

	if (!sps || !out || !out_len)
		return -EINVAL;
	/* VA-API does not expose the SPS RPS list contents; only streams that
	 * code the RPS inline in each slice header are reconstructible. */
	if (sps->num_short_term_ref_pic_sets != 0)
		return -ENOTSUP;
	if (sps->long_term_ref_pics_present_flag || sps->num_long_term_ref_pics_sps != 0)
		return -ENOTSUP;

	level_idc = sps->level_idc ? sps->level_idc :
		    hevc_level_for_size(sps->pic_width_in_luma_samples,
					sps->pic_height_in_luma_samples);

	bw_init(&bw, rbsp, sizeof(rbsp));

	if ((rc = bw_put(&bw, sps->vps_id & 0xfU, 4)) < 0 ||
	    (rc = bw_put(&bw, sps->max_sub_layers_minus1 & 0x7U, 3)) < 0 ||
	    (rc = bw_put(&bw, 1, 1)) < 0 ||
	    (rc = write_ptl(&bw, level_idc)) < 0 ||
	    (rc = bw_ue(&bw, 0)) < 0 ||                          /* sps_seq_parameter_set_id */
	    (rc = bw_ue(&bw, sps->chroma_format_idc)) < 0)
		return rc;

	if (sps->chroma_format_idc == 3) {
		if ((rc = bw_put(&bw, sps->separate_colour_plane_flag ? 1 : 0, 1)) < 0)
			return rc;
	}

	if ((rc = bw_ue(&bw, sps->pic_width_in_luma_samples)) < 0 ||
	    (rc = bw_ue(&bw, sps->pic_height_in_luma_samples)) < 0 ||
	    /* conformance_window_flag=0 (VA dimensions are already the visible size) */
	    (rc = bw_put(&bw, 0, 1)) < 0 ||
	    (rc = bw_ue(&bw, sps->bit_depth_luma_minus8)) < 0 ||
	    (rc = bw_ue(&bw, sps->bit_depth_chroma_minus8)) < 0 ||
	    (rc = bw_ue(&bw, sps->log2_max_pic_order_cnt_lsb_minus4)) < 0 ||
	    /* sps_sub_layer_ordering_info_present_flag=1 */
	    (rc = bw_put(&bw, 1, 1)) < 0 ||
	    (rc = bw_ue(&bw, sps->max_dec_pic_buffering_minus1)) < 0 ||
	    (rc = bw_ue(&bw, sps->max_num_reorder_pics)) < 0 ||
	    (rc = bw_ue(&bw, sps->max_latency_increase_plus1)) < 0 ||
	    (rc = bw_ue(&bw, sps->log2_min_luma_coding_block_size_minus3)) < 0 ||
	    (rc = bw_ue(&bw, sps->log2_diff_max_min_luma_coding_block_size)) < 0 ||
	    (rc = bw_ue(&bw, sps->log2_min_luma_transform_block_size_minus2)) < 0 ||
	    (rc = bw_ue(&bw, sps->log2_diff_max_min_luma_transform_block_size)) < 0 ||
	    (rc = bw_ue(&bw, sps->max_transform_hierarchy_depth_inter)) < 0 ||
	    (rc = bw_ue(&bw, sps->max_transform_hierarchy_depth_intra)) < 0 ||
	    (rc = bw_put(&bw, sps->scaling_list_enabled_flag ? 1 : 0, 1)) < 0)
		return rc;

	/* scaling_list_data_present_flag = 0 -> default scaling lists */
	if (sps->scaling_list_enabled_flag) {
		if ((rc = bw_put(&bw, 0, 1)) < 0)
			return rc;
	}

	if ((rc = bw_put(&bw, sps->amp_enabled_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_put(&bw, sps->sao_enabled_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_put(&bw, sps->pcm_enabled_flag ? 1 : 0, 1)) < 0)
		return rc;

	if (sps->pcm_enabled_flag) {
		if ((rc = bw_put(&bw, sps->pcm_sample_bit_depth_luma_minus1 & 0xfU, 4)) < 0 ||
		    (rc = bw_put(&bw, sps->pcm_sample_bit_depth_chroma_minus1 & 0xfU, 4)) < 0 ||
		    (rc = bw_ue(&bw, sps->log2_min_pcm_luma_coding_block_size_minus3)) < 0 ||
		    (rc = bw_ue(&bw, sps->log2_diff_max_min_pcm_luma_coding_block_size)) < 0 ||
		    (rc = bw_put(&bw, sps->pcm_loop_filter_disabled_flag ? 1 : 0, 1)) < 0)
			return rc;
	}

	if ((rc = bw_ue(&bw, 0)) < 0 ||                       /* num_short_term_ref_pic_sets */
	    (rc = bw_put(&bw, 0, 1)) < 0 ||                  /* long_term_ref_pics_present_flag */
	    (rc = bw_put(&bw, sps->temporal_mvp_enabled_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_put(&bw, sps->strong_intra_smoothing_enabled_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_put(&bw, 0, 1)) < 0 ||                  /* vui_parameters_present_flag */
	    (rc = bw_put(&bw, 0, 1)) < 0 ||                  /* sps_extension_present_flag */
	    (rc = bw_trailing_bits(&bw)) < 0)
		return rc;

	return hevc_nal_to_annexb(33, rbsp, bw_bytes(&bw), out, out_cap, out_len);
}

/* ---------- PPS (NAL 34) ---------- */

int hevc_build_pps_nal(const struct hevc_pps_params *pps,
		       uint8_t *out, size_t out_cap, size_t *out_len)
{
	uint8_t rbsp[256];
	struct hevc_bw bw;
	int rc, i;

	if (!pps || !out || !out_len)
		return -EINVAL;

	bw_init(&bw, rbsp, sizeof(rbsp));

	if ((rc = bw_ue(&bw, pps->pps_id)) < 0 ||
	    (rc = bw_ue(&bw, pps->sps_id)) < 0 ||
	    (rc = bw_put(&bw, pps->dependent_slice_segments_enabled_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_put(&bw, pps->output_flag_present_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_put(&bw, pps->num_extra_slice_header_bits & 0x7U, 3)) < 0 ||
	    (rc = bw_put(&bw, pps->sign_data_hiding_enabled_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_put(&bw, pps->cabac_init_present_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_ue(&bw, pps->num_ref_idx_l0_default_active_minus1)) < 0 ||
	    (rc = bw_ue(&bw, pps->num_ref_idx_l1_default_active_minus1)) < 0 ||
	    (rc = bw_se(&bw, pps->init_qp_minus26)) < 0 ||
	    (rc = bw_put(&bw, pps->constrained_intra_pred_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_put(&bw, pps->transform_skip_enabled_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_put(&bw, pps->cu_qp_delta_enabled_flag ? 1 : 0, 1)) < 0)
		return rc;

	if (pps->cu_qp_delta_enabled_flag) {
		if ((rc = bw_ue(&bw, pps->diff_cu_qp_delta_depth)) < 0)
			return rc;
	}

	if ((rc = bw_se(&bw, pps->pps_cb_qp_offset)) < 0 ||
	    (rc = bw_se(&bw, pps->pps_cr_qp_offset)) < 0 ||
	    (rc = bw_put(&bw, pps->pps_slice_chroma_qp_offsets_present_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_put(&bw, pps->weighted_pred_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_put(&bw, pps->weighted_bipred_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_put(&bw, pps->transquant_bypass_enabled_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_put(&bw, pps->tiles_enabled_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_put(&bw, pps->entropy_coding_sync_enabled_flag ? 1 : 0, 1)) < 0)
		return rc;

	if (pps->tiles_enabled_flag) {
		uint32_t cols = pps->num_tile_columns_minus1;
		uint32_t rows = pps->num_tile_rows_minus1;

		if ((rc = bw_ue(&bw, cols)) < 0 ||
		    (rc = bw_ue(&bw, rows)) < 0 ||
		    /* uniform_spacing_flag=0 -> explicit widths/heights */
		    (rc = bw_put(&bw, 0, 1)) < 0)
			return rc;
		if (cols > 18 || rows > 20)
			return -EINVAL;
		for (i = 0; i < (int)cols; i++) {
			if ((rc = bw_ue(&bw, pps->column_width_minus1[i])) < 0)
				return rc;
		}
		for (i = 0; i < (int)rows; i++) {
			if ((rc = bw_ue(&bw, pps->row_height_minus1[i])) < 0)
				return rc;
		}
		if ((rc = bw_put(&bw, pps->loop_filter_across_tiles_enabled_flag ? 1 : 0, 1)) < 0)
			return rc;
	}

	/*
	 * deblocking_filter_control_present_flag cannot be read back from
	 * VA-API, but it decides whether every slice header carries
	 * slice_deblocking_filter_* syntax.  Emitting it unconditionally would
	 * desynchronise the slice parser for the common case (x265 leaves the
	 * PPS flag at 0 and the slice headers carry no deblocking bits).
	 * The flag is therefore only set when the picture parameters report a
	 * deblocking configuration that a PPS can only express with the flag
	 * set: an override, a disabled filter, or non-zero offsets.
	 */
	if ((rc = bw_put(&bw, pps->pps_loop_filter_across_slices_enabled_flag ? 1 : 0, 1)) < 0)
		return rc;
	{
		bool db_present = pps->deblocking_filter_override_enabled_flag ||
				  pps->pps_deblocking_filter_disabled_flag ||
				  pps->pps_beta_offset_div2 != 0 ||
				  pps->pps_tc_offset_div2 != 0;

		if ((rc = bw_put(&bw, db_present ? 1 : 0, 1)) < 0)
			return rc;
		if (db_present) {
			if ((rc = bw_put(&bw,
					 pps->deblocking_filter_override_enabled_flag ? 1 : 0, 1)) < 0 ||
			    (rc = bw_put(&bw,
					 pps->pps_deblocking_filter_disabled_flag ? 1 : 0, 1)) < 0)
				return rc;
			if (!pps->pps_deblocking_filter_disabled_flag) {
				if ((rc = bw_se(&bw, pps->pps_beta_offset_div2)) < 0 ||
				    (rc = bw_se(&bw, pps->pps_tc_offset_div2)) < 0)
					return rc;
			}
		}
	}

	if ((rc = bw_put(&bw, 0, 1)) < 0 ||                   /* pps_scaling_list_data_present_flag */
	    (rc = bw_put(&bw, pps->lists_modification_present_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_ue(&bw, pps->log2_parallel_merge_level_minus2)) < 0 ||
	    (rc = bw_put(&bw, pps->slice_segment_header_extension_present_flag ? 1 : 0, 1)) < 0 ||
	    (rc = bw_put(&bw, 0, 1)) < 0 ||                   /* pps_extension_present_flag */
	    (rc = bw_trailing_bits(&bw)) < 0)
		return rc;

	return hevc_nal_to_annexb(34, rbsp, bw_bytes(&bw), out, out_cap, out_len);
}

/* ---------- Slice Header Peeks ---------- */

bool hevc_nal_is_irap(const uint8_t *nal, size_t nal_len)
{
	unsigned int type;

	if (!nal || nal_len < 2)
		return false;
	type = (unsigned int)(nal[0] >> 1) & 0x3fU;
	return type >= 16U && type <= 23U;
}

uint32_t hevc_peek_slice_pps_id(const uint8_t *slice_data, size_t slice_len)
{
	size_t off = 0, byte_pos;
	unsigned int nal_type;
	int bit_pos = 0;
	uint8_t cur = 0;
	int zeros = 0;
	uint32_t suffix = 0, val;
	int i;

	if (!slice_data || slice_len < 4)
		return 0;

	if (slice_len >= 4 && slice_data[0] == 0x00 && slice_data[1] == 0x00 &&
	    slice_data[2] == 0x00 && slice_data[3] == 0x01)
		off = 4;
	else if (slice_len >= 3 && slice_data[0] == 0x00 && slice_data[1] == 0x00 &&
		 slice_data[2] == 0x01)
		off = 3;

	if (off + 2 >= slice_len)
		return 0;

	nal_type = (unsigned int)(slice_data[off] >> 1) & 0x3fU;
	byte_pos = off + 2;   /* skip the 2-byte NAL header */

#define NEXT_BIT(dst) do {                                              \
		if (bit_pos == 0) {                                     \
			if (byte_pos >= slice_len)                      \
				return 0;                               \
			cur = slice_data[byte_pos++];                   \
			bit_pos = 8;                                    \
		}                                                       \
		bit_pos--;                                              \
		(dst) = (cur >> bit_pos) & 1;                           \
	} while (0)

	{
		int b = 0;

		/* first_slice_segment_in_pic_flag */
		NEXT_BIT(b);
		/* no_output_of_prior_pics_flag for IRAP pictures */
		if (nal_type >= 16U && nal_type <= 23U)
			NEXT_BIT(b);
		(void)b;
	}

	/* slice_pic_parameter_set_id ue(v) */
	{
		int b;

		zeros = 0;
		for (;;) {
			NEXT_BIT(b);
			if (b)
				break;
			zeros++;
			if (zeros > 31)
				return 0;
		}
		for (i = 0; i < zeros; i++) {
			NEXT_BIT(b);
			suffix = (suffix << 1) | (uint32_t)b;
		}
		val = ((1U << zeros) - 1U) + suffix;
	}
#undef NEXT_BIT
	return val;
}
