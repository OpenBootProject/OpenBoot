// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S1: back-end IR (design D3/D5/D6).
 *
 * An instruction is an AGX3 MC id plus an operand list in exactly the shape of the listing
 * (`opNNNNN dst, flags, src, mod, ...`). The operand roles come from a per-id pattern string
 * (the same letters as tools/agx3c/interp/layout.py):
 *   d  destination register; the NEXT operand is its flags word
 *   s  source register; the NEXT operand is its modifier word (bit 4 = last use)
 *   S  store data register; its last-use bit is bit 4 of operand 1 (the flags word)
 *   B  uniform window (64-bit base); the NEXT operand is its (ignored) modifier
 *   r  special register name        f / F  flag register written / read
 *   #  immediate (flag, modifier, control and constant words)
 * Registers are virtual (`v`); register allocation fills `reg`. A listing read back from text
 * uses the register number as the virtual register (not necessarily SSA).
 */
#ifndef AGX3_IR_H
#define AGX3_IR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "agx3_binding.h"   /* struct agx3_blend (the options carry the blend state of the pipeline key) */

#define AGX3_MAX_OPS 14

#if defined(_MSC_VER)       /* portability of the few GNU / POSIX calls of the back end (library build on Windows) */
#include <intrin.h>
static __inline unsigned agx3_ctzll_msvc(unsigned long long x) { unsigned long i; _BitScanForward64(&i, x); return (unsigned)i; }
#define __builtin_ctzll(x) agx3_ctzll_msvc(x)
#define strtok_r strtok_s
#endif

/* the back end keeps its switches in per-thread globals so that two shaders can be compiled at the same time (library use, native/agx3c.h) */
#if defined(_MSC_VER)
#define AGX3_TLS __declspec(thread)
#else
#define AGX3_TLS __thread
#endif
#define AGX3_NUM_GPRS 126 /* R0..R125 (ISA reference 1.3) */

/* S2: control flow. Instructions are emitted as ONE linear stream (block 0); agx3_cf_build splits
 * it into basic blocks and adds the edges of design 4.2 (see agx3_cf.c). A label is a pseudo
 * instruction (no code) that names the target of a back edge. */
#define AGX3_ID_LABEL 0xfffe
/* S5: pseudo instruction between isel and the post-RA lowering (agx3_lower_pseudo): QBUILD tuple, s0, s1 ... defines a register
 * tuple (pair / quad) from n scalar values; it becomes n moves `op11079 tuple.k, #0, #0, s_k` after allocation. Its destination
 * interferes with its sources (the moves run in order) */
#define AGX3_ID_QBUILD 0xfffd
/* s2a vertex stage: pseudo instructions that never become code (docs/VERTEX.md). VFETCH defines the live-in values (the attribute registers of the base capture's fetch template),
 * VUSE keeps the live-out values (what the captured output block reads) alive to the end of the program */
#define AGX3_ID_VFETCH 0xfffc
#define AGX3_ID_VUSE 0xfffb
#define AGX3_FLAGTRUE 255          /* OPK_FLAG with v = AGX3_FLAGTRUE prints as FLAGTRUE */
#define AGX3_POP_WORD 0x22200000000ull  /* operand 0 of op597 in every hardware kernel */
#define AGX3_MAX_NEST 3            /* deepest nest number a hardware-passed kernel shows (cf_nest3) */

/* switches of the driver and of the tests (set by agx3c_main.c; defaults are the safe ones) */
/* GLOBALGEN support bits of the key (the same values as AGX3C_GG_* of native/agx3c.h and AGX_GG_* of win/gpu/agxumd/agxumd_gg.h) */
/* BEGIN GENERATED gg_bits.tsv (tools/agxpkg/gen_gg_bits.py; edit win/gpu/agxumd/gg_bits.tsv, not this block) */
#define AGX3_GG_PSINARR (1ull << 2)   /* PSINARR: the compiler twin of AGX3C_GG_PSINARR (agx3c.h), generated from gg_bits.tsv */
#define AGX3_GG_S1SAMPID (1ull << 3)   /* S1SAMPID: the compiler twin of AGX3C_GG_S1SAMPID (agx3c.h), generated from gg_bits.tsv */
#define AGX3_GG_CSIMGATOM (1ull << 6)   /* CSIMGATOM: the compiler twin of AGX3C_GG_CSIMGATOM (agx3c.h), generated from gg_bits.tsv */
#define AGX3_GG_MRT4U (1ull << 7)   /* MRT4U: the compiler twin of AGX3C_GG_MRT4U (agx3c.h), generated from gg_bits.tsv */
#define AGX3_GG_SMPLUT (1ull << 16)   /* SMPLUT: the compiler twin of AGX3C_GG_SMPLUT (agx3c.h), generated from gg_bits.tsv */
#define AGX3_GG_FRAGW (1ull << 20)   /* FRAGW: the compiler twin of AGX3C_GG_FRAGW (agx3c.h), generated from gg_bits.tsv */
#define AGX3_GG_MSWM0 (1ull << 21)   /* MSWM0: the compiler twin of AGX3C_GG_MSWM0 (agx3c.h), generated from gg_bits.tsv */
#define AGX3_GG_TSLOOP (1ull << 23)   /* TSLOOP: the compiler twin of AGX3C_GG_TSLOOP (agx3c.h), generated from gg_bits.tsv */
#define AGX3_GG_INTRT (1ull << 27)   /* INTRT: the compiler twin of AGX3C_GG_INTRT (agx3c.h), generated from gg_bits.tsv */
#define AGX3_GG_VKD3DCSLOC (1ull << 30)   /* VKD3DCSLOC: the compiler twin of AGX3C_GG_VKD3DCSLOC (agx3c.h), generated from gg_bits.tsv */
#define AGX3_GG_ZCMPREF (1ull << 32)   /* ZCMPREF: the compiler twin of AGX3C_GG_ZCMPREF (agx3c.h), generated from gg_bits.tsv */
#define AGX3_GG_OITCHAIN (1ull << 35)   /* OITCHAIN: the compiler twin of AGX3C_GG_OITCHAIN (agx3c.h), generated from gg_bits.tsv */
#define AGX3_GG_CBIDX (1ull << 37)   /* CBIDX: the compiler twin of AGX3C_GG_CBIDX (agx3c.h), generated from gg_bits.tsv */
#define AGX3_GG_MSLOOP4 (1ull << 39)   /* MSLOOP4: the compiler twin of AGX3C_GG_MSLOOP4 (agx3c.h), generated from gg_bits.tsv */
#define AGX3_GG_CAPIMPL (1ull << 42)   /* CAPIMPL: the compiler twin of AGX3C_GG_CAPIMPL (agx3c.h), generated from gg_bits.tsv */
#define AGX3_GG_BLENDAPL (1ull << 49)   /* BLENDAPL: the compiler twin of AGX3C_GG_BLENDAPL (agx3c.h), generated from gg_bits.tsv */
/* END GENERATED gg_bits.tsv */
/* G7IMPLB2: the CBV cells taken by the RW-texture pairs: the legacy form (late, with reads) 2, one pair less per early / write-only drop (agx3_binding.h AGX3_PSF_*) */
#define agx3_ps_img_cells() (AGX3_PS_IMG_CELLS - AGX3_PSF_DROPS(agx3_opts.ps_img_form))

