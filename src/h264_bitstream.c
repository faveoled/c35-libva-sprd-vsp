/* SPDX-License-Identifier: MIT */
/*
 * H.264 VA-API stateless -> Annex-B bitstream reconstructor
 */

#include "h264_bitstream.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* ---------- Exp-Golomb Bitwriter ---------- */

void h264_bitwriter_init(struct h264_bitwriter *bw, uint8_t *buf, size_t cap)
{
	bw->buf = buf;
	bw->cap = cap;
	bw->bit_pos = 0;
	bw->overflow = false;
	if (buf && cap > 0)
		memset(buf, 0, cap);
}

int h264_bitwriter_put_bits(struct h264_bitwriter *bw, uint32_t val, int nbits)
{
	int i;

	if (!bw || nbits < 0 || nbits > 32)
		return -EINVAL;
	if (bw->overflow)
		return -ENOSPC;

	for (i = nbits - 1; i >= 0; i--) {
		size_t byte_idx = bw->bit_pos >> 3;
		unsigned int bit_shift = 7U - (unsigned int)(bw->bit_pos & 7U);
		if (byte_idx >= bw->cap) {
			bw->overflow = true;
			return -ENOSPC;
		}
		if ((val >> i) & 1U)
			bw->buf[byte_idx] |= (uint8_t)(1U << bit_shift);
		bw->bit_pos++;
	}
	return 0;
}

int h264_bitwriter_put_ue(struct h264_bitwriter *bw, uint32_t val)
{
	uint64_t v = (uint64_t)val + 1ULL;
	int leading_zeros = 0;
	uint64_t tmp = v;

	while (tmp > 1ULL) {
		tmp >>= 1;
		leading_zeros++;
	}

	if (leading_zeros > 0) {
		int rc = h264_bitwriter_put_bits(bw, 0, leading_zeros);
		if (rc < 0)
			return rc;
	}
	/* Leading 1 + remaining suffix bits (total leading_zeros + 1 bits) */
	if (leading_zeros + 1 <= 32)
		return h264_bitwriter_put_bits(bw, (uint32_t)v, leading_zeros + 1);

	/* Handle rare 33-bit edge case (val == UINT32_MAX) */
	if (h264_bitwriter_put_bits(bw, (uint32_t)(v >> 16), leading_zeros + 1 - 16) < 0)
		return -ENOSPC;
	return h264_bitwriter_put_bits(bw, (uint32_t)(v & 0xffffU), 16);
}

int h264_bitwriter_put_se(struct h264_bitwriter *bw, int32_t val)
{
	uint32_t code_num;

	if (val > 0)
		code_num = (uint32_t)val * 2U - 1U;
	else
		code_num = (uint32_t)(-(int64_t)val) * 2U;

	return h264_bitwriter_put_ue(bw, code_num);
}

int h264_bitwriter_rbsp_trailing_bits(struct h264_bitwriter *bw)
{
	int rc = h264_bitwriter_put_bits(bw, 1, 1);
	if (rc < 0)
		return rc;
	while ((bw->bit_pos & 7U) != 0) {
		rc = h264_bitwriter_put_bits(bw, 0, 1);
		if (rc < 0)
			return rc;
	}
	return 0;
}

size_t h264_bitwriter_byte_size(const struct h264_bitwriter *bw)
{
	return (bw->bit_pos + 7U) >> 3;
}

/* ---------- Emulation Prevention & Annex-B Framing ---------- */

int h264_rbsp_to_annexb_nal(uint8_t nal_header,
			    const uint8_t *rbsp, size_t rbsp_len,
			    uint8_t *out, size_t out_cap, size_t *out_len)
{
	size_t pos = 0;
	size_t i;
	int zero_run = 0;

	if (!out || !out_len || (rbsp_len > 0 && !rbsp))
		return -EINVAL;
	if (out_cap < 5)
		return -ENOSPC;

	out[pos++] = 0x00;
	out[pos++] = 0x00;
	out[pos++] = 0x00;
	out[pos++] = 0x01;
	out[pos++] = nal_header;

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

		if (b == 0x00)
			zero_run++;
		else
			zero_run = 0;
	}

	*out_len = pos;
	return 0;
}

