/* SPDX-License-Identifier: MIT */
/*
 * Host unit tests for H.264 VA-API stateless -> Annex-B bitstream reconstructor.
 *
 * Validates:
 *   1. Exp-Golomb unsigned (ue) and signed (se) encoding + rbsp_trailing_bits.
 *   2. Emulation-prevention byte (0x00 0x00 0x03) insertion for 00/01/02/03.
 *   3. 1920x1080 SPS/PPS synthesis and full syntax round-trip decode for:
 *      - H.264 Constrained Baseline (profile_idc=66, CAVLC, cropping 1088->1080)
 *      - H.264 Main (profile_idc=77, CABAC, B-frames/POC type 0, weighted pred)
 *      - H.264 High (profile_idc=100, transform_8x8, custom 4x4 & 8x8 IQ matrices,
 *                    distinct second_chroma_qp_index_offset)
 *   4. Annex-B frame assembly with raw slices, 3-byte start-code slices,
 *      4-byte start-code slices, multi-slice pictures, and non-zero slice PPS ID.
 */

#ifndef H264_BITSTREAM_STANDALONE
#define H264_BITSTREAM_STANDALONE
#endif
#include "h264_bitstream.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------- Independent H.264 RBSP Bitreader for Round-Trip Verification ---------- */

struct test_br {
	uint8_t rbsp[1024];
	size_t rbsp_len;
	size_t bit_pos;
};