struct agx3_options {
   bool allow_unproven;    /* emit control-flow shapes without hardware precedent (E4/E5/E6): interpreter experiments only */
   bool test_skip_validate; /* test hook: run the validators but do not fail on them */
   bool listing_mode;     /* `agx3c validate FILE`: the listing is a final one (register numbers are PHYSICAL registers): the validators key tuples member by member and leave the stand-alone loop rule to the dataflow */
   int test_bad_drop;      /* test hook: 1 = after the last-use pass put #0x10 on the first read of every loop-live value inside its loop */
   int ra_policy;          /* S4: AGX3_RA_COMPACT (default), AGX3_RA_CORPUS, AGX3_RA_TRIVIAL (the S1/S2 allocation, kept as the baseline of the tests) */
   bool ra_no_coalesce;    /* S4: do not coalesce phi copies (test / comparison switch) */
   int test_bad_ra;        /* S4 test hook: 1 = the 4th value that has a placed neighbour is put into that neighbour's register (a misallocation) */
   unsigned ra_limit;      /* S4 test hook: usable registers (0 = AGX3_NUM_GPRS), to provoke the out-of-registers error cheaply */
   int test_bad_spill;     /* S6 test hook: 1 = every stack word is 1 (slot reuse between values that are live together), 2 = the declared frame is 4 words too small */
   bool no_spill;          /* S6: do not spill: an allocation failure is the S4 "out of registers" error (comparison / old-behaviour switch) */
   bool nest_apple;        /* section 18: Apple's nest amounts (if push / pop / else #1, loop push / pop / loop-level break #2, a break inside if scopes op593 #(2 + if scopes it leaves)), loop-exit phis, no depth limits:
                            * native env AGX3C_NEST_APPLE=1, off by default (the depth numbering stays until the M5 proves this one) */
   unsigned vs_layer_max;   /* LAYERED4 GSLAYERHW: the hardware layer output is min(layer, vs_layer_max) (0xffff = Apple's) */
   unsigned vs_nclip, vs_ncull, vs_clip_loc, vs_cull_loc, vs_cullval_loc;   /* GG4SPEC C.2 (vertex stage): clip / cull components lowered to varyings at these locations */
   /* BINDLIM (output of the isel, AGX3_GG_BINDLIM): element k of the texture-state / sampler array of a graphics program is register bl_tex_reg[k] / bl_smp_reg[k] (dense, ascending register) */
   unsigned bl_ntex, bl_nsmp;
   /* PSUAV (AGX3_GG_PSUAV, set by the pixel front end agx3c_frag.c): the program's UAV buffers u<ps_uav_reg[k]> at buffer slot ps_uav_slot[k] (U(2 slot)/8); ps_uav_side: a store / atomic; ps_uav_early: [earlydepthstencil] */
   unsigned ps_uav_n, ps_uav_reg[8], ps_uav_slot[8], ps_uav_side, ps_uav_early;
   /* CAPIMPL5 (AGX3_GG_PSUAV): the program's RW textures u<ps_img_reg[k]> are element k of the read / write state arrays (agx3_binding.h AGX3_PS_IMG_*); ps_img_n 0 = none */
   unsigned ps_img_n, ps_img_reg[8];
   /* PSIMGRO (AGX3_GG_PSIMGRO): read-only RW textures promoted to ordinary textures: u<ps_roimg_u[k]> is texture t<ps_roimg_t[k]> (reported as binding class 11) */
   unsigned ps_roimg_n, ps_roimg_u[8], ps_roimg_t[8];
   /* PSBUFSZ (AGX3_GG_PSBUFSZ): the size table of the pixel program: cell b<ps_bsz_cell - 1> (0 = none), entry e = size of key ps_bsz_key[e] (t<n> = n, u<n> = 16 + n) */
   unsigned ps_bsz_n, ps_bsz_cell, ps_bsz_key[4], ps_bsz_ssbo;   /* ps_bsz_ssbo (PSBUFSZ2): bit e = entry e is read by a raw / structured query (bytes) */
   /* G7IMPLB2 (AGX3_GG_PSUAVF): the window form of the RW-texture program: AGX3_PSF_EARLY = no DepthOut pair (U0 read, U2 write, U4 samplers), AGX3_PSF_WONLY = no read-state pair, AGX3_PSF_ATOMIC = image atomics, AGX3_PSF_PLAIN = image loads / stores; 0 = the CAPIMPL5 form */
   unsigned ps_img_form, ps_img_cbv;      /* ps_img_cbv: the program reads a CBV or has a UAV buffer (its cells sit behind the RW-texture pairs) */
   unsigned char bl_tex_reg[128], bl_smp_reg[16];
   uint64_t gg_mask;       /* GG2SPEC B: AGX3C_GG_* support bits of the key (agx3c.h); 0 = every new form is refused as before */
   bool array_clamp;       /* section 15: Load of a 2-D array texture with the layer clamp words (hypothesis 0xffff / 2047, agx3_binding.h AGX3_CS_ARR_*): native env AGX3C_ARRAY_CLAMP=1, off by default */
   bool tg_apple;          /* section 15: threadgroup loads / stores as Apple's op13237 / op14209 (base = the threadgroup base word, constant byte offsets folded; native path default) */
   bool imgst_old;         /* IMGSTORE.md 6 (AGX3C_IMGST_OLD): image stores staged at U24/32 with all four values (csw3); default: Apple's windows U0 / U8 / U16 / U24 and the defaulted alpha */
   bool no_tcopy_cache;    /* section 14: copy a vector-load component at every use again (the pre-section-14 code; comparison switch) */
   bool args_uniform_src;  /* S6: kernel arguments as uniform SOURCE operands of iadd / imul when both sources are arguments (the shape of ktabx kernel 224; not hardware-proven) */
   unsigned peep;          /* S7: PEEP_* bits of the peepholes whose shapes have hardware precedent (default 0: off) */
   unsigned peep_unproven; /* S7: PEEP_* bits of peepholes whose shape has NO hardware precedent (default 0: off) */
   bool precedent_replay;  /* `--precedent=replay`: strict, relaxed exactly where the analysis results E19.1 / E19.4 name replay precedent (push with the token-8 wait, last-use drop on the index of a device load) */
   bool precedent_off;     /* fix pass 1: `--precedent=off` = the old behaviour; the default (`--precedent=strict`) prefers forms with exact hardware precedent (docs/BACKEND.md "precedent") */
   unsigned st_ld_gap;     /* k25 (hardware FAIL 2026-11-21): a stack reload at most this many instructions after the store of the same word is never emitted (the reader takes the register) and is rejected by the validator; default AGX3_ST_LD_GAP_DEFAULT, `--stack-gap=N` (2 once the hardware ladder answers) */
   bool test_no_forward;   /* test hook (`--test-no-forward`): the spiller does not forward the register (reproduces the k25 miscompilation; the validator then refuses it) */
   bool frag_uniform_consts; /* s1a: non-code colour constants become uniform sources of packflt (rung 3a, the shape of r2_f_layered) instead of ldimm */
   const char *rt_format;  /* s1a: render target format of a fragment compile (NULL = not a fragment compile) */
   unsigned typed_fmt[24];   /* PSTBUF: DXGI format of the typed buffer views of a pixel program, t<n> = n, u<n> = 16 + n (agx3c_key.typed_fmt) */
   unsigned rt_nbound;     /* PSGAP: bound render targets of the key (highest bound index + 1; 0 = not a fragment compile) */
   bool rt_mixed;          /* GG3R R.2: the key's targets differ in format or have a gap (NONE): the mixed-target epilogue; rt_fmt_t[t] = the table name of target t (NULL = no target) */
   const char *rt_fmt_t[8];
   bool rt_alpha;          /* round 21a: the one-channel target holds alpha (A8_UNORM on the r8 storage): channel 0 stores the pixel's alpha */
   bool frag_tail;         /* s2a: the compiled program is the TAIL of a fragment program whose head is a captured template (texture block, discard block): no `pixwait #1 #0x200` of its own, no 0x40 on its first instruction */
   bool frag_texture;      /* s2a: the fragment program begins with the captured texture staging + sample block (template, inserted by the Python driver): the sample result is pinned to R0..R3 (docs/FRAGMENT.md S2-4) */
   bool no_near_hint;      /* s2a vertex body: modifier words are #0x10 (last use) or #0x0, never the near hint #0x20 (the reference listing of the vertex spike) */
   unsigned grid[3];       /* S5: dispatch size in threads when known (0 = unknown): the per-lane atomic rule needs to know the dispatch is one-dimensional */
   struct agx3_blend blend; /* fragment compile: blending / write mask of render target 0 (agx3_binding.h; all zero = off, full mask) */
   struct agx3_blend blend_t[8]; /* GG3B: blending / write mask of render targets 1..7 (the key's blend_t; only with mrt_blend) */
   bool mrt_blend;         /* GG3B: some target of a several-target compile blends or has a partial write mask (AGX3_PK_MIXED_RT + blend_t / blend): the mixed epilogue does the blending per target */
   unsigned smask;         /* MSAAFIX3: 0x100 | mask = the pipeline key's AGX3_PK_SMASK (the coverage frame of r3_ms4_smask with this sample mask); 0 = none */
   unsigned fe_ms;         /* MSAA5 SMPLUT: the pipeline key's sample count, set before the fragment front end (spec constant 0 of dxil-spirv's sample-position LUT); 0 = unknown */
   unsigned ms;            /* MSCOLOR: the pipeline key's sample count (AGX3_PK_SAMPLES: 2, 4, 8); 0 = single sample.  The colour store takes the coverage form (agx3_isel.c frag_ms_*) */
   bool no_depth_out;      /* section 19: the pipeline key's AGX3_PK_NO_DEPTH_OUT (no depth buffer / depth test off): an SV_Depth output is dropped */
   unsigned smp_lo;        /* P9HANG.md round 10: sample results are placed first, below R<smp_lo> (native env AGX3C_SMPLO, 0 = off) */
   unsigned hoist_batch;   /* P9HANG.md round 10: samples per hoisted batch (native env AGX3C_HOISTB, 0 = AGX3_HOIST_BATCH) */
   unsigned nocompact;     /* P9HANG.md round 12: pixel interpolation slots over every declared component of each location read (Apple's layout; native env AGX3C_NOCOMPACT=1, 0 = read components only) */
   unsigned tex8;          /* P9HANG.md round 2: AGX3_TEX8_* bits for the samples of a general-path pixel program (native env AGX3C_TEX8, default AGX3_TEX8_DEFAULT; 0 = the code of agx-int-133) */
};
/* P9HANG.md round 2 (the 8-sample hang): how a general-path pixel program stages and issues its texture samples.
 *   WIN     every sample gets its own coordinate window U0/8 .. U14/8 (U4..U7 skipped in a program that reads a CBV), Apple's choice in every oracle program (k8, kx8, dep8, dep16);
 *           the UMD sizes the staging area from ustage_end (LDSHDR sizes byte 1).  More samples than windows re-use them in turn; a staging copy into a window a pending sample
 *           still reads first waits for that sample (agx3_waits: a carrier).
 *   HOIST   samples back to back: in a straight-line program each sample (with its coordinate arithmetic and staging copies) moves above the readers of earlier results (agx3_tex_hoist)
 *   SERIAL  one sample in flight: the wait for a sample's result comes before the next staging copy / sample (the opposite bisection point)
 *   LOWTOK  staging / sample tokens take the lowest free token instead of the rotation 1..7 (Apple's compute choice; no wrap pattern)
 *   LASTB33 bit 33 only on the program's last texture instruction (Apple's dep8 / k8), not on the last of every waited batch
 *   B6      flags bit 6 (0x40) on the program's last implicit-lod sample (Apple's k8 / dep8 / kx8 / tx_ps; never set by us before)
 *   WIN32   windows up to U31 (16 windows; byte 1 = 4) instead of U15
 *   ALWAYS  apply the bits to every program with 2 or more samples; without it only to programs with 5 or more (all that ran on the M5 had at most 4: their code is unchanged)
 *   NOREUSEWAIT  drop the wait of a staging copy into a window a pending sample still reads (agx3_waits): the exact agx-int-133 code (with AGX3C_TEX8=0x100), for a bisection only;
 *           the old pattern needs that wait in k16 / kx8 (the last pair) and in tb_ps (SampleBias: the /16 window re-stages U0 while the first sample reads it) */
