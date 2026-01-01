// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3cc: command line front of the native compile path.
 *   agx3cc [--spirv --stage vs|ps|cs] [--rt-format rgba8_unorm|bgra8_unorm|rgba8_snorm|rgba8_srgb|r8_unorm|rg8_unorm|rgba32_float] [--blend OP,SRC,DST,OPA,SRCA,DSTA] [--write-mask N]
 *          [--vs-base col|none|uv|col_uv] [--fetch] [--vin NIRLOC=ATTRLOC]... [--vout NIRSLOT=BASEVARYING]... [--uav-base N]
 *          [--name X] -o DIR  FILE.cso
 * writes DIR/X.code.bin (the program), DIR/X.rec.bin (render stages: the code record) and prints the properties as `key value` lines.
 * Same inputs as frag/dxil_vs.py, frag/dxil_ps.py and the compute path (dxilfe-be + asm/kernelbytes.py); the bytes are the same. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define MKDIR(p) mkdir(p, 0777)
#endif
#include "agx3c.h"

static const struct { const char *n; enum agx3_rt_format f; } RTF[] = {
   {"rgba8_unorm", AGX3_RTF_RGBA8_UNORM}, {"bgra8_unorm", AGX3_RTF_BGRA8_UNORM}, {"rgba8_snorm", AGX3_RTF_RGBA8_SNORM}, {"rgba8_srgb", AGX3_RTF_RGBA8_SRGB},
   {"r8_unorm", AGX3_RTF_R8_UNORM}, {"a8_unorm", AGX3_RTF_A8_UNORM}, {"rg8_unorm", AGX3_RTF_RG8_UNORM}, {"rgba32_float", AGX3_RTF_RGBA32_FLOAT},
   {"bgra8_srgb", AGX3_RTF_BGRA8_SRGB}, {"rgba16_float", AGX3_RTF_RGBA16_FLOAT}, {"rg16_float", AGX3_RTF_RG16_FLOAT}, {"r16_float", AGX3_RTF_R16_FLOAT},
   {"r32_float", AGX3_RTF_R32_FLOAT}, {"r32_uint", AGX3_RTF_R32_UINT}, {"rgb10a2_unorm", AGX3_RTF_RGB10A2_UNORM},
   {"r8_snorm", AGX3_RTF_R8_SNORM},
   {"rg8_snorm", AGX3_RTF_RG8_SNORM},
   {"r8_uint", AGX3_RTF_R8_UINT},
   {"r8_sint", AGX3_RTF_R8_SINT},
   {"r16_unorm", AGX3_RTF_R16_UNORM},
   {"r16_snorm", AGX3_RTF_R16_SNORM},
   {"r16_uint", AGX3_RTF_R16_UINT},
   {"r16_sint", AGX3_RTF_R16_SINT},
   {"rg16_unorm", AGX3_RTF_RG16_UNORM},
   {"rg16_snorm", AGX3_RTF_RG16_SNORM},
   {"rgba16_unorm", AGX3_RTF_RGBA16_UNORM},
   {"rgba16_snorm", AGX3_RTF_RGBA16_SNORM},
   {"r32_sint", AGX3_RTF_R32_SINT},
   {"rg32_float", AGX3_RTF_RG32_FLOAT},
   {"rg32_uint", AGX3_RTF_RG32_UINT},
   {"rg32_sint", AGX3_RTF_RG32_SINT},
   {"rgba32_uint", AGX3_RTF_RGBA32_UINT},
   {"rgba32_sint", AGX3_RTF_RGBA32_SINT},
   {"rg11b10_float", AGX3_RTF_RG11B10_FLOAT},
   {"rgba8_uint", AGX3_RTF_RGBA8_UINT},
   {"rgba8_sint", AGX3_RTF_RGBA8_SINT},
   {"rg8_uint", AGX3_RTF_RG8_UINT},
   {"rg8_sint", AGX3_RTF_RG8_SINT},
   {"rg16_uint", AGX3_RTF_RG16_UINT},
   {"rg16_sint", AGX3_RTF_RG16_SINT},
   {"rgba16_uint", AGX3_RTF_RGBA16_UINT},
   {"rgba16_sint", AGX3_RTF_RGBA16_SINT},
   {"rgb10a2_uint", AGX3_RTF_RGB10A2_UINT},
};