static void test_ebsp_to_rbsp(const uint8_t *nal, size_t nal_len, struct test_br *br)
{
	size_t i;
	int zeros = 0;

	memset(br, 0, sizeof(*br));
	/* Verify no illegal unescaped 00 00 00 / 00 00 01 / 00 00 02 sequences in payload */
	for (i = 0; i < nal_len; i++) {
		uint8_t b = nal[i];
		if (zeros >= 2 && b <= 0x02) {
			fprintf(stderr, "FAIL: unescaped 00 00 %02x at offset %zu\n", b, i);
			exit(1);
		}
		if (zeros >= 2 && b == 0x03) {
			/* EPB must be followed by 00, 01, 02, or 03 */
			assert(i + 1 < nal_len && nal[i + 1] <= 0x03);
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
	while (br_u(br, 1) == 0) {
		zeros++;
		assert(zeros <= 31);
	}
	if (zeros == 0)
		return 0;
	return ((1U << zeros) - 1U) + br_u(br, zeros);
}

static int32_t br_se(struct test_br *br)
{
	uint32_t c = br_ue(br);
	if (c & 1U)
		return (int32_t)((c + 1U) / 2U);
	return -(int32_t)(c / 2U);
}

static void br_check_trailing(struct test_br *br)
{
	assert(br_u(br, 1) == 1U);
	while ((br->bit_pos & 7U) != 0)
		assert(br_u(br, 1) == 0U);
	assert((br->bit_pos >> 3) == br->rbsp_len);
}

/* ---------- Test Cases ---------- */

static void test_exp_golomb_and_epb(void)
{
	uint8_t raw[64];
	struct h264_bitwriter bw;
	uint8_t nal[128];
	size_t nal_len = 0;
	struct test_br br;
	uint32_t u_vals[] = { 0, 1, 2, 3, 7, 15, 119, 255, 1024 };
	int32_t s_vals[] = { 0, 1, -1, 2, -2, 12, -12, 127, -128 };
	size_t i;

	h264_bitwriter_init(&bw, raw, sizeof(raw));
	for (i = 0; i < sizeof(u_vals) / sizeof(u_vals[0]); i++)
		assert(h264_bitwriter_put_ue(&bw, u_vals[i]) == 0);
	for (i = 0; i < sizeof(s_vals) / sizeof(s_vals[0]); i++)
		assert(h264_bitwriter_put_se(&bw, s_vals[i]) == 0);
	assert(h264_bitwriter_rbsp_trailing_bits(&bw) == 0);

	assert(h264_rbsp_to_annexb_nal(0x67, raw, h264_bitwriter_byte_size(&bw),
				       nal, sizeof(nal), &nal_len) == 0);
	assert(nal_len > 5);
	assert(nal[0] == 0x00 && nal[1] == 0x00 && nal[2] == 0x00 && nal[3] == 0x01);
	assert(nal[4] == 0x67);

	test_ebsp_to_rbsp(nal + 5, nal_len - 5, &br);
	for (i = 0; i < sizeof(u_vals) / sizeof(u_vals[0]); i++)
		assert(br_ue(&br) == u_vals[i]);
	for (i = 0; i < sizeof(s_vals) / sizeof(s_vals[0]); i++)
		assert(br_se(&br) == s_vals[i]);
	br_check_trailing(&br);

	/* Explicit emulation prevention byte test: 00 00 00, 00 00 01, 00 00 02, 00 00 03, 00 00 04 */
	const uint8_t evil_rbsp[] = {
		0x00, 0x00, 0x00,
		0x00, 0x00, 0x01,
		0x00, 0x00, 0x02,
		0x00, 0x00, 0x03,
		0x00, 0x00, 0x04,
	};
	assert(h264_rbsp_to_annexb_nal(0x68, evil_rbsp, sizeof(evil_rbsp),
				       nal, sizeof(nal), &nal_len) == 0);
	/* 4 start code + 1 header + 15 payload + EPB bytes (must be > 20) */
	assert(nal_len > 4 + 1 + sizeof(evil_rbsp));
	test_ebsp_to_rbsp(nal + 5, nal_len - 5, &br);
	assert(br.rbsp_len == sizeof(evil_rbsp));
	assert(memcmp(br.rbsp, evil_rbsp, sizeof(evil_rbsp)) == 0);

	printf("[PASS] test_exp_golomb_and_epb\n");
}

static void make_1080p_pic(VAPictureParameterBufferH264 *pic,
			   bool cabac, bool transform_8x8, uint8_t num_refs)
{
	memset(pic, 0, sizeof(*pic));
	pic->picture_width_in_mbs_minus1 = 119;  /* 120 * 16 = 1920 */
	pic->picture_height_in_mbs_minus1 = 67;  /* 68 * 16 = 1088 (crops to 1080) */
	pic->bit_depth_luma_minus8 = 0;
	pic->bit_depth_chroma_minus8 = 0;
	pic->num_ref_frames = num_refs;
	pic->seq_fields.bits.chroma_format_idc = 1;
	pic->seq_fields.bits.frame_mbs_only_flag = 1;
	pic->seq_fields.bits.direct_8x8_inference_flag = 1;
	pic->seq_fields.bits.log2_max_frame_num_minus4 = 0;
	pic->seq_fields.bits.pic_order_cnt_type = 0;
	pic->seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = 2;
	pic->pic_init_qp_minus26 = -3;
	pic->pic_init_qs_minus26 = 0;
	pic->chroma_qp_index_offset = -2;
	pic->second_chroma_qp_index_offset = transform_8x8 ? 2 : -2;
	pic->pic_fields.bits.entropy_coding_mode_flag = cabac ? 1 : 0;
	pic->pic_fields.bits.weighted_pred_flag = cabac ? 1 : 0;
	pic->pic_fields.bits.weighted_bipred_idc = cabac ? 2 : 0;
	pic->pic_fields.bits.transform_8x8_mode_flag = transform_8x8 ? 1 : 0;
	pic->pic_fields.bits.deblocking_filter_control_present_flag = 1;
	pic->pic_fields.bits.constrained_intra_pred_flag = 0;
	pic->pic_fields.bits.pic_order_present_flag = 0;
	pic->pic_fields.bits.redundant_pic_cnt_present_flag = 0;
}

static void verify_sps_1080p(const uint8_t *nal, size_t nal_len,
			     uint8_t exp_profile, uint8_t exp_constraints,
			     uint8_t exp_refs)
{
	struct test_br br;
	uint8_t profile_idc, constraints, level_idc;

	assert(nal_len > 5);
	assert(nal[0] == 0x00 && nal[1] == 0x00 && nal[2] == 0x00 && nal[3] == 0x01);
	assert(nal[4] == 0x67);

	test_ebsp_to_rbsp(nal + 5, nal_len - 5, &br);

	profile_idc = (uint8_t)br_u(&br, 8);
	constraints = (uint8_t)br_u(&br, 8);
	level_idc = (uint8_t)br_u(&br, 8);
	assert(profile_idc == exp_profile);
	assert(constraints == exp_constraints);
	assert(level_idc == 41);
	assert(br_ue(&br) == 0); /* seq_parameter_set_id */

	if (profile_idc == 100) {
		assert(br_ue(&br) == 1); /* chroma_format_idc = 4:2:0 */
		assert(br_ue(&br) == 0); /* bit_depth_luma_minus8 */
		assert(br_ue(&br) == 0); /* bit_depth_chroma_minus8 */
		assert(br_u(&br, 1) == 0); /* qpprime_y_zero_transform_bypass_flag */
		assert(br_u(&br, 1) == 0); /* seq_scaling_matrix_present_flag */
	}

	assert(br_ue(&br) == 0); /* log2_max_frame_num_minus4 */
	assert(br_ue(&br) == 0); /* pic_order_cnt_type */
	assert(br_ue(&br) == 2); /* log2_max_pic_order_cnt_lsb_minus4 */
	assert(br_ue(&br) == exp_refs); /* max_num_ref_frames */
	assert(br_u(&br, 1) == 0); /* gaps_in_frame_num_value_allowed_flag */
	assert(br_ue(&br) == 119); /* pic_width_in_mbs_minus1 */
	assert(br_ue(&br) == 67);  /* pic_height_in_map_units_minus1 */
	assert(br_u(&br, 1) == 1); /* frame_mbs_only_flag */
	assert(br_u(&br, 1) == 1); /* direct_8x8_inference_flag */
	assert(br_u(&br, 1) == 1); /* frame_cropping_flag */
	assert(br_ue(&br) == 0);   /* crop_left */
	assert(br_ue(&br) == 0);   /* crop_right */
	assert(br_ue(&br) == 0);   /* crop_top */
	assert(br_ue(&br) == 4);   /* crop_bottom = (1088 - 1080) / 2 */
	assert(br_u(&br, 1) == 0); /* vui_parameters_present_flag */
	br_check_trailing(&br);
}

static void decode_scaling_list(struct test_br *br, uint8_t *out, size_t n)
{
	int last_scale = 8, next_scale = 8;
	size_t j;

	for (j = 0; j < n; j++) {
		if (next_scale != 0) {
			int delta = br_se(br);
			assert(delta >= -128 && delta <= 127);
			next_scale = (last_scale + delta + 256) % 256;
		}
		out[j] = (uint8_t)((next_scale == 0) ? last_scale : next_scale);
		last_scale = out[j];
	}
}

static void test_1080p_profiles(void)
{
	VAPictureParameterBufferH264 pic;
	VASliceParameterBufferH264 slice;
	VAIQMatrixBufferH264 iq;
	uint8_t sps[256], pps[768];
	size_t sps_len = 0, pps_len = 0;
	struct test_br br;
	int i, j;

	memset(&slice, 0, sizeof(slice));
	slice.num_ref_idx_l0_active_minus1 = 3;
	slice.num_ref_idx_l1_active_minus1 = 1;

	/* 1. Constrained Baseline 1920x1080 */
	make_1080p_pic(&pic, false, false, 1);
	assert(h264_build_sps_nal(VAProfileH264ConstrainedBaseline, 1920, 1080,
				  &pic, sps, sizeof(sps), &sps_len) == 0);
	verify_sps_1080p(sps, sps_len, 66, 0xC0, 1);

	assert(h264_build_pps_nal(VAProfileH264ConstrainedBaseline, 0,
				  &pic, &slice, NULL, pps, sizeof(pps), &pps_len) == 0);
	assert(pps[0] == 0x00 && pps[1] == 0x00 && pps[2] == 0x00 && pps[3] == 0x01 && pps[4] == 0x68);
	test_ebsp_to_rbsp(pps + 5, pps_len - 5, &br);
	assert(br_ue(&br) == 0);  /* pps_id */
	assert(br_ue(&br) == 0);  /* sps_id */
	assert(br_u(&br, 1) == 0); /* CAVLC */
	assert(br_u(&br, 1) == 0); /* bottom_field_pic_order */
	assert(br_ue(&br) == 0);  /* num_slice_groups_minus1 */
	assert(br_ue(&br) == 3);  /* num_ref_idx_l0_default_active_minus1 */
	assert(br_ue(&br) == 1);  /* num_ref_idx_l1_default_active_minus1 */
	assert(br_u(&br, 1) == 0); /* weighted_pred_flag */
	assert(br_u(&br, 2) == 0); /* weighted_bipred_idc */
	assert(br_se(&br) == -3); /* pic_init_qp_minus26 */
	assert(br_se(&br) == 0);  /* pic_init_qs_minus26 */
	assert(br_se(&br) == -2); /* chroma_qp_index_offset */
	assert(br_u(&br, 1) == 1); /* deblocking_filter_control_present_flag */
	assert(br_u(&br, 1) == 0); /* constrained_intra_pred_flag */
	assert(br_u(&br, 1) == 0); /* redundant_pic_cnt_present_flag */
	br_check_trailing(&br);

	/* 2. Main 1920x1080 */
	make_1080p_pic(&pic, true, false, 4);
	assert(h264_build_sps_nal(VAProfileH264Main, 1920, 1080,
				  &pic, sps, sizeof(sps), &sps_len) == 0);
	verify_sps_1080p(sps, sps_len, 77, 0x40, 4);

	assert(h264_build_pps_nal(VAProfileH264Main, 2,
				  &pic, &slice, NULL, pps, sizeof(pps), &pps_len) == 0);
	test_ebsp_to_rbsp(pps + 5, pps_len - 5, &br);
	assert(br_ue(&br) == 2);  /* pps_id */
	assert(br_ue(&br) == 0);  /* sps_id */
	assert(br_u(&br, 1) == 1); /* CABAC */
	assert(br_u(&br, 1) == 0);
	assert(br_ue(&br) == 0);
	assert(br_ue(&br) == 3);
	assert(br_ue(&br) == 1);
	assert(br_u(&br, 1) == 1); /* weighted_pred_flag */
	assert(br_u(&br, 2) == 2); /* weighted_bipred_idc */
	assert(br_se(&br) == -3);
	assert(br_se(&br) == 0);
	assert(br_se(&br) == -2);
	assert(br_u(&br, 1) == 1);
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 1) == 0);
	br_check_trailing(&br);

	/* 3. High 1920x1080 with transform_8x8 + custom 4x4 & 8x8 scaling matrices */
	make_1080p_pic(&pic, true, true, 4);
	for (i = 0; i < 6; i++)
		for (j = 0; j < 16; j++)
			iq.ScalingList4x4[i][j] = (uint8_t)(6 + i * 5 + j * 3);
	for (i = 0; i < 2; i++)
		for (j = 0; j < 64; j++)
			iq.ScalingList8x8[i][j] = (uint8_t)(8 + ((i * 37 + j * 7) % 240));

	assert(h264_build_sps_nal(VAProfileH264High, 1920, 1080,
				  &pic, sps, sizeof(sps), &sps_len) == 0);
	verify_sps_1080p(sps, sps_len, 100, 0x00, 4);

	assert(h264_build_pps_nal(VAProfileH264High, 0,
				  &pic, &slice, &iq, pps, sizeof(pps), &pps_len) == 0);
	test_ebsp_to_rbsp(pps + 5, pps_len - 5, &br);
	assert(br_ue(&br) == 0);
	assert(br_ue(&br) == 0);
	assert(br_u(&br, 1) == 1);
	assert(br_u(&br, 1) == 0);
	assert(br_ue(&br) == 0);
	assert(br_ue(&br) == 3);
	assert(br_ue(&br) == 1);
	assert(br_u(&br, 1) == 1);
	assert(br_u(&br, 2) == 2);
	assert(br_se(&br) == -3);
	assert(br_se(&br) == 0);
	assert(br_se(&br) == -2);
	assert(br_u(&br, 1) == 1);
	assert(br_u(&br, 1) == 0);
	assert(br_u(&br, 1) == 0);
	/* High extension */
	assert(br_u(&br, 1) == 1); /* transform_8x8_mode_flag */
	assert(br_u(&br, 1) == 1); /* pic_scaling_matrix_present_flag */
	for (i = 0; i < 6; i++) {
		uint8_t decoded[16];
		assert(br_u(&br, 1) == 1);
		decode_scaling_list(&br, decoded, 16);
		assert(memcmp(decoded, iq.ScalingList4x4[i], 16) == 0);
	}
	for (i = 0; i < 2; i++) {
		uint8_t decoded[64];
		assert(br_u(&br, 1) == 1);
		decode_scaling_list(&br, decoded, 64);
		assert(memcmp(decoded, iq.ScalingList8x8[i], 64) == 0);
	}
	assert(br_se(&br) == 2); /* second_chroma_qp_index_offset */
	br_check_trailing(&br);

	printf("[PASS] test_1080p_profiles (Baseline, Main, High + IQ matrices)\n");
}