/* ---------- Minimal Bitreader for Slice PPS ID Peeking ---------- */

struct h264_bitreader {
	const uint8_t *data;
	size_t len;
	size_t byte_pos;
	int bit_idx;
	int zero_run;
	bool eof;
};

static int h264_br_next_byte(struct h264_bitreader *br)
{
	while (br->byte_pos < br->len) {
		uint8_t b = br->data[br->byte_pos++];
		if (br->zero_run >= 2 && b == 0x03) {
			/* Skip emulation prevention byte */
			br->zero_run = 0;
			continue;
		}
		if (b == 0x00)
			br->zero_run++;
		else
			br->zero_run = 0;
		return (int)b;
	}
	br->eof = true;
	return -1;
}

static int h264_br_read_bit(struct h264_bitreader *br, uint8_t *cur_byte)
{
	if (br->bit_idx == 0) {
		int next = h264_br_next_byte(br);
		if (next < 0)
			return -1;
		*cur_byte = (uint8_t)next;
		br->bit_idx = 8;
	}
	br->bit_idx--;
	return (*cur_byte >> br->bit_idx) & 1;
}

static bool h264_br_read_ue(struct h264_bitreader *br, uint8_t *cur_byte, uint32_t *out)
{
	int leading_zeros = 0;
	uint32_t suffix = 0;
	int i, bit;

	while (true) {
		bit = h264_br_read_bit(br, cur_byte);
		if (bit < 0)
			return false;
		if (bit == 1)
			break;
		leading_zeros++;
		if (leading_zeros > 31)
			return false;
	}

	for (i = 0; i < leading_zeros; i++) {
		bit = h264_br_read_bit(br, cur_byte);
		if (bit < 0)
			return false;
		suffix = (suffix << 1) | (uint32_t)bit;
	}

	*out = ((1U << leading_zeros) - 1U) + suffix;
	return true;
}

static size_t h264_strip_start_code(const uint8_t *data, size_t len)
{
	if (len >= 4 && data[0] == 0x00 && data[1] == 0x00 &&
	    data[2] == 0x00 && data[3] == 0x01)
		return 4;
	if (len >= 3 && data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x01)
		return 3;
	return 0;
}

uint32_t h264_peek_slice_pps_id(const uint8_t *slice_data, size_t slice_len)
{
	struct h264_bitreader br;
	uint8_t cur_byte = 0;
	uint32_t first_mb = 0, slice_type = 0, pps_id = 0;
	size_t off;
	uint8_t nal_type;

	if (!slice_data || slice_len < 2)
		return 0;

	off = h264_strip_start_code(slice_data, slice_len);
	if (off >= slice_len)
		return 0;

	nal_type = slice_data[off] & 0x1fU;
	off++; /* skip NAL header */
	if (nal_type == 14 || nal_type == 20)
		off += 3; /* skip SVC/MVC header extension if present */
	if (off >= slice_len)
		return 0;

	memset(&br, 0, sizeof(br));
	br.data = slice_data + off;
	br.len = slice_len - off;

	if (!h264_br_read_ue(&br, &cur_byte, &first_mb))
		return 0;
	if (!h264_br_read_ue(&br, &cur_byte, &slice_type))
		return 0;
	if (!h264_br_read_ue(&br, &cur_byte, &pps_id))
		return 0;

	return (pps_id <= 255U) ? pps_id : 0U;
}

/* ---------- Profile / Level Helpers ---------- */