/* the research notes T4 (agx-tex8c): LOADSFIRST (0x800, off by default) moves the device loads (ld128) of a straight-line pixel program, with the arithmetic that computes their address, in front of the
 * first pixwait / staging copy / sample (Apple's kx8 has no device load between samples: its taps are preloaded uniforms); the hardware A/B for the kx8 hang.
 * P9HANG.md round 3 (2026-11-26): on the M5 every hung variant re-stages a window after its reader's result was consumed (k8 0x100 and 0x1 differ ONLY in the window numbers: 0x1 runs,
 * 0x100 hangs); no variant without a re-staged window ever hung.  The default therefore gives every sample a window of its own up to 32 windows:
 *   CBVSKIP a program that reads a CBV skips U4..U7 (round 2; the staging windows and the uniform words, where the CBV pointers U4/8, U6/8 live, are different storage: Apple's kx8
 *           stages U0..U31 while it reads U6..U35 as uniforms and the descriptors as U0/8, U2/8)
 *   WIN64   windows up to U63 (32 windows; sizes byte 1 up to 8).  Apple's largest pixel staging seen is U0..U39 (k20 / k24); U40..U63 are unproven
 * more samples than windows re-use them in turn (the re-use wait keeps a pending reader safe): unproven, programs above 32 samples only */
