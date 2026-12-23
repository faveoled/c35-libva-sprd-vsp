/* SPDX-License-Identifier: MIT */
/*
 * Host unit tests for the HEVC VA-API stateless -> Annex-B parameter-set
 * reconstructor.
 *
 * Validates, with an independent RBSP reader:
 *   1. VPS (NAL 32), SPS (NAL 33) and PPS (NAL 34) framing: 4-byte start
 *      code, 2-byte HEVC NAL header, emulation-prevention bytes.
 *   2. 1920x1080 Main-profile SPS round-trip of every field taken from
 *      VAPictureParameterBufferHEVC (the verified P5Y6 hevc_smoke fixture).
 *   3. PPS round-trip including conditional fields (cu_qp_delta, tiles,
 *      deblocking offsets).
 *   4. hevc_peek_slice_pps_id and hevc_nal_is_irap.
 *   5. Rejection of SPS-carried short-term RPS (not exposed by VA-API).
 */

#include "hevc_bitstream.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------- Independent RBSP reader ---------- */

struct test_br {
	uint8_t rbsp[2048];
	size_t rbsp_len;
	size_t bit_pos;
};

static void test_ebsp_to_rbsp(const uint8_t *nal, size_t nal_len, struct test_br *br)
{
	size_t i;
	int zeros = 0;

	memset(br, 0, sizeof(*br));
	for (i = 0; i < nal_len; i++) {
		uint8_t b = nal[i];
		if (zeros >= 2 && b <= 0x02) {
			fprintf(stderr, "FAIL: unescaped 00 00 %02x at %zu\n", b, i);
			exit(1);
		}
		if (zeros >= 2 && b == 0x03) {
			zeros = 0;
			continue;
		}
		assert(br->rbsp_len < sizeof(br->rbsp));
		br->rbsp[br->rbsp_len++] = b;
		zeros = (b == 0x00) ? (zeros + 1) : 0;
	}
}

static uint32_t br_u(struct test_br *br, int nbits)
{
	uint32_t v = 0;
	int i;

	for (i = 0; i < nbits; i++) {
		size_t byte_idx = br->bit_pos >> 3;
		unsigned int shift = 7U - (unsigned int)(br->bit_pos & 7U);
		assert(byte_idx < br->rbsp_len);
		v = (v << 1) | ((br->rbsp[byte_idx] >> shift) & 1U);
		br->bit_pos++;
	}
	return v;
}

static uint32_t br_ue(struct test_br *br)
{
	int zeros = 0;
	uint32_t suffix = 0;
	int i;

	while (br_u(br, 1) == 0) {
		zeros++;
		assert(zeros <= 31);
	}
	for (i = 0; i < zeros; i++)
		suffix = (suffix << 1) | br_u(br, 1);
	return ((1U << zeros) - 1U) + suffix;
}

static int32_t br_se(struct test_br *br)
{
	uint32_t v = br_ue(br);
	return (v & 1U) ? (int32_t)((v + 1U) / 2U) : -(int32_t)(v / 2U);
}

/* Extract NAL payload (after start code + 2-byte NAL header) from an Annex-B NAL */
static void parse_nal(const uint8_t *annexb, size_t len, unsigned int *nal_type,
		      struct test_br *br)
{
	assert(len > 6);
	assert(annexb[0] == 0 && annexb[1] == 0 && annexb[2] == 0 && annexb[3] == 1);
	assert((annexb[4] & 1) == 0 && annexb[5] == 1);
	*nal_type = (unsigned int)(annexb[4] >> 1) & 0x3fU;
	test_ebsp_to_rbsp(annexb + 6, len - 6, br);
}

static void check_rbsp_trailing_bits(struct test_br *br)
{
	size_t left = br->rbsp_len * 8 - br->bit_pos;

	assert(left >= 1);
	assert(br_u(br, 1) == 1);
	while (br->bit_pos < br->rbsp_len * 8)
		assert(br_u(br, 1) == 0);
}

/* ---------- Tests ---------- */

static struct hevc_sps_params make_fixture_sps(void)
{
	struct hevc_sps_params s;