static uint8_t h264_select_profile_idc(VAProfile profile,
				       const VAPictureParameterBufferH264 *pic,
				       uint8_t *constraint_flags)
{
	bool need_high = false;

	if (pic->seq_fields.bits.chroma_format_idc != 1 ||
	    pic->bit_depth_luma_minus8 > 0 ||
	    pic->bit_depth_chroma_minus8 > 0 ||
	    pic->pic_fields.bits.transform_8x8_mode_flag ||
	    pic->second_chroma_qp_index_offset != pic->chroma_qp_index_offset) {
		need_high = true;
	}

	if (need_high) {
		*constraint_flags = 0x00;
		return 100; /* High */
	}

	switch (profile) {
	case VAProfileH264ConstrainedBaseline:
		*constraint_flags = 0xC0; /* constraint_set0_flag | constraint_set1_flag */
		return 66;
	case VSP_VA_PROFILE_H264_BASELINE:
		/* libva marks VAProfileH264Baseline deprecated, but the ABI value is
		 * stable; clients may still request it. Baseline allows B slices, so
		 * only constraint_set0_flag is set. */
		*constraint_flags = 0x80; /* constraint_set0_flag */
		return 66;
	case VAProfileH264Main:
		*constraint_flags = 0x40; /* constraint_set1_flag */
		return 77;
	case VAProfileH264High:
	default:
		*constraint_flags = 0x00;
		return 100;
	}
}

static uint8_t h264_select_level_idc(const VAPictureParameterBufferH264 *pic)
{
	uint32_t mb_w = (uint32_t)pic->picture_width_in_mbs_minus1 + 1U;
	uint32_t mb_h = ((uint32_t)pic->picture_height_in_mbs_minus1 + 1U) *
			(2U - pic->seq_fields.bits.frame_mbs_only_flag);
	uint32_t total_mbs = mb_w * mb_h;

	if (total_mbs <= 396U)
		return 30;
	if (total_mbs <= 1620U)
		return 30;
	if (total_mbs <= 3600U)
		return 31;
	if (total_mbs <= 5120U)
		return 32;
	if (total_mbs <= 8192U)
		return 41; /* 1920x1088 = 8160 MBs */
	return 51;
}

static bool h264_profile_has_high_sps(uint8_t profile_idc)
{
	return profile_idc == 100 || profile_idc == 110 || profile_idc == 122 ||
	       profile_idc == 244 || profile_idc == 44 || profile_idc == 83 ||
	       profile_idc == 86 || profile_idc == 118 || profile_idc == 128;
}

/* ---------- SPS Reconstruction (NAL type 7) ---------- */