static const struct { const char *n; unsigned v; } BF[] = {
   {"zero", AGX3_BF_ZERO}, {"one", AGX3_BF_ONE}, {"src_color", AGX3_BF_SRC_COLOR}, {"inv_src_color", AGX3_BF_INV_SRC_COLOR}, {"src_alpha", AGX3_BF_SRC_ALPHA},
   {"inv_src_alpha", AGX3_BF_INV_SRC_ALPHA}, {"dest_alpha", AGX3_BF_DEST_ALPHA}, {"inv_dest_alpha", AGX3_BF_INV_DEST_ALPHA}, {"dest_color", AGX3_BF_DEST_COLOR},
   {"inv_dest_color", AGX3_BF_INV_DEST_COLOR}, {"src_alpha_sat", AGX3_BF_SRC_ALPHA_SAT}, {"blend_factor", AGX3_BF_BLEND_FACTOR}, {"inv_blend_factor", AGX3_BF_INV_BLEND_FACTOR},
   {"src1_color", AGX3_BF_SRC1_COLOR}, {"inv_src1_color", AGX3_BF_INV_SRC1_COLOR}, {"src1_alpha", AGX3_BF_SRC1_ALPHA}, {"inv_src1_alpha", AGX3_BF_INV_SRC1_ALPHA},
   {"alpha_factor", AGX3_BF_ALPHA_FACTOR}, {"inv_alpha_factor", AGX3_BF_INV_ALPHA_FACTOR},
   {"add", AGX3_BO_ADD}, {"subtract", AGX3_BO_SUBTRACT}, {"reverse_subtract", AGX3_BO_REV_SUBTRACT}, {"min", AGX3_BO_MIN}, {"max", AGX3_BO_MAX},
};

static int blend_name(const char *t, size_t n, unsigned *v)
{
   for (unsigned k = 0; k < sizeof BF / sizeof BF[0]; k++)
      if (strlen(BF[k].n) == n && !strncmp(BF[k].n, t, n)) { *v = BF[k].v; return 0; }
   return -1;
}

/* --blend OP,SRC,DST,OPALPHA,SRCALPHA,DSTALPHA (names of D3D12_BLEND / D3D12_BLEND_OP in lower case, e.g. add,src_alpha,inv_src_alpha,add,one,zero) */
static int parse_blend(const char *a, struct agx3_blend *b)
{
   unsigned v[6];
   for (unsigned k = 0; k < 6; k++) {
      const char *e = strchr(a, ',');
      size_t n = e ? (size_t)(e - a) : strlen(a);
      if (blend_name(a, n, &v[k])) return -1;
      a += n + (e ? 1 : 0);
   }
   b->enable = 1; b->op = (uint8_t)v[0]; b->src = (uint8_t)v[1]; b->dst = (uint8_t)v[2]; b->op_alpha = (uint8_t)v[3]; b->src_alpha = (uint8_t)v[4]; b->dst_alpha = (uint8_t)v[5];
   return 0;
}

static int write_file(const char *dir, const char *name, const char *ext, const void *p, size_t n)
{
   char path[1024];
   snprintf(path, sizeof path, "%s/%s.%s", dir, name, ext);
   FILE *f = fopen(path, "wb");
   if (!f || fwrite(p, 1, n, f) != n) { perror(path); return 1; }
   fclose(f);
   return 0;
}