	memset(&s, 0, sizeof(s));
	s.vps_id = 0;
	s.max_sub_layers_minus1 = 0;
	s.pic_width_in_luma_samples = 1920;
	s.pic_height_in_luma_samples = 1080;
	s.chroma_format_idc = 1;
	s.bit_depth_luma_minus8 = 0;
	s.bit_depth_chroma_minus8 = 0;
	s.log2_max_pic_order_cnt_lsb_minus4 = 4;
	s.max_dec_pic_buffering_minus1 = 2;
	s.max_num_reorder_pics = 0;
	s.max_latency_increase_plus1 = 1;
	s.log2_min_luma_coding_block_size_minus3 = 0;
	s.log2_diff_max_min_luma_coding_block_size = 3;
	s.log2_min_luma_transform_block_size_minus2 = 0;
	s.log2_diff_max_min_luma_transform_block_size = 3;
	s.max_transform_hierarchy_depth_inter = 0;
	s.max_transform_hierarchy_depth_intra = 0;
	s.scaling_list_enabled_flag = false;
	s.amp_enabled_flag = false;
	s.sao_enabled_flag = true;
	s.pcm_enabled_flag = false;
	s.temporal_mvp_enabled_flag = true;
	s.strong_intra_smoothing_enabled_flag = true;
	s.level_idc = 120;
	return s;
}

static struct hevc_pps_params make_fixture_pps(void)
{
	struct hevc_pps_params p;

	memset(&p, 0, sizeof(p));
	p.pps_id = 0;
	p.sps_id = 0;
	p.sign_data_hiding_enabled_flag = true;
	p.weighted_pred_flag = true;
	p.pps_loop_filter_across_slices_enabled_flag = true;
	p.deblocking_filter_override_enabled_flag = true;
	return p;
}

static void test_sps_roundtrip(void)
{
	struct hevc_sps_params s = make_fixture_sps();
	uint8_t nal[512];
	size_t len = 0;
	struct test_br br;
	unsigned int type;
	uint32_t compat, level;
	int rc;

	rc = hevc_build_sps_nal(&s, nal, sizeof(nal), &len);
	assert(rc == 0);
	parse_nal(nal, len, &type, &br);
	assert(type == 33);

	assert(br_u(&br, 4) == 0);           /* sps_video_parameter_set_id */
	assert(br_u(&br, 3) == 0);           /* sps_max_sub_layers_minus1 */
	assert(br_u(&br, 1) == 1);           /* sps_temporal_id_nesting_flag */
	/* profile_tier_level */
	assert(br_u(&br, 2) == 0);           /* general_profile_space */
	assert(br_u(&br, 1) == 0);           /* general_tier_flag */
	assert(br_u(&br, 5) == 1);           /* general_profile_idc = Main */
	compat = br_u(&br, 32);
	assert(compat == 0x60000000U);
	assert(br_u(&br, 4) == 0x9);         /* progressive + frame_only */
	/* 44 reserved bits: 32 + 12 */
	assert(br_u(&br, 32) == 0);
	assert(br_u(&br, 12) == 0);
	level = br_u(&br, 8);
	assert(level == 120);

	assert(br_ue(&br) == 0);             /* sps_seq_parameter_set_id */
	assert(br_ue(&br) == 1);             /* chroma_format_idc */
	assert(br_ue(&br) == 1920);
	assert(br_ue(&br) == 1080);
	assert(br_u(&br, 1) == 0);           /* conformance_window_flag */
	assert(br_ue(&br) == 0);             /* bit_depth_luma_minus8 */
	assert(br_ue(&br) == 0);             /* bit_depth_chroma_minus8 */
	assert(br_ue(&br) == 4);             /* log2_max_pic_order_cnt_lsb_minus4 */
	assert(br_u(&br, 1) == 1);           /* sub_layer_ordering_info_present_flag */
	assert(br_ue(&br) == 2);             /* max_dec_pic_buffering_minus1 */
	assert(br_ue(&br) == 0);             /* max_num_reorder_pics */
	assert(br_ue(&br) == 1);             /* max_latency_increase_plus1 */
	assert(br_ue(&br) == 0);             /* log2_min_luma_coding_block_size_minus3 */
	assert(br_ue(&br) == 3);             /* log2_diff_max_min_luma_coding_block_size */
	assert(br_ue(&br) == 0);             /* log2_min_luma_transform_block_size_minus2 */
	assert(br_ue(&br) == 3);             /* log2_diff_max_min_luma_transform_block_size */
	assert(br_ue(&br) == 0);             /* max_transform_hierarchy_depth_inter */
	assert(br_ue(&br) == 0);             /* max_transform_hierarchy_depth_intra */
	assert(br_u(&br, 1) == 0);           /* scaling_list_enabled_flag */
	assert(br_u(&br, 1) == 0);           /* amp_enabled_flag */
	assert(br_u(&br, 1) == 1);           /* sample_adaptive_offset_enabled_flag */
	assert(br_u(&br, 1) == 0);           /* pcm_enabled_flag */
	assert(br_ue(&br) == 0);             /* num_short_term_ref_pic_sets */
	assert(br_u(&br, 1) == 0);           /* long_term_ref_pics_present_flag */
	assert(br_u(&br, 1) == 1);           /* sps_temporal_mvp_enabled_flag */
	assert(br_u(&br, 1) == 1);           /* strong_intra_smoothing_enabled_flag */
	assert(br_u(&br, 1) == 0);           /* vui_parameters_present_flag */
	assert(br_u(&br, 1) == 0);           /* sps_extension_present_flag */
	check_rbsp_trailing_bits(&br);
	printf("[PASS] test_sps_roundtrip\n");
}