enum { AGX3_TEX8_WIN = 1, AGX3_TEX8_HOIST = 2, AGX3_TEX8_SERIAL = 4, AGX3_TEX8_LOWTOK = 8, AGX3_TEX8_LASTB33 = 16, AGX3_TEX8_B6 = 32, AGX3_TEX8_WIN32 = 64, AGX3_TEX8_ALWAYS = 128, AGX3_TEX8_NOREUSEWAIT = 256,
       AGX3_TEX8_CBVSKIP = 512, AGX3_TEX8_WIN64 = 1024, AGX3_TEX8_LOADSFIRST = 2048,
       AGX3_TEX8_LOADSWAIT = 4096 };   /* P9DWM.md: LOADSWAIT = no device load pending while a staging copy or a sample issues (the first one waits for every ld128) */
#define AGX3_TEX8_DEFAULT (AGX3_TEX8_WIN | AGX3_TEX8_HOIST | AGX3_TEX8_WIN64 | AGX3_TEX8_LOADSFIRST)   /* 139 hardware: 0x403 hangs p9_kx8, 0xc03 does not; AGX3C_TEX8=0x403 selects the old default */
/* the coordinate window (first word, 2-word units) of the k-th sample of a program under the AGX3_TEX8 bits `tex8` (WIN set); cbv: the program reads a constant buffer */
static inline unsigned agx3_tex8_window(unsigned tex8, bool cbv, unsigned k)
{
   const bool skip = cbv && (tex8 & AGX3_TEX8_CBVSKIP);
   const unsigned nwin = tex8 & AGX3_TEX8_WIN64 ? 32u : tex8 & AGX3_TEX8_WIN32 ? 16u : 8u, u = k % (nwin - (skip ? 2u : 0u));
   return 2 * (skip && u >= 2 ? u + 2 : u);
}
enum { PEEP_CMP = 1, PEEP_IMM = 2, PEEP_MOD = 4, PEEP_SKIP = 8, PEEP_RET = 16, PEEP_CSE = 32,
       PEEP_IIMM = 64, PEEP_FIMM = 128, PEEP_COPY = 256, PEEP_DCE = 512 };   /* section 15: the native path's immediate forms, copy propagation, dead code (agx3_peep.c) */
enum { AGX3_RA_COMPACT = 0, AGX3_RA_CORPUS = 1, AGX3_RA_TRIVIAL = 2 };
/* hardware: reload 1 instruction after its store FAILS (k25), 5 passes (k23); 2..4 unknown, treated as unsafe */
#define AGX3_ST_LD_GAP_DEFAULT 4
#define AGX3_TG_IMM_MAX 0x3ffc   /* section 15: largest threadgroup byte offset folded into op13237 / op14209 (gpudb rows reach 0x3000; 32 KB of threadgroup memory) */
extern AGX3_TLS struct agx3_options agx3_opts;

enum agx3_opk {
   OPK_IMM,
   OPK_DST,   /* register written */
   OPK_SRC,   /* register read */
   OPK_UNI,   /* uniform window U<v>/<imm> */
   OPK_SR,    /* special register: sr names the register */
   OPK_FLAG,  /* FLAG<v> */
   OPK_LABEL, /* @label (control flow, S2) */
};

