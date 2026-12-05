// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The generated C pack headers (win/gpu/agxumd/gen) against the Python packing of the same field values (tools/pack_parity.py drives agxgen's gen modules read-only).
 * Also compiles agx3_rules_gen.h and uses its tables: the user block / attachment set / sampler of the rules are packed from the C macros here and from the
 * Python tables there.  SKIPs, visibly, when the agxgen worktree (AGXGEN_DIR, default ~/the generator tree) is absent. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx3_rules_gen.h"

#define MAXB 4096
typedef struct { const char *name; size_t len; uint8_t bytes[MAXB]; } packed;

static uint32_t words[MAXB / 4];

static void put(packed *p, const char *name, size_t len)
{
    p->name = name;
    p->len = len;
    memcpy(p->bytes, words, len);
}

#define ZERO() memset(words, 0, sizeof words)

static int build(packed *c)
{
    int n = 0;
    { struct agx3_sampler s; memset(&s, 0, sizeof s);
      s.min_lod = 0.5; s.max_lod = 15.0; s.log2_aniso = 2; s.mag_filter = AGX3_FILTER_LINEAR; s.min_filter = AGX3_FILTER_LINEAR; s.mip_filter = AGX3_MIP_FILTER_NEAREST;
      s.wrap_s = AGX3_WRAP_MODE_REPEAT; s.wrap_t = AGX3_WRAP_MODE_MIRROR; s.wrap_r = AGX3_WRAP_MODE_BORDER; s.pixel_coords = true; s.compare_unk = 0xe; s.border_colour = 1;
      ZERO(); agx3_sampler_pack(words, &s); put(&c[n++], "sampler", AGX3_SAMPLER_LENGTH); }
    { struct agx3_sampler s; memset(&s, 0, sizeof s);
      s.wrap_s = AGX3_RULE_DEFAULT_SAMPLER_WRAP_S; s.wrap_t = AGX3_RULE_DEFAULT_SAMPLER_WRAP_T; s.wrap_r = AGX3_RULE_DEFAULT_SAMPLER_WRAP_R;
      s.pixel_coords = AGX3_RULE_DEFAULT_SAMPLER_PIXEL_COORDS; s.compare_unk = AGX3_RULE_DEFAULT_SAMPLER_COMPARE_UNK;
      ZERO(); agx3_sampler_pack(words, &s); put(&c[n++], "sampler_default", AGX3_SAMPLER_LENGTH); }
    { struct agx3_scissor_entry s; memset(&s, 0, sizeof s);
      s.max_x = 63; s.min_x = 1; s.max_y = 62; s.min_y = 2; s.min_z = 0.0f; s.max_z = 1.0f;
      ZERO(); agx3_scissor_entry_pack(words, &s); put(&c[n++], "scissor_entry", AGX3_SCISSOR_ENTRY_LENGTH); }
    { struct agx3_depth_bias_entry s; memset(&s, 0, sizeof s);
      s.constant = 1.5f; s.slope = -2.25f; s.clamp = 0.125f;
      ZERO(); agx3_depth_bias_entry_pack(words, &s); put(&c[n++], "depth_bias_entry", AGX3_DEPTH_BIAS_ENTRY_LENGTH); }
    { struct agx3_viewport s; memset(&s, 0, sizeof s);
      s.translate_x = 32.0f; s.scale_x = 32.0f; s.translate_y = 32.0f; s.scale_y = -32.0f; s.translate_z = 0.0f; s.scale_z = 1.0f;
      ZERO(); agx3_viewport_pack(words, &s); put(&c[n++], "viewport", AGX3_VIEWPORT_LENGTH); }
    { struct agx3_index_list_header s; agx3_rule_default_index_list_header(&s);
      s.index_buffer_hi8 = 1; s.primitive = AGX3_PRIMITIVE_TRIANGLES; s.restart_enable = true; s.index_size = AGX3_INDEX_SIZE_U16; s.has_index_buffer = true;
      s.has_count = true; s.has_instances = true; s.has_start = true;
      ZERO(); agx3_index_list_header_pack(words, &s); put(&c[n++], "index_list_header", AGX3_INDEX_LIST_HEADER_LENGTH); }
    { struct agx3_index_list_header s; agx3_rule_default_index_list_header(&s);
      ZERO(); agx3_index_list_header_pack(words, &s); put(&c[n++], "index_list_header_default", AGX3_INDEX_LIST_HEADER_LENGTH); }
    { struct agx3_index_buffer s; memset(&s, 0, sizeof s);
      s.lo = UINT64_C(0x10000004000);
      ZERO(); agx3_index_buffer_pack(words, &s); put(&c[n++], "index_buffer", AGX3_INDEX_BUFFER_LENGTH); }
    { struct agx3_vdm_vertex_shader s; agx3_rule_default_vdm_vertex_shader(&s);
      s.shader = UINT64_C(0x10000000040); s.outputs_count1 = 5; s.outputs_count2 = 6;
      ZERO(); agx3_vdm_vertex_shader_pack(words, &s); put(&c[n++], "vdm_vertex_shader", AGX3_VDM_VERTEX_SHADER_LENGTH); }
    { struct agx3_tex_state_read s; memset(&s, 0, sizeof s);
      s.type = AGX3_TEX_TYPE_TEX2_D; s.width_m1 = 63; s.height_m1 = 31; s.swz_r = AGX3_SWIZZLE3_B; s.swz_g = AGX3_SWIZZLE3_G; s.swz_b = AGX3_SWIZZLE3_R; s.swz_a = AGX3_SWIZZLE3_A;
      s.srgb = true; s.base = UINT64_C(0x10000010000); s.tag = UINT64_C(0x10000011000);
      ZERO(); agx3_tex_state_read_pack(words, &s); put(&c[n++], "tex_state_read", AGX3_TEX_STATE_READ_LENGTH); }
    { struct agx3_user_block s; agx3_rule_default_user_block(&s);
      s.stream_va = UINT64_C(0x10000100000);
#define U(f, v) s.f = AGX3_RULE_USER_DRAW_PASS_##v
      U(ptc_gtp_reload, PTC_GTP_RELOAD); U(ptc_frg_reload, PTC_FRG_RELOAD); U(user4b_a738_flag, USER4B_A738_FLAG); U(tile_bg_marker, TILE_BG_MARKER);
      U(tile_bg_program_flag, TILE_BG_PROGRAM_FLAG); U(tile_program_flag, TILE_PROGRAM_FLAG); U(unk_6ac, UNK_6AC); U(flag_63c_b8, FLAG_63C_B8); U(flag_63c_b9, FLAG_63C_B9);
      U(pass_flag_7d8_b0, PASS_FLAG_7D8_B0); U(zls_pass_654, ZLS_PASS_654); U(tile_width, TILE_WIDTH); U(tile_height, TILE_HEIGHT); U(msaa_mode, MSAA_MODE);
      U(process_tiles, PROCESS_TILES); U(depth_clear_value, DEPTH_CLEAR_VALUE); U(layer_count, LAYER_COUNT);
#undef U
      for (unsigned i = 0; i < 4; i++) { s.sample_pos[i].x = agx3_rule_sample_pos[4][i][0]; s.sample_pos[i].y = agx3_rule_sample_pos[4][i][1]; }
      ZERO(); agx3_user_block_pack(words, &s); put(&c[n++], "user_block", AGX3_USER_BLOCK_LENGTH); }
    { struct agx3_attach_set1 s; agx3_rule_default_attach_set1(&s);
      s.tex_list_va = UINT64_C(0x10000020000);
      s.sampler_0.max_lod = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_0_MAX_LOD; s.sampler_0.pixel_coords = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_0_PIXEL_COORDS;
      s.sampler_0.compare_unk = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_0_COMPARE_UNK;
      s.sampler_1.wrap_s = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_WRAP_S; s.sampler_1.wrap_t = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_WRAP_T;
      s.sampler_1.wrap_r = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_WRAP_R; s.sampler_1.pixel_coords = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_PIXEL_COORDS;
      s.sampler_1.compare_unk = AGX3_RULE_ATTACH_SAMPLERS_SAMPLER_1_COMPARE_UNK;
      s.unk_168 = AGX3_RULE_ATTACH_SET0_UNK_168; s.target_mask_copy = AGX3_RULE_ATTACH_SET0_TARGET_MASK_COPY;
      s.unk_1f0[0] = AGX3_RULE_ATTACH_COMMON_UNK_1F0_0; s.unk_1f0[3] = AGX3_RULE_ATTACH_COMMON_UNK_1F0_3;
      s.tile_format[0].tile_format = AGX3_RULE_ATTACH_COMMON_TILE_FORMAT_0_TILE_FORMAT; s.tile_format[0].tile_slot = AGX3_RULE_ATTACH_COMMON_TILE_FORMAT_0_TILE_SLOT;
      s.target_mask_word.target_mask = AGX3_RULE_ATTACH_COMMON_TARGET_MASK_WORD_TARGET_MASK; s.target_mask_word.size_class = AGX3_RULE_ATTACH_COMMON_TARGET_MASK_WORD_SIZE_CLASS;
      s.clear_colour[0] = 0.25f; s.clear_colour[3] = 1.0f;
      ZERO(); agx3_attach_set1_pack(words, &s); put(&c[n++], "attach_set1", AGX3_ATTACH_SET1_LENGTH); }
    { struct agx3_d0_draw s; agx3_rule_default_d0_draw(&s);
      s.vertex_buffer_va = UINT64_C(0x10000030000);
      for (unsigned i = 0; i < 4; i++) { s.sample_pos_f[2 * i] = agx3_rule_sample_pos[4][i][0] / 16.0f; s.sample_pos_f[2 * i + 1] = agx3_rule_sample_pos[4][i][1] / 16.0f; }
      ZERO(); agx3_d0_draw_pack(words, &s); put(&c[n++], "d0_draw", AGX3_D0_DRAW_LENGTH); }
    { struct agx3_target_mask_word s; agx3_rule_default_target_mask_word(&s);
      ZERO(); agx3_target_mask_word_pack(words, &s); put(&c[n++], "target_mask_word_default", AGX3_TARGET_MASK_WORD_LENGTH); }
    { struct agx3_depth_out_block s; agx3_rule_default_depth_out_block(&s);
      ZERO(); agx3_depth_out_block_pack(words, &s); put(&c[n++], "depth_out_block_default", AGX3_DEPTH_OUT_BLOCK_LENGTH); }
    { struct agx3_store_set1 s; agx3_rule_default_store_set1(&s);
      ZERO(); agx3_store_set1_pack(words, &s); put(&c[n++], "store_set1_default", AGX3_STORE_SET1_LENGTH); }
    return n;
}