static void test_vps_roundtrip(void)
{
	struct hevc_sps_params s = make_fixture_sps();
	uint8_t nal[128];
	size_t len = 0;
	struct test_br br;
	unsigned int type;
	int rc;

	rc = hevc_build_vps_nal(&s, nal, sizeof(nal), &len);
	assert(rc == 0);
	parse_nal(nal, len, &type, &br);
	assert(type == 32);

	assert(br_u(&br, 4) == 0);           /* vps_video_parameter_set_id */
	assert(br_u(&br, 1) == 1);           /* vps_base_layer_internal_flag */
	assert(br_u(&br, 1) == 1);           /* vps_base_layer_available_flag */
	assert(br_u(&br, 6) == 0);           /* vps_max_layers_minus1 */
	assert(br_u(&br, 3) == 0);           /* vps_max_sub_layers_minus1 */
	assert(br_u(&br, 1) == 1);           /* vps_temporal_id_nesting_flag */
	assert(br_u(&br, 16) == 0xffff);     /* vps_reserved_0xffff_16bits */
	/* PTL: 8 + 32 + 4 + 44 + 8 = 96 bits */
	assert(br_u(&br, 8) == 0x01);
	assert(br_u(&br, 32) == 0x60000000U);
	assert(br_u(&br, 4) == 0x9);
	assert(br_u(&br, 32) == 0);
	assert(br_u(&br, 12) == 0);
	assert(br_u(&br, 8) == 120);
	assert(br_u(&br, 1) == 1);           /* sub_layer_ordering_info_present */
	assert(br_ue(&br) == 2);
	assert(br_ue(&br) == 0);
	assert(br_ue(&br) == 1);
	assert(br_u(&br, 6) == 0);           /* vps_max_layer_id */
	assert(br_ue(&br) == 0);             /* vps_num_layer_sets_minus1 */
	assert(br_u(&br, 1) == 0);           /* vps_timing_info_present_flag */
	assert(br_u(&br, 1) == 0);           /* vps_extension_flag */
	check_rbsp_trailing_bits(&br);
	printf("[PASS] test_vps_roundtrip\n");
}