/* special registers used in S1 (names as in the listing; ISA reference 1.5) */
enum agx3_sr {
   SR_TP_IN_GRID_X, SR_TP_IN_GRID_Y, SR_TP_IN_GRID_Z,
   SR_TG_X, SR_TG_Y, SR_TG_Z,
   /* S5: 16-bit special registers (op14981 into the low half, then op575 zeroes the high half: kernels g5_sr_local_x, g5_sr_tgsz_x, g5_sr_lin_id) */
   SR_LOCAL_X, SR_LOCAL_Y, SR_LOCAL_Z,
   SR_TG_X_SIZE, SR_TG_Y_SIZE, SR_TG_Z_SIZE,
   SR_LIN_ID,
   /* s1a (fragment): read by op14981 into a low half, nothing zeroes the high half (fs_front captured) */
   SR_BACKFACE,
   /* vertex stage (gaps): read by op14980 into a whole register; captured in vs_main / vs_inst / vs_full (`rld R0, #0x100000, SR_VERTEXID, #0`, `rld R4, #0x100000, SR_INSTID, #0`) */
   SR_VERTEXID, SR_INSTID,
   /* fragment (capture session G, g_r_cent_mix): coverage info, read by op14981 into a low half and consumed by op12622 (the centroid sample selector) */
   SR_CVGINFO,
   /* fragment (g_c_discard / g_c_discard_vary / r_discard): the instance value word that the coverage block starts from (`rld R4L, #0x200000, SR_INSTVAL`), MC register 19 */
   SR_INSTVAL,
   SR_COUNT
};
bool agx3_sr_is16(unsigned sr);
const char *agx3_sr_name(unsigned sr);
int agx3_sr_from_name(const char *name);

struct agx3_op {
   uint8_t kind;
   uint8_t half;   /* SRC / DST: 0 = whole register, 1 = low half (R5L), 2 = high half (R5H) */
   uint8_t off;    /* S5: component of a register tuple: the register is reg[v] + off (an extraction from a vector load, a tuple member of a build) */
   uint8_t ntup;   /* S5: 2 / 4 = the operand is a register pair / quad (printed R4_R5_R6_R7); 0 = a scalar */
   uint32_t v;     /* virtual register, uniform start, special register, flag number */
   uint32_t reg;   /* physical register (after RA) */
   uint64_t imm;   /* immediate; uniform window width */
};

struct agx3_instr {
   uint16_t id;
   uint8_t nops;
   struct agx3_op ops[AGX3_MAX_OPS];
};

struct agx3_block {
   struct agx3_instr *ins;
   unsigned n, cap;
   int succ[2];
   unsigned nsucc;
};

/* ---- control flow (agx3_cf.c) ---- */
enum agx3_scope_kind { SCOPE_IF, SCOPE_LOOP };

struct agx3_func {
   struct agx3_block *blocks;
   unsigned nblocks;
   unsigned nvregs;     /* virtual registers are 0 .. nvregs-1 */
   unsigned *reg;       /* vreg -> physical register (after RA; start register of a pair / quad) */
   unsigned num_gprs;   /* highest physical register + 1 */
   uint8_t *vclass;     /* S4: vreg -> register class (enum agx3_rclass); NULL = every value is a full 32-bit register */
   unsigned vclass_n;
   unsigned *vhalf;     /* S4: vreg -> 0/1: the half of register reg[v] that a 16-bit value (RC_H16) occupies; NULL = none */
   unsigned ra_copies_removed; /* S4: phi copies the allocator coalesced away */
   unsigned ra_pressure;       /* S4: highest number of 32-bit register slots live at once */
   /* S6 spilling (agx3_spill.c) */
   uint8_t *vflag;             /* vreg -> VF_* bits */
   unsigned vflag_n;
   unsigned frame_words;       /* stack frame in 32-bit words per thread (specTPR A = B); 0 = no stack */
   unsigned nspill_webs;       /* values (webs) that live in the stack */
   unsigned nspill_stores, nspill_reloads;
   unsigned nslot_words;       /* distinct stack words used */
   unsigned u03_used;          /* the kernel reads u0..u3 (buffers 0 and 1): the state-block words 4..7 are off limits (ANSWER E8) */
   /* S6 arguments: kernel arguments by raw pointer-table slot (two 32-bit words per slot) */
   bool args_usrc;             /* an argument is a uniform SOURCE operand somewhere (the shape of ktabx kernel 224) */
   unsigned peep_fused, peep_imm, peep_unproven, peep_cse, peep_skips, peep_fimm, peep_copy;   /* S7: compares fused into a flag / constant shifts as immediate forms (with precedent) / folds without precedent */
   unsigned npins;              /* s2a: values pinned to a physical register (live-ins and live-outs of a vertex body); the allocator honours them */
   struct { unsigned v, reg; } pins[64];
   unsigned load_smp;           /* E1: sampler element the Load instructions name (= number of kernel samplers) */
   unsigned cs_pairs;           /* E1: descriptor pairs of a compute kernel (AGX3_CS_PAIR_* bits, agx3_binding.h) */
   unsigned arr_slot;           /* section 15: array-texture clamp words (AGX3C_ARRAY_CLAMP): pointer-table slot + 1 of the qword (0 = none), set by fix_tgbase */
   bool arr_words;              /* section 15: an operand reads the array clamp words (off = 3: U<a>/4, off = 4: U<a+1>/4 until fix_tgbase) */
   bool ps_discard;             /* INTEGRATION.md 015: a pixel program with the discard frame (its staging copy takes the lowest free token, Apple's 1) */
   bool ps_depth;               /* section 19: a pixel program with the depth-output frame (op622; staging copies U0 / U1 take the lowest free token as the discard frame's) */
   unsigned tex8;               /* P9HANG.md round 2: AGX3_TEX8_* bits in force for this program (a general-path pixel program only; 0 otherwise) */
   unsigned img_slot, img_nwords;   /* UAVATOM1 (CSIMGATOM): the handle words of the RW textures of the compute image atomics (op16257 U<h>/4; off = 5, v = texture index until fix_tgbase): pointer-table slot + 1 of the first slot, number of words (highest index + 1) */
   bool tg_base;                /* section 14: an operand reads the threadgroup base word (off = 2 until fix_tgbase) */
   unsigned arg_first_slot, arg_words;   /* first raw slot (= highest buffer slot + 1, at least 2), number of 32-bit argument words used (highest index + 1) */
};
enum { VF_SPILLED = 1, VF_RELOAD = 2 };   /* VF_SPILLED: a web whose home is a stack slot (never coalesced, never read except by its store); VF_RELOAD: a short-lived reload target */
#define AGX3_ID_STSTACK 615
#define AGX3_ID_LDSTACK 14982
#define AGX3_STORE_FLAGS 0x80700000ull   /* flags word of the proven store of ktabx kernel 223 / rp2x_spill_own: operand 2 of op615 */
#define AGX3_RELOAD_FLAGS 0x800000ull    /* flags word and last operand of the proven reload: token 8, like lddev */
#define AGX3_FRAME_RESERVED_LO 4         /* state-block words 4..7 hold the save of u0..u3 (ANSWER E8) */
#define AGX3_FRAME_RESERVED_HI 7