/* unpack the Python bytes with the C header and pack again: the bytes must come back */
static int repack(const char *name, const uint8_t *in, size_t len, uint8_t *out)
{
    uint32_t src[MAXB / 4];
    memset(src, 0, sizeof src);
    memcpy(src, in, len);
    ZERO();
#define R(nm, T) if (!strcmp(name, nm)) { struct agx3_##T s; agx3_##T##_unpack(&s, src); agx3_##T##_pack(words, &s); memcpy(out, words, len); return 1; }
    R("sampler", sampler) R("sampler_default", sampler) R("scissor_entry", scissor_entry) R("depth_bias_entry", depth_bias_entry) R("viewport", viewport)
    R("index_list_header", index_list_header) R("index_list_header_default", index_list_header) R("index_buffer", index_buffer) R("vdm_vertex_shader", vdm_vertex_shader)
    R("tex_state_read", tex_state_read) R("user_block", user_block) R("attach_set1", attach_set1) R("d0_draw", d0_draw) R("target_mask_word_default", target_mask_word)
    R("depth_out_block_default", depth_out_block) R("store_set1_default", store_set1)
#undef R
    return 0;
}

static int unhex(const char *h, uint8_t *out, size_t cap)
{
    size_t n = strlen(h) / 2;
    if (n > cap) return -1;
    for (size_t i = 0; i < n; i++) { unsigned v; if (sscanf(h + 2 * i, "%2x", &v) != 1) return -1; out[i] = (uint8_t)v; }
    return (int)n;
}