static void test_pps_roundtrip(void)
{
	struct hevc_pps_params p = make_fixture_pps();
	uint8_t nal[256];
	size_t len = 0;
	struct test_br br;
	unsigned int type;
	int rc;

	rc = hevc_build_pps_nal(&p, nal, sizeof(nal), &len);
	assert(rc == 0);
	parse_nal(nal, len, &type, &br);
	assert(type == 34);

	assert(br_ue(&br) == 0);             /* pps_pic_parameter_set_id */
	assert(br_ue(&br) == 0);             /* pps_seq_parameter_set_id */
	assert(br_u(&br, 1) == 0);           /* dependent_slice_segments_enabled_flag */
	assert(br_u(&br, 1) == 0);           /* output_flag_present_flag */
	assert(br_u(&br, 3) == 0);           /* num_extra_slice_header_bits */
	assert(br_u(&br, 1) == 1);           /* sign_data_hiding_enabled_flag */
	assert(br_u(&br, 1) == 0);           /* cabac_init_present_flag */
	assert(br_ue(&br) == 0);             /* num_ref_idx_l0_default_active_minus1 */
	assert(br_ue(&br) == 0);             /* num_ref_idx_l1_default_active_minus1 */
	assert(br_se(&br) == 0);             /* init_qp_minus26 */
	assert(br_u(&br, 1) == 0);           /* constrained_intra_pred_flag */
	assert(br_u(&br, 1) == 0);           /* transform_skip_enabled_flag */
	assert(br_u(&br, 1) == 0);           /* cu_qp_delta_enabled_flag */
	assert(br_se(&br) == 0);             /* pps_cb_qp_offset */
	assert(br_se(&br) == 0);             /* pps_cr_qp_offset */
	assert(br_u(&br, 1) == 0);           /* pps_slice_chroma_qp_offsets_present_flag */
	assert(br_u(&br, 1) == 1);           /* weighted_pred_flag */
	assert(br_u(&br, 1) == 0);           /* weighted_bipred_flag */
	assert(br_u(&br, 1) == 0);           /* transquant_bypass_enabled_flag */
	assert(br_u(&br, 1) == 0);           /* tiles_enabled_flag */
	assert(br_u(&br, 1) == 0);           /* entropy_coding_sync_enabled_flag */
	assert(br_u(&br, 1) == 1);           /* pps_loop_filter_across_slices_enabled_flag */
	assert(br_u(&br, 1) == 1);           /* deblocking_filter_control_present_flag */
	assert(br_u(&br, 1) == 1);           /* deblocking_filter_override_enabled_flag */
	assert(br_u(&br, 1) == 0);           /* pps_deblocking_filter_disabled_flag */
	assert(br_se(&br) == 0);             /* pps_beta_offset_div2 */
	assert(br_se(&br) == 0);             /* pps_tc_offset_div2 */
	assert(br_u(&br, 1) == 0);           /* pps_scaling_list_data_present_flag */
	assert(br_u(&br, 1) == 0);           /* lists_modification_present_flag */
	assert(br_ue(&br) == 0);             /* log2_parallel_merge_level_minus2 */
	assert(br_u(&br, 1) == 0);           /* slice_segment_header_extension_present_flag */
	assert(br_u(&br, 1) == 0);           /* pps_extension_present_flag */
	check_rbsp_trailing_bits(&br);
	printf("[PASS] test_pps_roundtrip\n");
}

static void test_pps_tiles_and_deblock(void)
{
	struct hevc_pps_params p = make_fixture_pps();
	uint8_t nal[256];
	size_t len = 0;
	struct test_br br;
	unsigned int type;
	int rc;

	p.pps_id = 3;
	p.cu_qp_delta_enabled_flag = true;
	p.diff_cu_qp_delta_depth = 2;
	p.tiles_enabled_flag = true;
	p.num_tile_columns_minus1 = 1;
	p.num_tile_rows_minus1 = 1;
	p.column_width_minus1[0] = 5;
	p.row_height_minus1[0] = 7;
	p.loop_filter_across_tiles_enabled_flag = true;
	p.pps_deblocking_filter_disabled_flag = true;

	rc = hevc_build_pps_nal(&p, nal, sizeof(nal), &len);
	assert(rc == 0);
	parse_nal(nal, len, &type, &br);
	assert(type == 34);
	assert(br_ue(&br) == 3);
	assert(br_ue(&br) == 0);
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 3) == 0);
	assert(br_u(&br, 1) == 1);
	assert(br_u(&br, 1) == 0);
	assert(br_ue(&br) == 0);
	assert(br_ue(&br) == 0);
	assert(br_se(&br) == 0);
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 1) == 1);           /* cu_qp_delta_enabled_flag */
	assert(br_ue(&br) == 2);             /* diff_cu_qp_delta_depth */
	assert(br_se(&br) == 0);
	assert(br_se(&br) == 0);
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 1) == 1);
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 1) == 1);           /* tiles_enabled_flag */
	assert(br_u(&br, 1) == 0);           /* entropy_coding_sync */
	assert(br_ue(&br) == 1);             /* num_tile_columns_minus1 */
	assert(br_ue(&br) == 1);             /* num_tile_rows_minus1 */
	assert(br_u(&br, 1) == 0);           /* uniform_spacing_flag */
	assert(br_ue(&br) == 5);
	assert(br_ue(&br) == 7);
	assert(br_u(&br, 1) == 1);           /* loop_filter_across_tiles_enabled */
	assert(br_u(&br, 1) == 1);           /* loop_filter_across_slices */
	assert(br_u(&br, 1) == 1);           /* deblocking_filter_control_present */
	assert(br_u(&br, 1) == 1);           /* override enabled */
	assert(br_u(&br, 1) == 1);           /* disabled */
	/* no beta/tc when disabled */
	assert(br_u(&br, 1) == 0);           /* pps_scaling_list_data_present */
	assert(br_u(&br, 1) == 0);           /* lists_modification_present */
	assert(br_ue(&br) == 0);
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 1) == 0);
	check_rbsp_trailing_bits(&br);
	printf("[PASS] test_pps_tiles_and_deblock\n");
}