int h264_build_sps_nal(VAProfile profile,
		       uint32_t visible_width, uint32_t visible_height,
		       const VAPictureParameterBufferH264 *pic,
		       uint8_t *out, size_t out_cap, size_t *out_len)
{
	uint8_t rbsp[128];
	struct h264_bitwriter bw;
	uint8_t constraint_flags = 0;
	uint8_t profile_idc;
	uint8_t level_idc;
	uint32_t frame_mbs_only;
	uint32_t coded_w, coded_h;
	uint32_t crop_right = 0, crop_bottom = 0;
	uint32_t chroma_idc;
	uint32_t crop_unit_x = 1, crop_unit_y = 1;
	int rc;

	if (!pic || !out || !out_len)
		return -EINVAL;

	h264_bitwriter_init(&bw, rbsp, sizeof(rbsp));

	profile_idc = h264_select_profile_idc(profile, pic, &constraint_flags);
	level_idc = h264_select_level_idc(pic);
	frame_mbs_only = pic->seq_fields.bits.frame_mbs_only_flag;
	chroma_idc = h264_profile_has_high_sps(profile_idc) ?
		     pic->seq_fields.bits.chroma_format_idc : 1U;

	/* profile_idc, constraint_set0..5 + reserved_zero_2bits, level_idc */
	if ((rc = h264_bitwriter_put_bits(&bw, profile_idc, 8)) < 0 ||
	    (rc = h264_bitwriter_put_bits(&bw, constraint_flags, 8)) < 0 ||
	    (rc = h264_bitwriter_put_bits(&bw, level_idc, 8)) < 0 ||
	    /* seq_parameter_set_id = 0 */
	    (rc = h264_bitwriter_put_ue(&bw, 0)) < 0)
		return rc;

	if (h264_profile_has_high_sps(profile_idc)) {
		if ((rc = h264_bitwriter_put_ue(&bw, chroma_idc)) < 0)
			return rc;
		if (chroma_idc == 3U) {
			rc = h264_bitwriter_put_bits(&bw,
				pic->seq_fields.bits.residual_colour_transform_flag, 1);
			if (rc < 0)
				return rc;
		}
		if ((rc = h264_bitwriter_put_ue(&bw, pic->bit_depth_luma_minus8)) < 0 ||
		    (rc = h264_bitwriter_put_ue(&bw, pic->bit_depth_chroma_minus8)) < 0 ||
		    /* qpprime_y_zero_transform_bypass_flag = 0 */
		    (rc = h264_bitwriter_put_bits(&bw, 0, 1)) < 0 ||
		    /* seq_scaling_matrix_present_flag = 0 (matrices emitted in PPS) */
		    (rc = h264_bitwriter_put_bits(&bw, 0, 1)) < 0)
			return rc;
	}

	if ((rc = h264_bitwriter_put_ue(&bw, pic->seq_fields.bits.log2_max_frame_num_minus4)) < 0 ||
	    (rc = h264_bitwriter_put_ue(&bw, pic->seq_fields.bits.pic_order_cnt_type)) < 0)
		return rc;

	if (pic->seq_fields.bits.pic_order_cnt_type == 0) {
		rc = h264_bitwriter_put_ue(&bw,
			pic->seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4);
		if (rc < 0)
			return rc;
	} else if (pic->seq_fields.bits.pic_order_cnt_type == 1) {
		if ((rc = h264_bitwriter_put_bits(&bw,
				pic->seq_fields.bits.delta_pic_order_always_zero_flag, 1)) < 0 ||
		    (rc = h264_bitwriter_put_se(&bw, 0)) < 0 ||
		    (rc = h264_bitwriter_put_se(&bw, 0)) < 0 ||
		    (rc = h264_bitwriter_put_ue(&bw, 0)) < 0)
			return rc;
	}

	if ((rc = h264_bitwriter_put_ue(&bw, pic->num_ref_frames)) < 0 ||
	    (rc = h264_bitwriter_put_bits(&bw,
		    pic->seq_fields.bits.gaps_in_frame_num_value_allowed_flag, 1)) < 0 ||
	    (rc = h264_bitwriter_put_ue(&bw, pic->picture_width_in_mbs_minus1)) < 0 ||
	    (rc = h264_bitwriter_put_ue(&bw, pic->picture_height_in_mbs_minus1)) < 0 ||
	    (rc = h264_bitwriter_put_bits(&bw, frame_mbs_only, 1)) < 0)
		return rc;

	if (!frame_mbs_only) {
		rc = h264_bitwriter_put_bits(&bw,
			pic->seq_fields.bits.mb_adaptive_frame_field_flag, 1);
		if (rc < 0)
			return rc;
	}

	if ((rc = h264_bitwriter_put_bits(&bw,
		    pic->seq_fields.bits.direct_8x8_inference_flag, 1)) < 0)
		return rc;

	/* Frame cropping: ISO/IEC 14496-10 Table 6-1 & 7.4.2.1.1 */
	coded_w = ((uint32_t)pic->picture_width_in_mbs_minus1 + 1U) * 16U;
	coded_h = ((uint32_t)pic->picture_height_in_mbs_minus1 + 1U) * 16U * (2U - frame_mbs_only);

	if (chroma_idc == 0U ||
	    (chroma_idc == 3U && pic->seq_fields.bits.residual_colour_transform_flag)) {
		crop_unit_x = 1U;
		crop_unit_y = 2U - frame_mbs_only;
	} else {
		uint32_t sub_w = (chroma_idc == 1U || chroma_idc == 2U) ? 2U : 1U;
		uint32_t sub_h = (chroma_idc == 1U) ? 2U : 1U;
		crop_unit_x = sub_w;
		crop_unit_y = sub_h * (2U - frame_mbs_only);
	}

	if (visible_width > 0 && visible_width < coded_w)
		crop_right = (coded_w - visible_width) / crop_unit_x;
	if (visible_height > 0 && visible_height < coded_h)
		crop_bottom = (coded_h - visible_height) / crop_unit_y;

	if (crop_right > 0 || crop_bottom > 0) {
		if ((rc = h264_bitwriter_put_bits(&bw, 1, 1)) < 0 ||
		    (rc = h264_bitwriter_put_ue(&bw, 0)) < 0 ||
		    (rc = h264_bitwriter_put_ue(&bw, crop_right)) < 0 ||
		    (rc = h264_bitwriter_put_ue(&bw, 0)) < 0 ||
		    (rc = h264_bitwriter_put_ue(&bw, crop_bottom)) < 0)
			return rc;
	} else {
		if ((rc = h264_bitwriter_put_bits(&bw, 0, 1)) < 0)
			return rc;
	}

	/* vui_parameters_present_flag = 0 */
	if ((rc = h264_bitwriter_put_bits(&bw, 0, 1)) < 0 ||
	    (rc = h264_bitwriter_rbsp_trailing_bits(&bw)) < 0)
		return rc;

	/* NAL header 0x67: nal_ref_idc = 3, nal_unit_type = 7 (SPS) */
	return h264_rbsp_to_annexb_nal(0x67, rbsp, h264_bitwriter_byte_size(&bw),
				       out, out_cap, out_len);
}