static void test_frame_assembly_and_pps_id(void)
{
	VAPictureParameterBufferH264 pic;
	VASliceParameterBufferH264 sp0, sp1;
	struct h264_bitwriter bw;
	uint8_t slice0_rbsp[16], slice0_nal[32];
	size_t slice0_nal_len = 0;
	uint8_t slice1_raw[12];
	struct h264_slice_input slices[2];
	struct h264_annexb_buf au = { 0 };
	size_t cursor = 0;
	const uint8_t *nal_ptr = NULL;
	size_t nal_len = 0;
	struct test_br br;

	make_1080p_pic(&pic, true, false, 2);

	/* Synthesize a slice header whose pic_parameter_set_id == 3:
	 * first_mb_in_slice=0 (ue), slice_type=7 (IDR, ue), pps_id=3 (ue)
	 */
	h264_bitwriter_init(&bw, slice0_rbsp, sizeof(slice0_rbsp));
	assert(h264_bitwriter_put_ue(&bw, 0) == 0);
	assert(h264_bitwriter_put_ue(&bw, 7) == 0);
	assert(h264_bitwriter_put_ue(&bw, 3) == 0);
	assert(h264_bitwriter_put_bits(&bw, 0xAB, 8) == 0);
	assert(h264_bitwriter_rbsp_trailing_bits(&bw) == 0);
	assert(h264_rbsp_to_annexb_nal(0x65, slice0_rbsp, h264_bitwriter_byte_size(&bw),
				       slice0_nal, sizeof(slice0_nal), &slice0_nal_len) == 0);

	/* Pass slice 0 with a 3-byte start code prefix (slice0_nal + 1) to test stripping */
	memset(&sp0, 0, sizeof(sp0));
	sp0.slice_data_offset = 1;
	sp0.slice_data_size = (uint32_t)(slice0_nal_len - 1);
	sp0.num_ref_idx_l0_active_minus1 = 1;

	/* Pass slice 1 without start code, starting at offset 2 */
	memset(&sp1, 0, sizeof(sp1));
	memset(slice1_raw, 0xEE, sizeof(slice1_raw));
	slice1_raw[2] = 0x65;
	slice1_raw[3] = 0x11;
	slice1_raw[4] = 0x22;
	slice1_raw[5] = 0x33;
	sp1.slice_data_offset = 2;
	sp1.slice_data_size = 4;

	slices[0].param = &sp0;
	slices[0].data = slice0_nal;
	slices[0].data_len = slice0_nal_len;
	slices[1].param = &sp1;
	slices[1].data = slice1_raw;
	slices[1].data_len = sizeof(slice1_raw);

	assert(h264_assemble_frame(VAProfileH264Main, 1920, 1080, &pic, NULL,
				   slices, 2, true, &au) == 0);

	/* Expect exactly 4 NAL units: SPS (7), PPS (8 with pps_id=3), Slice0 (5), Slice1 (5) */
	assert(h264_next_annexb_nal(au.data, au.size, &cursor, &nal_ptr, &nal_len));
	assert((nal_ptr[0] & 0x1fU) == 7U);

	assert(h264_next_annexb_nal(au.data, au.size, &cursor, &nal_ptr, &nal_len));
	assert((nal_ptr[0] & 0x1fU) == 8U);
	test_ebsp_to_rbsp(nal_ptr + 1, nal_len - 1, &br);
	assert(br_ue(&br) == 3U); /* Automatically matched slice's pps_id=3! */

	assert(h264_next_annexb_nal(au.data, au.size, &cursor, &nal_ptr, &nal_len));
	assert((nal_ptr[0] & 0x1fU) == 5U);
	assert(nal_len == slice0_nal_len - 4);
	assert(memcmp(nal_ptr, slice0_nal + 4, nal_len) == 0);

	assert(h264_next_annexb_nal(au.data, au.size, &cursor, &nal_ptr, &nal_len));
	assert((nal_ptr[0] & 0x1fU) == 5U);
	assert(nal_len == 4);
	assert(nal_ptr[1] == 0x11 && nal_ptr[2] == 0x22 && nal_ptr[3] == 0x33);

	assert(!h264_next_annexb_nal(au.data, au.size, &cursor, &nal_ptr, &nal_len));

	h264_annexb_buf_free(&au);
	printf("[PASS] test_frame_assembly_and_pps_id\n");
}

int main(void)
{
	test_exp_golomb_and_epb();
	test_1080p_profiles();
	test_frame_assembly_and_pps_id();
	printf("ALL H264 BITSTREAM TESTS PASSED\n");
	return 0;
}