/* S4 register classes (docs/BACKEND.md "register allocation"): sizes in 16-bit halves of the 252-half register file.
 * RC_R32 is the only class the instruction selection produces today; the others are what the allocator is prepared for
 * (tuples are even-aligned in every hardware-passed kernel, E13 says the real need is unknown, so the proven alignment is kept). */
enum agx3_rclass { RC_R32 = 0, RC_H16, RC_PAIR, RC_QUAD, RC_COUNT };
unsigned agx3_rclass_size(unsigned cls);   /* halves */
unsigned agx3_rclass_align(unsigned cls);  /* halves */
unsigned agx3_vreg_class(const struct agx3_func *f, unsigned v);

/* info the driver reads (design 6.4 `struct agx3_shader_info`; S1 fields) */
struct agx3_shader_info {
   unsigned nbuf;        /* highest buffer slot used + 1 */
   unsigned frame_words; /* 0: no stack in S1 */
   unsigned tgmem_bytes; /* S5: shared memory bytes (nir->info.shared_size) */
   bool uses_barrier;    /* S5 */
   unsigned num_gprs;
   unsigned ninstr;
   /* S6 */
   unsigned rawmask;     /* pointer-table slots that carry a raw 64-bit argument value (bit k = slot k) */
   unsigned arg_first_slot, arg_words, nspill_webs, nspill_stores, nspill_reloads, nslot_words;
   unsigned load_smp;    /* E1: P_smp element of the implicit Load sampler */
   unsigned cs_img_slot, cs_img_nwords; /* UAVATOM1: pointer-table slot + 1 of the first RW-texture handle slot (0 = none; binding class 10), words used */
   unsigned cs_arr_slot; /* section 15: pointer-table slot + 1 of the array clamp words (0 = none; binding class 7) */
   unsigned cs_pairs;    /* E1: AGX3_CS_PAIR_* bits; buffer slot k of the NIR is pointer-table slot k + popcount(cs_pairs) */
   unsigned ustage_end;  /* IMGSTORE.md 6: highest uniform staging word + 1 (staging copies and the windows of texture reads / image stores; 0 = none); the UMD's LDSHDR sizes byte 1 = ustage_end >> 3 */
   bool args_uniform_src;
   /* s1a: fragment stage */
   bool fragment;
   unsigned frag_nslots;                 /* interpolation slots used (1-based numbers 1..n in the program) */
   unsigned frag_tmask;                  /* MSAADEC203: bit t = the program writes a component of render target t (c->ftmask) */
   unsigned frag_depth_out;              /* section 19: the program writes depth (op622): PunchThrough, flag_26, conservative depth 0 (hardware fact) */
   unsigned frag_zero_word;              /* INTEGRATION.md 015 / 026: the program has the discard frame (PunchThrough pass, the 0x27 / 0x97 ESL words); since 026 it reads no uniform for it */
   unsigned frag_gentex;                 /* textures through the general path (no fs_tex template): the fragment pairs U0/8 / U2/8, Load sampler = load_smp */
   unsigned frag_tex_on, frag_tex_loc, frag_tex_kind;
   unsigned frag_tex_reg1, frag_smp_reg1;   /* D.25: the template's t / s register + 1 (0 = unknown) */   /* frag_tex_kind: 0 plain, 1 level 1.0, 2 level 2.0, 3 bias 4.0, 4 offset (1,0) (capture g_r_tex9 / r_tex_lod); */
      /* the texture template's coordinate varying: VARYING_SLOT_VAR0 + frag_tex_loc (slots 1, 2) */
   unsigned frag_slot_base;              /* gaps: slot number of entry k is k + 1 + frag_slot_base (texture program: the coordinate varying has slots 1, 2) */
   unsigned frag_slot_mode[32], frag_slot_cf[32];     /* 0 smooth, 1 flat, 2 noperspective; the cf register the program reads slot k from */
   unsigned frag_slot_loc[32], frag_slot_comp[32];   /* slot k+1 = varying location (VARYING_SLOT_VAR0 + n -> n) and component */
   unsigned frag_nouts;                  /* lstcol instructions (render targets written) */
   bool frag_blend_const;                /* blending: the equation reads the blend constant (U3..U6, loaded by the fragment ESL block of r_bl_const) */
   bool frag_ms_loop;                    /* MSLOOP4: the program has Apple's 4x per-sample loop frame (the pipeline's pass words of g10_ms4_psatom follow)  */
   bool frag_blend_tile;                 /* blending: the program reads the tile colour (lldcol): the pass type of the pipeline is Translucent */
   unsigned frag_nuvst;                  /* always 0 in a fragment program (the generator reads it with the vertex outputs) */
   unsigned frag_pack_codes[4], frag_ncodes;   /* packflt immediate codes used */
   float frag_ucons[4];                  /* --frag-consts=uniform: the constants U0..U3 must hold */
   unsigned frag_nucons;
};

/* s2a vertex ABI (set by the driver from the base capture, docs/VERTEX.md): attribute components fetched into registers, output components the captured block reads */
#define AGX3_VABI_LAYER 0x7000u   /* LAYERED4 (GSLAYERHW): the output loc of the hardware layer, the LAST output slot (Apple vs_lay8: position, varyings, layer) */
#define AGX3_VABI_PSIZE 0x7001u   /* GSPOINT (POINTS): the output loc of the point size (after the varyings); the vertex shader never writes it (D3D has no point size): a constant 1.0f */
#define AGX3_VPOUT_LOC 0xfeu   /* GEO4 (VPARRAY): the vertex output location of the hardware viewport select (VARYING_SLOT_VIEWPORT store), exported LAST */
struct agx3_vabi {
   unsigned nin, nout;
   unsigned generic;      /* general vertex mode: a component of a fetched attribute beyond its fetched count reads as the D3D default (0, 0, 0, 1) */
   struct { unsigned loc, comp, reg; } in[64];      /* loc = attribute location, comp = component, reg = physical register that holds it at the start of the body */
   struct { unsigned loc, comp, reg; } out[48];     /* loc 0 = gl_Position, 1 + n = varying location n; reg = register the captured block reads */
};
extern AGX3_TLS struct agx3_vabi agx3_vabi;
struct agx3_vinfo {
   unsigned nin, nout;
   unsigned in_loc[32], in_comp[32], out_loc[48], out_comp[48];
};
extern AGX3_TLS struct agx3_vinfo agx3_vinfo;