/* ---------- PPS Reconstruction (NAL type 8) ---------- */

static int h264_write_scaling_list(struct h264_bitwriter *bw,
				   const uint8_t *list, size_t count)
{
	int last_scale = 8;
	size_t j;

	for (j = 0; j < count; j++) {
		int target = (list[j] == 0) ? 16 : (int)list[j];
		int delta = (target - last_scale + 256) % 256;
		int rc;

		if (delta > 127)
			delta -= 256;

		rc = h264_bitwriter_put_se(bw, delta);
		if (rc < 0)
			return rc;
		last_scale = target;
	}
	return 0;
}

int h264_build_pps_nal(VAProfile profile,
		       uint32_t pps_id,
		       const VAPictureParameterBufferH264 *pic,
		       const VASliceParameterBufferH264 *first_slice,
		       const VAIQMatrixBufferH264 *iq_matrix,
		       uint8_t *out, size_t out_cap, size_t *out_len)
{
	uint8_t rbsp[512];
	struct h264_bitwriter bw;
	uint8_t constraint_flags = 0;
	uint8_t profile_idc;
	uint32_t l0_default, l1_default;
	bool emit_high_ext;
	int rc;

	if (!pic || !out || !out_len || pps_id > 255U)
		return -EINVAL;

	h264_bitwriter_init(&bw, rbsp, sizeof(rbsp));
	profile_idc = h264_select_profile_idc(profile, pic, &constraint_flags);

	if (first_slice) {
		l0_default = first_slice->num_ref_idx_l0_active_minus1;
		l1_default = first_slice->num_ref_idx_l1_active_minus1;
	} else {
		l0_default = (pic->num_ref_frames > 0) ? (uint32_t)(pic->num_ref_frames - 1U) : 0U;
		l1_default = 0U;
	}
	if (l0_default > 31U)
		l0_default = 31U;
	if (l1_default > 31U)
		l1_default = 31U;

	/* pic_parameter_set_id, seq_parameter_set_id (= 0) */
	if ((rc = h264_bitwriter_put_ue(&bw, pps_id)) < 0 ||
	    (rc = h264_bitwriter_put_ue(&bw, 0)) < 0 ||
	    (rc = h264_bitwriter_put_bits(&bw, pic->pic_fields.bits.entropy_coding_mode_flag, 1)) < 0 ||
	    (rc = h264_bitwriter_put_bits(&bw, pic->pic_fields.bits.pic_order_present_flag, 1)) < 0 ||
	    /* num_slice_groups_minus1 = 0 (FMO not supported on VSP IP20) */
	    (rc = h264_bitwriter_put_ue(&bw, 0)) < 0 ||
	    (rc = h264_bitwriter_put_ue(&bw, l0_default)) < 0 ||
	    (rc = h264_bitwriter_put_ue(&bw, l1_default)) < 0 ||
	    (rc = h264_bitwriter_put_bits(&bw, pic->pic_fields.bits.weighted_pred_flag, 1)) < 0 ||
	    (rc = h264_bitwriter_put_bits(&bw, pic->pic_fields.bits.weighted_bipred_idc, 2)) < 0 ||
	    (rc = h264_bitwriter_put_se(&bw, pic->pic_init_qp_minus26)) < 0 ||
	    (rc = h264_bitwriter_put_se(&bw, pic->pic_init_qs_minus26)) < 0 ||
	    (rc = h264_bitwriter_put_se(&bw, pic->chroma_qp_index_offset)) < 0 ||
	    (rc = h264_bitwriter_put_bits(&bw,
		    pic->pic_fields.bits.deblocking_filter_control_present_flag, 1)) < 0 ||
	    (rc = h264_bitwriter_put_bits(&bw,
		    pic->pic_fields.bits.constrained_intra_pred_flag, 1)) < 0 ||
	    (rc = h264_bitwriter_put_bits(&bw,
		    pic->pic_fields.bits.redundant_pic_cnt_present_flag, 1)) < 0)
		return rc;

	emit_high_ext = h264_profile_has_high_sps(profile_idc) &&
			(pic->pic_fields.bits.transform_8x8_mode_flag ||
			 pic->second_chroma_qp_index_offset != pic->chroma_qp_index_offset ||
			 iq_matrix != NULL);

	if (emit_high_ext) {
		uint32_t t8x8 = pic->pic_fields.bits.transform_8x8_mode_flag;

		if ((rc = h264_bitwriter_put_bits(&bw, t8x8, 1)) < 0)
			return rc;

		if (iq_matrix) {
			int i;
			int num_lists = t8x8 ? 8 : 6;

			if ((rc = h264_bitwriter_put_bits(&bw, 1, 1)) < 0)
				return rc;
			for (i = 0; i < num_lists; i++) {
				/* pic_scaling_list_present_flag[i] = 1 */
				if ((rc = h264_bitwriter_put_bits(&bw, 1, 1)) < 0)
					return rc;
				if (i < 6)
					rc = h264_write_scaling_list(&bw,
						iq_matrix->ScalingList4x4[i], 16);
				else
					rc = h264_write_scaling_list(&bw,
						iq_matrix->ScalingList8x8[i - 6], 64);
				if (rc < 0)
					return rc;
			}
		} else {
			if ((rc = h264_bitwriter_put_bits(&bw, 0, 1)) < 0)
				return rc;
		}

		if ((rc = h264_bitwriter_put_se(&bw, pic->second_chroma_qp_index_offset)) < 0)
			return rc;
	}

	if ((rc = h264_bitwriter_rbsp_trailing_bits(&bw)) < 0)
		return rc;

	/* NAL header 0x68: nal_ref_idc = 3, nal_unit_type = 8 (PPS) */
	return h264_rbsp_to_annexb_nal(0x68, rbsp, h264_bitwriter_byte_size(&bw),
				       out, out_cap, out_len);
}