static void test_pps_default_deblock_absent(void)
{
	/*
	 * VA-API cannot say whether the stream's PPS had
	 * deblocking_filter_control_present_flag set.  With a default deblocking
	 * configuration (no override, filter enabled) the flag must stay 0:
	 * the P5Y6 x265 fixture has exactly this shape, and its slice headers
	 * therefore carry no slice_deblocking_filter_* syntax.  Emitting the
	 * flag would make every slice header parse one bit off.
	 */
	struct hevc_pps_params p = make_fixture_pps();
	uint8_t nal[256];
	size_t len = 0;
	struct test_br br;
	unsigned int type;
	int rc;

	p.deblocking_filter_override_enabled_flag = false;
	p.pps_deblocking_filter_disabled_flag = false;

	rc = hevc_build_pps_nal(&p, nal, sizeof(nal), &len);
	assert(rc == 0);
	parse_nal(nal, len, &type, &br);
	assert(type == 34);

	assert(br_ue(&br) == 0);             /* pps_pic_parameter_set_id */
	assert(br_ue(&br) == 0);             /* pps_seq_parameter_set_id */
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 3) == 0);
	assert(br_u(&br, 1) == 1);           /* sign_data_hiding_enabled_flag */
	assert(br_u(&br, 1) == 0);
	assert(br_ue(&br) == 0);
	assert(br_ue(&br) == 0);
	assert(br_se(&br) == 0);
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 1) == 0);
	assert(br_se(&br) == 0);
	assert(br_se(&br) == 0);
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 1) == 1);           /* weighted_pred_flag */
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 1) == 0);           /* tiles_enabled_flag */
	assert(br_u(&br, 1) == 0);           /* entropy_coding_sync */
	assert(br_u(&br, 1) == 1);           /* pps_loop_filter_across_slices */
	assert(br_u(&br, 1) == 0);           /* deblocking_filter_control_present */
	/* no override / disabled / beta / tc bits follow */
	assert(br_u(&br, 1) == 0);           /* pps_scaling_list_data_present */
	assert(br_u(&br, 1) == 0);           /* lists_modification_present */
	assert(br_ue(&br) == 0);             /* log2_parallel_merge_level_minus2 */
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 1) == 0);
	check_rbsp_trailing_bits(&br);
	printf("[PASS] test_pps_default_deblock_absent\n");
}