int main(int argc, char **argv)
{
   const char *in = NULL, *out = ".", *name = NULL;
   struct agx3c_key key;
   enum agx3c_input kind = AGX3C_INPUT_DXIL;
   unsigned passthrough = 0, gsk = 0, tsk = 0;      /* GG6F: --passthrough N (the input file is not read; pass /dev/null) */
   memset(&key, 0, sizeof key);
   for (int i = 1; i < argc; i++) {
      const char *a = argv[i];
      if (!strcmp(a, "-o") && i + 1 < argc) out = argv[++i];
      else if (!strcmp(a, "--name") && i + 1 < argc) name = argv[++i];
      else if (!strcmp(a, "--spirv")) kind = AGX3C_INPUT_SPIRV;
      else if (!strcmp(a, "--stage") && i + 1 < argc) { const char *s = argv[++i]; key.stage = !strcmp(s, "hscs") ? AGX3C_STAGE_HS_CS : !strcmp(s, "dscs") ? AGX3C_STAGE_DS_CS : !strcmp(s, "gscs") ? AGX3C_STAGE_GS_CS : !strcmp(s, "vscs") ? AGX3C_STAGE_VS_CS : !strcmp(s, "vs") ? AGX3C_STAGE_VS : !strcmp(s, "ps") ? AGX3C_STAGE_PS : AGX3C_STAGE_CS; }
      else if (!strcmp(a, "--rt-format") && i + 1 < argc) {
         const char *s = argv[++i];
         int ok = 0;
         for (unsigned k = 0; k < sizeof RTF / sizeof RTF[0]; k++) if (!strcmp(s, RTF[k].n)) { key.pipeline.rt_format[0] = RTF[k].f; ok = 1; }
         if (!ok) { fprintf(stderr, "unknown render target format %s\n", s); return 2; }
      } else if (!strcmp(a, "--rt") && i + 1 < argc) {      /* GG3R: --rt N=FORMAT sets the format of render target N (none = no target) */
         unsigned n = 0; char nm[64]; int ok = 0;
         if (sscanf(argv[++i], "%u=%63s", &n, nm) != 2 || n >= AGX3_MAX_RT) { fprintf(stderr, "agx3cc: --rt N=FORMAT\n"); return 2; }
         if (!strcmp(nm, "none")) { key.pipeline.rt_format[n] = AGX3_RTF_NONE; ok = 1; }
         for (unsigned k = 0; k < sizeof RTF / sizeof RTF[0] && !ok; k++) if (!strcmp(nm, RTF[k].n)) { key.pipeline.rt_format[n] = RTF[k].f; ok = 1; }
         if (!ok) { fprintf(stderr, "unknown render target format %s\n", nm); return 2; }
      } else if (!strcmp(a, "--blend") && i + 1 < argc) {
         if (parse_blend(argv[++i], &key.pipeline.blend)) { fprintf(stderr, "agx3cc: --blend OP,SRC,DST,OPALPHA,SRCALPHA,DSTALPHA with D3D12 names (add,src_alpha,inv_src_alpha,add,one,zero)\n"); return 2; }
      } else if (!strcmp(a, "--rt-blend") && i + 1 < argc) {      /* GG3B: --rt-blend N=OP,SRC,DST,OPALPHA,SRCALPHA,DSTALPHA blends render target N (1..7) */
         unsigned n = 0; const char *v = argv[++i];
         if (sscanf(v, "%u=", &n) != 1 || n < 1 || n >= AGX3_MAX_RT || !strchr(v, '=') || parse_blend(strchr(v, '=') + 1, &key.pipeline.blend_t[n])) { fprintf(stderr, "agx3cc: --rt-blend N=OP,SRC,DST,OPALPHA,SRCALPHA,DSTALPHA (N 1..7)\n"); return 2; }
      } else if (!strcmp(a, "--rt-mask") && i + 1 < argc) {      /* GG3B: --rt-mask N=MASK (D3D bits r 1 g 2 b 4 a 8) of render target N (1..7) */
         unsigned n = 0, m = 0;
         if (sscanf(argv[++i], "%u=%i", &n, (int *)&m) != 2 || n < 1 || n >= AGX3_MAX_RT) { fprintf(stderr, "agx3cc: --rt-mask N=MASK (N 1..7)\n"); return 2; }
         key.pipeline.blend_t[n].write_mask = (uint8_t)m;
      } else if (!strcmp(a, "--mixed-rt")) {
         key.pipeline.flags |= AGX3_PK_MIXED_RT;
      } else if (!strcmp(a, "--listing")) {
         key.want_listing = 1;
      } else if (!strcmp(a, "--write-mask") && i + 1 < argc) {
         key.pipeline.blend.write_mask = (uint8_t)strtoul(argv[++i], NULL, 0);
      } else if (!strcmp(a, "--vs-base") && i + 1 < argc) {
         const char *s = argv[++i];
         key.vs_base = !strcmp(s, "none") ? AGX3C_VSB_NONE : !strcmp(s, "uv") ? AGX3C_VSB_UV : !strcmp(s, "col_uv") ? AGX3C_VSB_COL_UV : AGX3C_VSB_COL;
      } else if (!strcmp(a, "--fetch")) key.vs_fetch = 1;
      else if (!strcmp(a, "--vin") && i + 1 < argc && key.nvin < 8) { unsigned x, y; if (sscanf(argv[++i], "%u=%u", &x, &y) != 2) return 2; key.vin[key.nvin].nir_loc = x; key.vin[key.nvin++].attr_loc = y; }
      else if (!strcmp(a, "--vout") && i + 1 < argc && key.nvout < 8) { unsigned x, y; if (sscanf(argv[++i], "%u=%u", &x, &y) != 2) return 2; key.vout[key.nvout].nir_slot = x; key.vout[key.nvout++].base_varying = y; }
      else if (!strcmp(a, "--vgen") && i + 1 < argc) { key.vs_generic = 1; key.vs_stride = (unsigned)strtoul(argv[++i], NULL, 0); }       /* general vertex mode: stride of slot 0 */
      else if (!strcmp(a, "--vslot1") && i + 1 < argc) { unsigned m, st, in = 0; if (sscanf(argv[++i], "%x,%u,%u", &m, &st, &in) < 2) return 2; key.vs_slot1_mask = m; key.vs_stride1 = st; key.vs_inst1 = in; }   /* P9HANG round 23: slot-1 attribute mask (hex), stride, per instance */
      else if (!strcmp(a, "--vattr") && i + 1 < argc && key.vs_nattr < 16) { unsigned l, o, n, f = 0, sl = 0; if (sscanf(argv[++i], "%u,%u,%u,%u,%u", &l, &o, &n, &f, &sl) < 3) return 2; key.vs_attr[key.vs_nattr].nir_loc = l; key.vs_attr[key.vs_nattr].offset = o; key.vs_attr[key.vs_nattr].ncomp = n; key.vs_attr[key.vs_nattr].fmt = f; key.vs_attr[key.vs_nattr++].slot = sl; }   /* NIR location, byte offset, components, enum agx3c_vfmt */
      else if (!strcmp(a, "--vslot") && i + 1 < argc) { unsigned sl, st, sp; if (sscanf(argv[++i], "%u=%u,%u", &sl, &st, &sp) != 3 || sl >= 16) return 2; key.vs_slot[sl].stride = st; key.vs_slot[sl].step = sp; if (sl >= key.vs_nslot) key.vs_nslot = sl + 1; }   /* GG4C V.1: --vslot S=STRIDE,STEP (step 0 per vertex, else 1 + rate) */
      else if (!strcmp(a, "--vclip") && i + 1 < argc) { unsigned n, c; if (sscanf(argv[++i], "%u,%u,%u,%u", &n, &c, &key.vs_clip_loc, &key.vs_cull_loc) != 4) return 2; key.vs_nclip = n; key.vs_ncull = c; }   /* GG4C C.2: vertex stage lowers N clip / C cull components */
      else if (!strcmp(a, "--cullval") && i + 1 < argc) { key.vs_cullval_loc = key.ps_cullval_loc = (unsigned)atoi(argv[++i]) + 1u; }   /* CULLRD: raw SV_CullDistance varying at this location (both stages) */
      else if (!strcmp(a, "--pclip") && i + 1 < argc) { unsigned n, c; if (sscanf(argv[++i], "%u,%u,%u,%u", &n, &c, &key.ps_clip_loc, &key.ps_cull_loc) != 4) return 2; key.ps_nclip = n; key.ps_ncull = c; }   /* GG4C C.2: pixel stage discards on N clip / C cull varyings */
      else if (!strcmp(a, "--vvary") && i + 1 < argc && key.vs_nvary < 32) { unsigned l, c; if (sscanf(argv[++i], "%u.%u", &l, &c) != 2) return 2; key.vs_vary[key.vs_nvary].location = l; key.vs_vary[key.vs_nvary++].component = c; }
      else if (!strcmp(a, "--compact-slots")) key.compact_slots = 1;
      else if (!strcmp(a, "--compact-slots-tex")) key.compact_slots = 2;      /* TSTEX: textures / samplers only (tess stages) */
      else if (!strcmp(a, "--pk-flags") && i + 1 < argc) key.pipeline.flags |= (uint32_t)strtoul(argv[++i], NULL, 0);   /* MSAAFIX3: AGX3_PK_* bits ORed into the pipeline key (A2C 0x4, SMASK 0x8 | mask << 16) */
      else if (!strcmp(a, "--vscs") && i + 1 < argc) { if (sscanf(argv[++i], "%u,%u,%u", &key.vscs_nout, &key.vscs_indexed, &key.vscs_index16) < 1) return 2; }   /* GG6F: --vscs NOUT[,INDEXED[,INDEX16]] (with --stage vscs) */
      else if (!strcmp(a, "--vscs-so") && i + 1 < argc) { if (sscanf(argv[++i], "%u,%u,%u,%u,%u,%u,%u", &key.vscs_so_prim, &key.vscs_so_strip, &key.vscs_so_nbuf, &key.vscs_so_stride[0], &key.vscs_so_stride[1], &key.vscs_so_stride[2], &key.vscs_so_stride[3]) < 4) return 2; }   /* GG6S: PRIM,STRIP,NBUF,STRIDE0[,..3] */
      else if (!strcmp(a, "--vscs-soent") && i + 1 < argc && key.vscs_nso < 64) { unsigned e = key.vscs_nso; if (sscanf(argv[++i], "%u,%u,%u,%u,%u", &key.vscs_so[e].buf, &key.vscs_so[e].cell, &key.vscs_so[e].comp0, &key.vscs_so[e].ncomp, &key.vscs_so[e].off) != 5) return 2; key.vscs_nso++; }   /* GG6S: BUF,CELL,COMP0,NCOMP,BYTEOFF */
      else if (!strcmp(a, "--gscs") && i + 1 < argc) { if (sscanf(argv[++i], "%u,%u,%u,%u,%u", &key.gscs_count, &key.gscs_in_topo, &key.gscs_vs_nout, &key.gscs_nout, &key.gscs_rast) != 5) return 2; }   /* GG6G: COUNT,INTOPO,VSNOUT,NOUT,RAST (with --stage gscs) */
      else if (!strcmp(a, "--gscs-bs") && i + 1 < argc) { if (sscanf(argv[++i], "%u,%u,%u,%u", &key.gscs_buf_stream[0], &key.gscs_buf_stream[1], &key.gscs_buf_stream[2], &key.gscs_buf_stream[3]) < 1) return 2; }   /* GG6G: the stream of SO buffer 0..3 */
      else if (!strcmp(a, "--gscs-layer") && i + 1 < argc) key.gscs_layer = (unsigned)strtoul(argv[++i], NULL, 0);   /* LAYERED4: 1 + the record cell of SV_RenderTargetArrayIndex */
      else if (!strcmp(a, "--vs-hwlayer") && i + 1 < argc) { key.vs_hwlayer = (unsigned)strtoul(argv[++i], NULL, 0); }   /* LAYERED4: 1 + the record cell of the hardware layer (passthrough VS) */
      else if (!strcmp(a, "--vs-layer-n") && i + 1 < argc) key.vs_layer_n = (unsigned)strtoul(argv[++i], NULL, 0);
      else if (!strcmp(a, "--vscs-drop")) key.vscs_drop = 1;   /* GSPOINT */
      else if (!strcmp(a, "--gscs-primid") && i + 1 < argc) key.gscs_primid = (unsigned)strtoul(argv[++i], NULL, 0);   /* GSPOINT */
      else if (!strcmp(a, "--ps-primid") && i + 1 < argc) key.ps_primid = (unsigned)strtoul(argv[++i], NULL, 0);   /* GSPOINT */
      else if (!strcmp(a, "--ps-layer") && i + 1 < argc) key.ps_layer = (unsigned)strtoul(argv[++i], NULL, 0);   /* LAYERED4: 1 + the varying location the pixel program reads the layer from (flat) */
      else if (!strcmp(a, "--ts-cp-sel") && i + 1 < argc) key.ts_cp_sel = (unsigned)strtoul(argv[++i], NULL, 0);   /* HSSPLIT: k + 1 = control point k only, 0xffff = patch constants only */
      else if (!strcmp(a, "--ts-ds-ib")) key.ts_ds_ib = 1;   /* GG6T2: the DS before a GS (one thread per tessellator index) */
      else if (!strcmp(a, "--ts") && i + 1 < argc) { if (sscanf(argv[++i], "%u,%u,%u,%u,%u,%u", &key.ts_vs_nout, &key.ts_ncp_in, &key.ts_cp_nout, &key.ts_npc, &key.ts_hs_ncp_out, &key.ts_nout) != 6) return 2; }   /* GG6T: VSNOUT,NCPIN,CPNOUT,NPC,NCPOUT,NOUT (with --stage hscs / dscs) */
      else if (!strcmp(a, "--tsk") && i + 1 < argc) tsk = 1 + (unsigned)strtoul(argv[++i], NULL, 0);   /* GG6T: tessellator kernel AGX3C_TSK_* (no input file; pass /dev/null) */
      else if (!strcmp(a, "--gsk") && i + 1 < argc) gsk = !strcmp(argv[++i], "prefix") ? 1u : 2u;   /* GG6G: build prefix_sum / pre_gs (no input file; pass /dev/null) */
      else if (!strcmp(a, "--vpidx-ps")) key.ps_vpidx = 1;      /* GEO4 VPARRAY: the pixel program's SV_ViewportArrayIndex read = the flat varying at location 30 */
      else if (!strcmp(a, "--vpidx-vs")) key.vs_vpidx = 1;      /* GEO4 VPARRAY: the passthrough's record has the viewport index as its LAST cell; exports it raw at location 30 and clamped as the last output (with --ptvs-exact) */
      else if (!strcmp(a, "--vs-points")) key.vs_points = 1;      /* GSPOINT (POINTS): constant 1.0f point size as output 4 (general vertex mode) */
      else if (!strcmp(a, "--rec-clip") && i + 1 < argc) { if (sscanf(argv[++i], "%u,%u", &key.rec_nclip, &key.rec_ncull) != 2) return 2; }   /* GEO3 / CLIPGS: the record's clip / cull components (VS_CS: its record cells; GS_CS: its output) */
      else if (!strcmp(a, "--gscs-in-clip") && i + 1 < argc) { if (sscanf(argv[++i], "%u,%u", &key.gscs_in_nclip, &key.gscs_in_ncull) != 2) return 2; }   /* CLIPGS: the GS input record's clip / cull components */
      else if (!strcmp(a, "--rec-vp")) key.rec_vp = 1;          /* GEO4 VPARRAY: the GS record's last cell is SV_ViewportArrayIndex */
      else if (!strcmp(a, "--ptvs-exact")) key.vs_ptvs_exact = 1;     /* GEO3 PTVS0: the passthrough exports exactly the --vvary slots; with --vclip the last cells are clip / cull cells */
      else if (!strcmp(a, "--passthrough") && i + 1 < argc) passthrough = (unsigned)strtoul(argv[++i], NULL, 0);   /* GG6F: build the passthrough vertex program of N cells (no input file) */
      else if (!strcmp(a, "--gg") && i + 1 < argc) key.gg_mask = (uint64_t)strtoull(argv[++i], NULL, 0);     /* GG2B: AGX3C_GG_* support bits (4 texture forms, 8 vertex formats, 16 FragCoord.z / .w) */
      else if (!strcmp(a, "--typed-fmt") && i + 1 < argc) { unsigned k, f; if (sscanf(argv[++i], "%u=%u", &k, &f) != 2 || k >= 24) { fprintf(stderr, "agx3cc: --typed-fmt INDEX=DXGI (t<n> = n, u<n> = 16 + n)\n"); return 2; } key.typed_fmt[k] = f; }   /* GG5SPEC T.1 */
      else if (!strcmp(a, "--io-by-semantic")) key.io_by_semantic = 1;    /* the UMD's runtime form (agxumd_rtc.c compile_now: a bare DXIL program): stage IO locations by semantic */
      else if (!strcmp(a, "--no-depth-out")) key.pipeline.flags |= AGX3_PK_NO_DEPTH_OUT;    /* section 19: no depth buffer / depth test off */
      else if (!strcmp(a, "--uav-base") && i + 1 < argc) key.uav_base = (unsigned)atoi(argv[++i]);
      else if (a[0] != '-') in = a;
      else { fprintf(stderr, "agx3cc: unknown switch %s\n", a); return 2; }
   }
   if (!in) { fprintf(stderr, "usage: agx3cc [--spirv --stage vs|ps|cs] [--rt-format F] [--vs-base B] [--fetch] [--vin N=M] [--vout N=M] [--uav-base N] [--compact-slots] [--name X] -o DIR FILE\n"); return 2; }
   FILE *f = fopen(in, "rb");
   if (!f) { perror(in); return 1; }
   fseek(f, 0, SEEK_END);
   long len = ftell(f);
   fseek(f, 0, SEEK_SET);
   void *buf = malloc(len ? len : 1);
   if (!buf || fread(buf, 1, len, f) != (size_t)len) { fprintf(stderr, "%s: read failed\n", in); return 1; }
   fclose(f);
   char nb[256];
   if (!name) {
      const char *b = strrchr(in, '/');
      const char *b2 = strrchr(in, '\\');
      if (b2 > b) b = b2;
      snprintf(nb, sizeof nb, "%s", b ? b + 1 : in);
      char *dot = strrchr(nb, '.');
      if (dot) *dot = 0;
      name = nb;
   }
   struct agx3c_result r;
   if (tsk ? agx3c_compile_tess_internal(tsk - 1, &key, &r) : gsk ? agx3c_compile_gs_internal(gsk - 1, &key, &r) : passthrough ? agx3c_compile_passthrough_vs(passthrough, NULL, &key, &r) : agx3c_compile(buf, (size_t)len, kind, &key, &r)) { fprintf(stderr, "%s: error: %s\n", name, r.error); return 1; }
   MKDIR(out);
   if (write_file(out, name, "code.bin", r.code, r.code_size)) return 1;
   if (r.record && write_file(out, name, "rec.bin", r.record, r.record_size)) return 1;
   if (r.listing && write_file(out, name, "s", r.listing, strlen(r.listing))) return 1;
   if (r.ps_depth_out) printf("ps_depth_out 1\n");
   if (r.ps_zero_word && (key.pipeline.flags & 0x18u)) printf("ps_zero_word 1\n");      /* MSRAST: printed for a sample-mask key only (other outputs keep their text) */
   if (key.stage == AGX3C_STAGE_HS_CS || key.stage == AGX3C_STAGE_DS_CS)   /* GG6T: the planner properties */
      printf("ts domain %u part %u points %u ccw %u ncp_out %u cp_nout %u npc %u stride %u\n", r.ts_domain, r.ts_part, r.ts_points, r.ts_ccw, r.ts_ncp_out, r.ts_cp_nout, r.ts_npc, r.ts_hs_stride);
   if (r.ps_uav) {        /* PSUAV: the frame and the UAV slots (printed only for a program with pixel UAVs: other outputs keep their text) */
      printf("ps_uav %u\n", r.ps_uav);
   if (r.ps_img)
      printf("ps_img %u\n", r.ps_img);
   if (r.ps_img_form)
      printf("ps_img_form %u\n", r.ps_img_form);
   }
   if (r.gs_maxv) printf("gs maxvert %u invocations %u out_prim %u streams 0x%x in_verts %u maxv %u win %u nrs %u static %d %d %d %d\n", r.gs_maxvert, r.gs_invocations, r.gs_out_prim, r.gs_stream_mask, r.gs_in_verts, r.gs_maxv, r.gs_win, r.gs_nrs, r.gs_static[0], r.gs_static[1], r.gs_static[2], r.gs_static[3]);
   if (r.has_tex || r.ps_gentex) printf("ps_tex has_tex %u gentex %u load_sampler %u tex_reg1 %u smp_reg1 %u\n", r.has_tex, r.ps_gentex, r.load_sampler, r.tex_reg1, r.smp_reg1);   /* D.25 */
   printf("name %s\nstage %d\ncode_size %zu\nrecord_size %zu\nninstr %u\nnum_gprs %u\nnbuf %u\ntgmem_bytes %u\nframe_words %u\nuses_barrier %u\nrecord_grows %u\nnouts %u\nlegalized %u\n",
          name, (int)r.stage, r.code_size, r.record_size, r.ninstr, r.num_gprs, r.nbuf, r.tgmem_bytes, r.frame_words, r.uses_barrier, r.record_grows, r.nouts, r.nlegalized);
   if (r.stage == AGX3C_STAGE_CS) {
      printf("local_size %u %u %u\n", r.local_size[0], r.local_size[1], r.local_size[2]);
      for (unsigned k = 0; k < r.nbindings; k++) printf("binding cls %u space %u reg %u slot %u\n", r.binding[k].cls, r.binding[k].space, r.binding[k].reg, r.binding[k].slot);
   }
   if (r.stage == AGX3C_STAGE_PS || r.stage == AGX3C_STAGE_HS_CS || r.stage == AGX3C_STAGE_DS_CS)
      for (unsigned k = 0; k < r.nbindings; k++) printf("binding cls %u space %u reg %u slot %u\n", r.binding[k].cls, r.binding[k].space, r.binding[k].reg, r.binding[k].slot);
   if (r.const_words) {      /* sections 15 / 16: the constant-data buffer (binding class 6) */
      printf("const_words %u\nconst_data", r.const_words);
      for (unsigned k = 0; k < r.const_words; k++) printf(" %08x", r.const_data[k]);
      printf("\n");
   }
   for (unsigned k = 0; k < r.nvarying; k++) printf("varying slot %u location %u component %u\n", r.varying[k].slot, r.varying[k].location, r.varying[k].component);
   agx3c_result_free(&r);
   free(buf);
   return 0;
}