/* ---------- Dynamic Annex-B Buffer & Frame Assembly ---------- */

void h264_annexb_buf_reset(struct h264_annexb_buf *buf)
{
	if (buf)
		buf->size = 0;
}

void h264_annexb_buf_free(struct h264_annexb_buf *buf)
{
	if (!buf)
		return;
	free(buf->data);
	buf->data = NULL;
	buf->size = 0;
	buf->capacity = 0;
}

int h264_annexb_buf_append(struct h264_annexb_buf *buf, const uint8_t *data, size_t len)
{
	if (!buf || (len > 0 && !data))
		return -EINVAL;
	if (len == 0)
		return 0;

	if (len > SIZE_MAX - buf->size)
		return -ENOMEM;

	if (buf->size + len > buf->capacity) {
		size_t new_cap = (buf->capacity == 0) ? 4096U : buf->capacity;
		uint8_t *new_data;

		while (new_cap < buf->size + len) {
			if (new_cap > SIZE_MAX / 2U) {
				new_cap = buf->size + len;
				break;
			}
			new_cap *= 2U;
		}
		new_data = realloc(buf->data, new_cap);
		if (!new_data)
			return -ENOMEM;
		buf->data = new_data;
		buf->capacity = new_cap;
	}

	memcpy(buf->data + buf->size, data, len);
	buf->size += len;
	return 0;
}

