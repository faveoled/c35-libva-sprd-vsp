// SPDX-License-Identifier: MIT
// Annex B HEVC Main filter. Keep CABAC data intact and expand SPS RPS
// references.
#define GST_USE_UNSTABLE_API
#include <gst/codecparsers/gsth265parser.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(x)                                                             \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "Unsupported or invalid HEVC NAL %u: %s\n", serial, #x); \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)
static unsigned serial;
static GstH265Parser *parser;
enum { LIMIT = 16 * 1024 * 1024 };
static unsigned char nal[LIMIT + 4], rb[LIMIT], result[LIMIT + 4096];
static unsigned pos, end, written;

static unsigned bit(unsigned i) {
  REQUIRE(i < end);
  return (rb[i / 8] >> (7 - i % 8)) & 1;
}
static unsigned take(unsigned n) {
  REQUIRE(n <= 32 && n <= end - pos);
  unsigned x = 0;
  while (n--)
    x = (x << 1) | bit(pos++);
  return x;
}
static unsigned ue(void) {
  unsigned n = 0;
  while (!take(1))
    REQUIRE(++n < 31);
  return (1u << n) - 1 + take(n);
}
static void put(unsigned x) {
  REQUIRE(written < sizeof(result) * 8);
  unsigned i = written++;
  if (i % 8 == 0)
    result[i / 8] = 0;
  result[i / 8] |= (x & 1) << (7 - i % 8);
}
static void emit_ue(unsigned x) {
  REQUIRE(x < 0x7fffffff);
  unsigned n = 0;
  for (unsigned v = x + 1; v > 1; v >>= 1) {
    n++;
    put(0);
  }
  for (int i = n; i >= 0; i--)
    put((x + 1) >> i);
}
static void copy(unsigned a, unsigned b) {
  REQUIRE(a <= b && b <= end);
  while (a < b)
    put(bit(a++));
}
static void align_bits(void) {
  put(1);
  while (written % 8)
    put(0);
}
static void expand(const GstH265ShortTermRefPicSet *r) {
  REQUIRE(r->NumNegativePics + r->NumPositivePics <= 16);
  emit_ue(r->NumNegativePics);
  emit_ue(r->NumPositivePics);
  for (int dir = 0; dir < 2; dir++) {
    int64_t prev = 0;
    for (int j = 0; j < (dir ? r->NumPositivePics : r->NumNegativePics); j++) {
      int64_t delta = dir ? r->DeltaPocS1[j] : -(int64_t)r->DeltaPocS0[j];
      REQUIRE(delta > prev && delta - prev <= 32768);
      emit_ue(delta - prev - 1);
      put(dir ? r->UsedByCurrPicS1[j] : r->UsedByCurrPicS0[j]);
      prev = delta;
    }
  }
}
static void sps_header(GstH265SPS *s) {
  REQUIRE(!s->max_sub_layers_minus1 && !s->long_term_ref_pics_present_flag);
  REQUIRE(s->chroma_format_idc == 1 && !s->bit_depth_luma_minus8 &&
          !s->bit_depth_chroma_minus8);
  // SPS prefix, profile_tier_level, IDs, dimensions, crop and DPB.
  take(8);
  take(32);
  take(32);
  take(32);
  ue();
  ue();
  ue();
  ue();
  if (take(1))
    for (int i = 0; i < 4; i++)
      ue();
  ue();
  ue();
  ue();
  take(1);
  for (int i = 0; i < 9; i++)
    ue();
  if (take(1))
    REQUIRE(!take(1));
  take(2);
  if (take(1)) {
    take(8);
    ue();
    ue();
    take(1);
  }
  unsigned start = pos, count = ue();
  REQUIRE(count == s->num_short_term_ref_pic_sets && count <= 64);
  for (unsigned i = 0; i < count; i++) {
    if (i && take(1)) {
      take(1);
      ue();
      unsigned n = s->short_term_ref_pic_set[i - 1].NumDeltaPocs;
      REQUIRE(n <= 16);
      for (unsigned j = 0; j <= n; j++)
        if (!take(1))
          take(1);
    } else {
      unsigned a = ue(), b = ue();
      REQUIRE(a <= 16 && b <= 16 && a + b <= 16);
      for (unsigned j = 0; j < a + b; j++) {
        ue();
        take(1);
      }
    }
  }
  unsigned stop = end;
  while (stop > pos && !bit(stop - 1))
    stop--;
  REQUIRE(stop > pos);
  copy(0, start);
  emit_ue(0);
  copy(pos, stop - 1);
  align_bits();
}
static void slice_header(GstH265SliceHdr *sh, unsigned type) {
  GstH265PPS *p = sh->pps;
  GstH265SPS *s = p->sps;
  unsigned count = s->num_short_term_ref_pic_sets;
  REQUIRE(count > 0 && count <= 64 && sh->first_slice_segment_in_pic_flag);
  REQUIRE(take(1));
  if (type >= 16 && type <= 23)
    take(1);
  ue();
  take(p->num_extra_slice_header_bits);
  ue();
  if (p->output_flag_present_flag)
    take(1);
  take(s->log2_max_pic_order_cnt_lsb_minus4 + 4);
  unsigned indexed = take(1);
  REQUIRE(indexed == sh->short_term_ref_pic_set_sps_flag);
  copy(0, pos - 1);
  put(0);
  if (indexed) {
    unsigned n = 0;
    for (unsigned v = count - 1; v; v >>= 1)
      n++;
    unsigned idx = take(n);
    REQUIRE(idx < count && idx == sh->short_term_ref_pic_set_idx);
    expand(&s->short_term_ref_pic_set[idx]);
  } else {
    REQUIRE(sh->short_term_ref_pic_set_size > 0 &&
            sh->short_term_ref_pic_set_size <= end - pos);
    pos += sh->short_term_ref_pic_set_size;
    expand(&sh->short_term_ref_pic_sets);
  }
  REQUIRE(sh->header_size >= 8 * sh->n_emulation_prevention_bytes);
  unsigned cabac = sh->header_size - 8 * sh->n_emulation_prevention_bytes;
  REQUIRE(cabac % 8 == 0 && cabac <= end && cabac > pos);
  unsigned stop = cabac;
  while (stop > pos && !bit(stop - 1))
    stop--;
  REQUIRE(stop > pos && cabac - stop < 8);
  copy(pos, stop - 1);
  align_bits();
  REQUIRE(written / 8 + (end - cabac) / 8 <= sizeof(result));
  memcpy(result + written / 8, rb + cabac / 8, (end - cabac) / 8);
  written += end - cabac;
}
static void process(unsigned len) {
  serial++;
  REQUIRE(len >= 6);
  GstH265NalUnit n = {0};
  REQUIRE(gst_h265_parser_identify_nalu_unchecked(parser, nal, 0, len, &n) ==
          GST_H265_PARSER_OK);
  REQUIRE(n.offset == 4 && n.layer_id == 0);
  unsigned type = n.type;
  if (type >= 32 && type <= 34)
    REQUIRE(gst_h265_parser_parse_nal(parser, &n) == GST_H265_PARSER_OK);
  if (type == 33 || (type < 32 && type != 19 && type != 20)) {
    unsigned z = 0, m = 0;
    for (unsigned i = 6; i < len; i++) {
      if (z == 2 && nal[i] == 3) {
        z = 0;
        continue;
      }
      rb[m++] = nal[i];
      z = nal[i] ? 0 : z + 1;
    }
    pos = written = 0;
    end = m * 8;
    if (type == 33) {
      GstH265SPS *s = parser->last_sps;
      REQUIRE(s);
      if (s->num_short_term_ref_pic_sets)
        sps_header(s);
    } else {
      GstH265SliceHdr sh = {0};
      REQUIRE(gst_h265_parser_parse_slice_hdr(parser, &n, &sh) ==
              GST_H265_PARSER_OK);
      REQUIRE(sh.pps && sh.pps->sps);
      if (sh.pps->sps->num_short_term_ref_pic_sets)
        slice_header(&sh, type);
      gst_h265_slice_hdr_free(&sh);
    }
    if (written) {
      REQUIRE(fwrite(nal, 1, 6, stdout) == 6);
      z = 0;
      for (unsigned i = 0; i < written / 8; i++) {
        if (z == 2 && result[i] <= 3) {
          putchar(3);
          z = 0;
        }
        putchar(result[i]);
        z = result[i] ? 0 : z + 1;
      }
      REQUIRE(!ferror(stdout));
      return;
    }
  }
  REQUIRE(fwrite(nal, 1, len, stdout) == len);
}
int main(void) {
  gst_init(NULL, NULL);
  parser = gst_h265_parser_new();
  nal[3] = 1;
  unsigned len = 4, z = 0;
  int c;
  int started = 0;
  while ((c = getchar()) != EOF) {
    if (!c) {
      REQUIRE(++z < LIMIT);
      continue;
    }
    if (c == 1 && z >= 2) {
      if (started)
        process(len);
      len = 4;
      started = 1;
      z = 0;
      continue;
    }
    REQUIRE(started && len + z < sizeof(nal));
    while (z) {
      nal[len++] = 0;
      z--;
    }
    nal[len++] = c;
  }
  REQUIRE(started && !ferror(stdin));
  process(len);
  gst_h265_parser_free(parser);
  return fflush(stdout) != 0;
}