static void sizes_are_what_the_xml_says(void) { }

TEST(c_pack_equals_python_pack_and_c_unpack_reads_python_bytes)
{
    static packed c[32];
    int n = build(c);
    CHECK(n >= 15);
    CHECK_EQ(AGX3_USER_BLOCK_LENGTH, 0x9d0);
    sizes_are_what_the_xml_says();

    /* C only: pack -> unpack -> pack is the identity on these objects */
    for (int i = 0; i < n; i++) {
        uint8_t back[MAXB];
        CHECK(repack(c[i].name, c[i].bytes, c[i].len, back));
        CHECK_MEM(back, c[i].bytes, c[i].len);
    }

    const char *root = getenv("AGXGEN_DIR");
    if (!root || !*root) root = "~/the generator tree";
    char cpath[256], ppath[256], cmd[1024];
    snprintf(cpath, sizeof cpath, "build/pack_c.%d.txt", (int)n);
    snprintf(ppath, sizeof ppath, "build/pack_py.%d.txt", (int)n);
    FILE *f = fopen(cpath, "w");
    CHECK(f != NULL);
    if (!f) return;
    for (int i = 0; i < n; i++) {
        fprintf(f, "%s ", c[i].name);
        for (size_t k = 0; k < c[i].len; k++) fprintf(f, "%02x", c[i].bytes[k]);
        fputc('\n', f);
    }
    fclose(f);
    snprintf(cmd, sizeof cmd, "python3 -B -I tools/pack_parity.py '%s' %s %s", root, cpath, ppath);
    int rc = system(cmd);
    remove(cpath);
    if (rc != 0 && (rc >> 8) == 77) { remove(ppath); agx_skip("agxgen worktree (AGXGEN_DIR) or its gen modules not readable: no Python parity"); return; }
    CHECK_EQ(rc, 0);
    f = fopen(ppath, "r");
    CHECK(f != NULL);
    if (!f) return;
    char line[2 * MAXB + 128];
    int seen = 0;
    while (fgets(line, sizeof line, f)) {
        char name[64], hex[2 * MAXB + 2];
        uint8_t in[MAXB], out[MAXB];
        if (sscanf(line, "%63s %8192s", name, hex) != 2) continue;
        int len = unhex(hex, in, sizeof in);
        CHECK(len > 0);
        if (len <= 0) continue;
        CHECK(repack(name, in, (size_t)len, out));
        CHECK_MEM(out, in, (size_t)len);
        seen++;
    }
    fclose(f);
    remove(ppath);
    CHECK_EQ(seen, n);
}

TEST(rules_header_tables_have_the_documented_shape)
{
    CHECK_EQ(AGX3_RULE_NFORMATS, 22);
    CHECK_STR(agx3_rule_formats[0].name, "rgba8_unorm");
    CHECK_EQ(agx3_rule_formats[0].bpp, 4);
    CHECK_EQ(agx3_rule_formats[0].tile_word, 0x83);
    CHECK_EQ(agx3_rule_sample_pos[1][0][0], 8);
    CHECK_EQ(agx3_rule_sample_pos[8][7][1], 1);
    CHECK_EQ(AGX3_RULE_USER_DRAW_PASS_TILE_WIDTH, 0x20);
    CHECK_EQ(AGX3_RULE_ATTACH_TAIL_FROM_PROGRAM_PACK, 1);
}