int h264_assemble_frame(VAProfile profile,
			uint32_t visible_width, uint32_t visible_height,
			const VAPictureParameterBufferH264 *pic,
			const VAIQMatrixBufferH264 *iq_matrix,
			const struct h264_slice_input *slices, size_t num_slices,
			bool emit_sps_pps,
			struct h264_annexb_buf *out)
{
	static const uint8_t start_code[4] = { 0x00, 0x00, 0x00, 0x01 };
	size_t i;
	int rc;

	if (!pic || !slices || num_slices == 0 || !out)
		return -EINVAL;

	h264_annexb_buf_reset(out);

	if (emit_sps_pps) {
		uint8_t sps_nal[256];
		uint8_t pps_nal[768];
		size_t sps_len = 0, pps_len = 0;
		const VASliceParameterBufferH264 *first_slice = slices[0].param;
		uint32_t pps_id = 0;

		if (slices[0].data && slices[0].data_len > 0) {
			size_t sl_off = first_slice ? first_slice->slice_data_offset : 0;
			size_t sl_len = (first_slice && first_slice->slice_data_size > 0) ?
					first_slice->slice_data_size : slices[0].data_len;
			if (sl_off < slices[0].data_len) {
				if (sl_len > slices[0].data_len - sl_off)
					sl_len = slices[0].data_len - sl_off;
				pps_id = h264_peek_slice_pps_id(slices[0].data + sl_off, sl_len);
			}
		}

		rc = h264_build_sps_nal(profile, visible_width, visible_height,
					pic, sps_nal, sizeof(sps_nal), &sps_len);
		if (rc < 0)
			return rc;

		rc = h264_build_pps_nal(profile, pps_id, pic, first_slice, iq_matrix,
					pps_nal, sizeof(pps_nal), &pps_len);
		if (rc < 0)
			return rc;

		if ((rc = h264_annexb_buf_append(out, sps_nal, sps_len)) < 0 ||
		    (rc = h264_annexb_buf_append(out, pps_nal, pps_len)) < 0)
			return rc;
	}

	for (i = 0; i < num_slices; i++) {
		const uint8_t *raw = slices[i].data;
		size_t raw_len = slices[i].data_len;
		size_t off = 0, len = raw_len, sc_len;

		if (!raw || raw_len == 0)
			return -EINVAL;

		if (slices[i].param) {
			off = slices[i].param->slice_data_offset;
			len = slices[i].param->slice_data_size;
			if (off > raw_len || len == 0 || len > raw_len - off)
				return -EINVAL;
		}

		raw += off;
		sc_len = h264_strip_start_code(raw, len);
		raw += sc_len;
		len -= sc_len;
		if (len == 0)
			return -EINVAL;

		if ((rc = h264_annexb_buf_append(out, start_code, sizeof(start_code))) < 0 ||
		    (rc = h264_annexb_buf_append(out, raw, len)) < 0)
			return rc;
	}

	return 0;
}

/* ---------- Annex-B NAL Iterator ---------- */

static size_t find_start_code(const uint8_t *data, size_t len, size_t start, size_t *sc_len)
{
	size_t i;

	for (i = start; i + 2 < len; i++) {
		if (data[i] == 0x00 && data[i + 1] == 0x00) {
			if (data[i + 2] == 0x01) {
				*sc_len = 3;
				return i;
			}
			if (i + 3 < len && data[i + 2] == 0x00 && data[i + 3] == 0x01) {
				*sc_len = 4;
				return i;
			}
		}
	}
	return len;
}

bool h264_next_annexb_nal(const uint8_t *data, size_t len, size_t *cursor,
			  const uint8_t **nal_ptr, size_t *nal_len)
{
	size_t sc_pos, sc_len = 0, nal_start, next_sc, next_sc_len = 0;

	if (!data || !cursor || !nal_ptr || !nal_len || *cursor >= len)
		return false;

	sc_pos = find_start_code(data, len, *cursor, &sc_len);
	if (sc_pos >= len) {
		*cursor = len;
		return false;
	}

	nal_start = sc_pos + sc_len;
	next_sc = find_start_code(data, len, nal_start, &next_sc_len);

	*nal_ptr = data + nal_start;
	*nal_len = next_sc - nal_start;
	*cursor = next_sc;
	return *nal_len > 0;
}