static void test_fixture_vps_and_pps_exact(void)
{
	/*
	 * Byte-exact reconstruction of the parameter sets x265 wrote for the
	 * verified P5Y6 fixtures (out/tmp/vsp-check/hevc-{run,hd,fhd}, encoded
	 * with the options in src/vsp/make_codec_samples.py).  Both the VPS and
	 * the PPS are fully determined by VAPictureParameterBufferHEVC, so the
	 * synthesised NALs must reproduce them exactly, emulation-prevention
	 * bytes included.  The SPS is compared up to the point where x265 writes
	 * its VUI (which VA-API does not expose and the decoder does not need).
	 */
	static const uint8_t fixture_vps[] = {
		0x00, 0x00, 0x00, 0x01, 0x40, 0x01,
		0x0c, 0x01, 0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00,
		0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0xba,
		0x02, 0x40,
	};
	static const uint8_t fixture_pps[] = {
		0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc1, 0x71, 0xa1, 0x12,
	};
	/* 00 00 00 01 42 01 + the first 26 EBSP bytes of the fixture SPS, which
	 * cover RBSP bytes 0..22 (through 0x32, the last byte before
	 * vui_parameters_present_flag).  The three emulation-prevention bytes
	 * before that point shift RBSP byte 23 to EBSP byte 26. */
	static const uint8_t fixture_sps_prefix[] = {
		0x00, 0x00, 0x00, 0x01, 0x42, 0x01,
		0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00,
		0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0xa0, 0x03, 0xc0, 0x80,
		0x10, 0xe5, 0x96, 0xea, 0x49, 0x32,
	};
	struct hevc_sps_params s = make_fixture_sps();
	struct hevc_pps_params p = make_fixture_pps();
	uint8_t nal[512];
	size_t len = 0;
	int rc;

	s.max_latency_increase_plus1 = 1;
	p.deblocking_filter_override_enabled_flag = false;
	p.pps_deblocking_filter_disabled_flag = false;

	rc = hevc_build_vps_nal(&s, nal, sizeof(nal), &len);
	assert(rc == 0);
	assert(len == sizeof(fixture_vps));
	assert(memcmp(nal, fixture_vps, len) == 0);

	rc = hevc_build_pps_nal(&p, nal, sizeof(nal), &len);
	assert(rc == 0);
	assert(len == sizeof(fixture_pps));
	assert(memcmp(nal, fixture_pps, len) == 0);

	rc = hevc_build_sps_nal(&s, nal, sizeof(nal), &len);
	assert(rc == 0);
	assert(len > sizeof(fixture_sps_prefix));
	assert(memcmp(nal, fixture_sps_prefix, sizeof(fixture_sps_prefix)) == 0);
	/* Next fixture byte is 0xb9 = 1011 1001: x265 sets
	 * vui_parameters_present_flag (bit 3).  We emit 0xb1 instead: same
	 * fields, VUI absent. */
	assert((nal[6 + 26] & 0xf0) == 0xb0);
	assert((nal[6 + 26] & 0x08) == 0);
	printf("[PASS] test_fixture_vps_and_pps_exact\n");
}

static void test_rps_rejected(void)
{
	struct hevc_sps_params s = make_fixture_sps();
	uint8_t nal[512];
	size_t len = 0;
	int rc;

	s.num_short_term_ref_pic_sets = 1;
	rc = hevc_build_sps_nal(&s, nal, sizeof(nal), &len);
	assert(rc == -ENOTSUP);

	s = make_fixture_sps();
	s.long_term_ref_pics_present_flag = true;
	rc = hevc_build_sps_nal(&s, nal, sizeof(nal), &len);
	assert(rc == -ENOTSUP);
	printf("[PASS] test_rps_rejected\n");
}

static void test_slice_peek(void)
{
	/* IDR slice: first_slice_segment_in_pic_flag=1, no_output_of_prior_pics_flag=0,
	 * slice_pic_parameter_set_id=0 (ue '1') -> bits 1 0 1 ... = 0xA0 */
	static const uint8_t idr_slice[] = {
		0x00, 0x00, 0x00, 0x01, 0x28, 0x01, 0xA0, 0x00
	};
	/* non-IRAP slice: first_slice=1, pps_id=2 (ue '011') -> bits 1 011 = 0xB0 */
	static const uint8_t p_slice[] = {
		0x00, 0x00, 0x01, 0x02, 0x01, 0xB0, 0x00
	};
	static const uint8_t raw_slice[] = { 0x28, 0x01, 0xA0, 0x00 };

	assert(hevc_peek_slice_pps_id(idr_slice, sizeof(idr_slice)) == 0);
	assert(hevc_peek_slice_pps_id(p_slice, sizeof(p_slice)) == 2);
	assert(hevc_peek_slice_pps_id(raw_slice, sizeof(raw_slice)) == 0);

	assert(hevc_nal_is_irap(idr_slice + 4, sizeof(idr_slice) - 4));
	assert(!hevc_nal_is_irap(p_slice + 3, sizeof(p_slice) - 3));
	printf("[PASS] test_slice_peek\n");
}

int main(void)
{
	test_sps_roundtrip();
	test_vps_roundtrip();
	test_pps_roundtrip();
	test_pps_tiles_and_deblock();
	test_pps_default_deblock_absent();
	test_fixture_vps_and_pps_exact();
	test_rps_rejected();
	test_slice_peek();
	printf("ALL HEVC BITSTREAM TESTS PASSED\n");
	return 0;
}