/* ---- table (agx3_table.c) ---- */
struct agx3_opinfo {
   unsigned id;
   const char *name;
   const char *pattern;
   uint64_t base_flags; /* operand 1 (or 0 for '#'-first patterns) as in the hardware-passed kernels */
};
const struct agx3_opinfo *agx3_opinfo(unsigned id);
bool agx3_is_producer_load(unsigned id);   /* lddev / ldtg: token 8 */
bool agx3_is_pseudo(unsigned id);          /* S5: ids that exist only between isel and the post-RA lowering (no code) */
bool agx3_is_producer_rld(unsigned id);
bool agx3_fp8_code(uint32_t bits, uint32_t *code);   /* agx3_peep.c: the 8-bit float immediate of a 32-bit float (exact only) */    /* rld: tokens 1..7 */
bool agx3_is_render_id(unsigned id);       /* s1a: ids of the fragment stage (captured render programs only) */
unsigned agx3_flags_index(const struct agx3_instr *i); /* operand index of the flags / wait word */
bool agx3_is_stack_op(unsigned id);                    /* S6: op615 store / op14982 reload */

/* ---- fragment stage (agx3_frag.c, agx3_isel.c; docs/FRAGMENT.md) ---- */
struct agx3_rtfmt {
   const char *name;
   unsigned ncomp;      /* colour components (packed pairwise, low half first) */
   unsigned lstcol_mask; /* operand 2 of the lstcol */
   const char *cite;    /* the captures the epilogue and the template come from */
   /* gaps item 4: what else differs between formats in the captured epilogues (r_fmt_*, r3_fmt_*) */
   unsigned pack_mode[2];   /* operand 2 of packflt for the low / high pair: 4 unorm8, 5 snorm8, 0x10 srgb8 (r, g), 0x11 srgb8 (b, a: linear alpha) */
   unsigned lstcol_id;      /* 13971 (data R0, whole register) or 13963 (data R0L, 8-bit r8 / rg8) */
   bool lstcol_half;        /* the store data operand is the low half of P */
   /* formats beyond the 8-bit family (docs/GAPS.md G4; captures r_fmt_rgba16f / r16f / rg16f / r32f / rgb10a2 / rgba32f, r3_fmt_r32uint): how the colour reaches the store */
   unsigned pack;           /* AGX3_PK_*: 0 = the unorm / snorm / srgb pairs above (packflt 10246 / 10245), the others below */
   unsigned lstcol_tup;     /* 0 = the store data is P (whole register or low half); 2 / 4 = a register pair / quad built from the values (lstcol 13987 / 14019) */
};
enum { AGX3_PK_PAIRS = 0, AGX3_PK_F16 = 1 /* op990 f16fma per component into the halves of P */, AGX3_PK_NONE = 2 /* the 32-bit values as they are */, AGX3_PK_RGB10A2 = 3 /* op14568 packflt, four sources */, AGX3_PK_P16 = 4 /* GG3R: op10257 packflt of a pair into a whole register (unorm / snorm 16), one component: op10245 into the low half */, AGX3_PK_RG11B10 = 5 /* GG3R: op14567 packflt, three sources */,
       AGX3_PK_INT = 6 /* INTRT: integer channels clamped to the format and merged per pixel (agx3_isel.c frag_int_prepare): pack_mode[0] = bits (8 / 16; 10 = rgb10a2), pack_mode[1] = 1 signed */ };
const struct agx3_rtfmt *agx3_rtfmt_find(const char *name);
const char *agx3_rtfmt_list(void);
unsigned agx3_rtfmt_bytes(const struct agx3_rtfmt *f);   /* GG3R: bytes per pixel in the tile buffer: popcount(store mask >> 4) x the component class (lstcol mask & 3: 0 -> 1 byte, 1 -> 2, 2 -> 4) */
unsigned agx3_rtfmt_align(const struct agx3_rtfmt *f);   /* GG3R: tile offset alignment of a target (the oracle's mrt programs: 1 byte for 8-bit components, 2, 4) */
int agx3_imm_code(uint32_t f32bits);   /* packflt / f32add immediate code of a binary32 constant (the five proven values), -1 = none */

/* ---- IR (agx3_ir.c) ---- */
void agx3_func_init(struct agx3_func *f);
void agx3_func_free(struct agx3_func *f);
struct agx3_instr *agx3_emit(struct agx3_func *f, unsigned block, unsigned id,
                             unsigned nops, const struct agx3_op *ops);
unsigned agx3_new_vreg(struct agx3_func *f);
unsigned agx3_new_block(struct agx3_func *f);

#define OP_I(x)    ((struct agx3_op){.kind = OPK_IMM, .imm = (x)})
#define OP_D(r)    ((struct agx3_op){.kind = OPK_DST, .v = (r)})
#define OP_S(r)    ((struct agx3_op){.kind = OPK_SRC, .v = (r)})
#define OP_SL(r)   ((struct agx3_op){.kind = OPK_SRC, .half = 1, .v = (r)})
#define OP_DL(r)   ((struct agx3_op){.kind = OPK_DST, .half = 1, .v = (r)})
#define OP_DH(r)   ((struct agx3_op){.kind = OPK_DST, .half = 2, .v = (r)})
#define OP_SO(r, k) ((struct agx3_op){.kind = OPK_SRC, .v = (r), .off = (k)})                 /* component k of a tuple value */
#define OP_DT(r, n) ((struct agx3_op){.kind = OPK_DST, .v = (r), .ntup = (n)})                /* tuple destination */
#define OP_ST(r, n) ((struct agx3_op){.kind = OPK_SRC, .v = (r), .ntup = (n)})                /* tuple source (store data) */
#define OP_DO(r, k) ((struct agx3_op){.kind = OPK_DST, .v = (r), .off = (k)})
#define OP_U(n, w) ((struct agx3_op){.kind = OPK_UNI, .v = (n), .imm = (w)})
#define OP_SR(s)   ((struct agx3_op){.kind = OPK_SR, .v = (s)})
#define OP_F(n)    ((struct agx3_op){.kind = OPK_FLAG, .v = (n)})
#define OP_FTRUE() ((struct agx3_op){.kind = OPK_FLAG, .v = AGX3_FLAGTRUE})
#define OP_L(n)    ((struct agx3_op){.kind = OPK_LABEL, .v = (n)})

/* read the operand roles: calls cb(instr, operand index, is_dst, is_data, ctx) for every register operand */
typedef void (*agx3_reg_cb)(struct agx3_instr *i, unsigned opi, bool is_dst, bool is_data, void *ctx);
void agx3_foreach_reg(struct agx3_instr *i, agx3_reg_cb cb, void *ctx);
/* operand index of the modifier word for a source / data operand */
unsigned agx3_mod_index(const struct agx3_instr *i, unsigned opi, bool is_data);
bool agx3_is_mem_index(const struct agx3_instr *i, unsigned opi);

/* ---- text (agx3_print.c) ---- */
void agx3_print_instr(FILE *f, const struct agx3_func *fn, const struct agx3_instr *i);
void agx3_print_func(FILE *f, const struct agx3_func *fn, const char *header);
/* parse a listing (vregs = register numbers); returns false and fills err */
bool agx3_parse_listing(const char *text, struct agx3_func *f, char *err, size_t errsz);

/* ---- passes ---- */
bool agx3_ra_trivial(struct agx3_func *f, char *err, size_t errsz);        /* agx3_ra.c: S1/S2 allocation, the baseline */
bool agx3_ra(struct agx3_func *f, char *err, size_t errsz);                /* agx3_spill.c: S6 driver = S4 allocator + spilling to a fixed point */
bool agx3_ra_once(struct agx3_func *f, char *err, size_t errsz);           /* agx3_ra.c: one S4 allocation attempt (no spilling; restores the IR on failure) */
bool agx3_ra_failed_pressure(const char *err);                              /* the error text of agx3_ra_once is the "out of registers" one */
/* S6 validator: slots inside the frame, frame size = highest slot, words 4..7 only when u0..u3 are unused, a reload reads a slot that every path wrote with the same web,
 * a spilled web is read from a register only by its store */
bool agx3_validate_spill(const struct agx3_func *f, char *err, size_t errsz);
/* S4 validator: registers < R126, class alignment, one register per value, no two simultaneously live values share a
 * register, no value live at the entry. An independent recomputation from the IR (liveness over the same CFG). */
bool agx3_validate_ra(const struct agx3_func *f, char *err, size_t errsz);
void agx3_peephole(struct agx3_func *f);                                   /* S7: agx3_peep.c, on the linear stream before agx3_cf_build */
void agx3_lower_pseudo(struct agx3_func *f);                               /* S5: after allocation, before last use: QBUILD -> moves */
void agx3_lastuse(struct agx3_func *f);                                    /* agx3_lastuse.c */
bool agx3_validate_lastuse(const struct agx3_func *f, char *err, size_t errsz);
bool agx3_waits(struct agx3_func *f, char *err, size_t errsz);             /* agx3_waits.c */
bool agx3_validate_waits(const struct agx3_func *f, char *err, size_t errsz);
void agx3_loads_first(struct agx3_func *f);                                     /* agx3_waits.c, the research notes T4 (AGX3_TEX8_LOADSFIRST): the CBV device loads (ld128) and their address arithmetic in front of the first pixwait / staging copy / sample */
void agx3_tex_hoist(struct agx3_func *f);                                       /* agx3_waits.c, P9HANG.md round 2: samples back to back (AGX3_TEX8_HOIST, pre-RA, straight-line programs) */
void agx3_fill_info(const struct agx3_func *f, struct agx3_shader_info *info);

/* control flow structure: agx3_cf_build turns the linear stream in block 0 into blocks and edges
 * (error text for a malformed structure); agx3_validate_cf checks the structure, the flag
 * discipline and (unless agx3_opts.allow_unproven) the hardware-precedent rules */
bool agx3_cf_build(struct agx3_func *f, char *err, size_t errsz);
bool agx3_validate_cf(const struct agx3_func *f, char *err, size_t errsz);
bool agx3_func_has_cf(const struct agx3_func *f);
bool agx3_is_cf_id(unsigned id);
/* loop bodies: for every back edge b -> h (h <= b), blocks h..b. Returns the number of loops;
 * hdr/last are filled up to max entries */
unsigned agx3_find_loops(const struct agx3_func *f, unsigned *hdr, unsigned *last, unsigned max);

/* ---- driver entry (agx3_compile.c) ----
 * Compiles the entry point of a lowered NIR shader. On failure returns false and err holds
 * "unsupported: ..." or another message. */
struct nir_shader;
/* CAPIMPL2 (AGX3_GG_CAPIMPL): the vertex program has a texture instruction (the compiler's vertex texture window: U0/8 states, U2/8 samplers, the other words 4 up) */
bool agx3_vert_samples(struct nir_shader *nir);
bool agx3_compile_shader(struct nir_shader *nir, struct agx3_func *out,
                         struct agx3_shader_info *info, char *err, size_t errsz);
/* gaps item 4: the entry the UMD calls. The pipeline key (agx3_binding.h) carries what the fragment output instructions need to know about the render targets; for a pixel shader
 * rt_format[0] must name a format with a captured epilogue (agx3_rtfmt_list()), the other targets are NONE (one target) or equal to target 0 (four targets). Same results as
 * agx3_compile_shader with agx3_opts.rt_format set. */
struct agx3_pipeline_key;
bool agx3_compile_shader_key(struct nir_shader *nir, const struct agx3_pipeline_key *key, struct agx3_func *out,
                             struct agx3_shader_info *info, char *err, size_t errsz);

#endif
