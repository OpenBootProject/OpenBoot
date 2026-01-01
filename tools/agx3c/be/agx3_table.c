// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S1: the instruction table. Only the ids of the design's selection table (D4) that are
 * marked HW (a hardware run of the instruction itself) are listed. The patterns are those of
 * tools/agx3c/interp/layout.py; base_flags is operand 1 exactly as the hardware-passed kernels
 * of the kernel table write it (waits, tokens and the data last-use bit are OR-ed in later). */
#include <string.h>
#include "agx3_ir.h"

static const struct agx3_opinfo table[] = {
   {574,   "ldimm0",  "d#",         0},
   {12715, "ldimm",   "d##",        0},
   {14980, "rld",     "d#r#",       0},
   /* S5 ----- every id below occurs in a kernel of the table that passed on hardware (docs/BACKEND.md "S5") */
   {14981, "rld16",   "d#r#",       0},       /* g5_sr_local_x, g5_sr_tgsz_x, g5_sr_lin_id, g3_tg_rev_i */
   {575,   "ldimm_h", "d#",         0x20},    /* the same kernels: R.H = 0 after the 16-bit read */
   {15311, "shl_imm", "d##s###",    0},       /* g3_i8_sx */
   {16957, "ashr_imm", "d#s##",     0x20},    /* g3_i8_sx */
   {11084, "sext16",  "d#s##",      0},       /* g3_i16_sx */
   {13519, "ld8_16",  "d##B#s###",  0x800000},/* g3_ld8_lo, g3_ld16_lo, g3_i16_sx, g3_i8_sx */
   {17297, "st8_16",  "S##B#s###",  0},       /* g3_st8, g3_st16 */
   {13564, "ld64",    "d##B#s###",  0x800000},/* g3_ld64 */
   {17342, "st64",    "S##B#s###",  0},       /* g3_ld64 */
   {13582, "ld128",   "d##B#s###",  0x800000},/* g3_ld128 (the design table says 13588: the passed kernel is 13582) */
   {17360, "st128",   "S##B#s###",  0},       /* g3_ld128 */
   {13237, "ldtg",    "d##W#s###",  0x800000},/* g3_tg_rev_i / _u / _i2k / _i32k */
   {13249, "ldtg2",   "d##W#s###",  0x800000},/* section 16: vec2 / vec4 threadgroup loads (capg_rows_tgv.tsv) */
   {13273, "ldtg4",   "d##W#s###",  0x800000},
   {14209, "sttg",    "S##W#s###",  0},       /* same */
   /* fix pass 1: the form of g3_tg_rev_i / _i2k / _i32k (static base 0, index = low half of a register): op13231 / op14203. The black box `dis` names the ids 13237 / 14209 with an
    * immediate base `#0, #0` as these (the same bytes): the passed kernels have the 14-byte encoding of exactly this operand shape */
   {13231, "ldtg8",   "d###s###",   0x800000},
   {14203, "sttg8",   "S###s###",   0},
   {466,   "barrier", "###",        0},       /* g3_tg_rev_* (immediate 0x1114) */
   {10914, "atoml",   "##B#s###s#", 0},       /* g3_atoml_add .. g3_atoml_xor: per-lane atomic, no result */
   /* section 14: threadgroup atomic without a result, base = the 16-bit uniform U<k>/2 (the zero threadgroup word behind the pointer table, agx3_binding.h AGX3_CS_UNI_TGBASE); Apple's form
    * (GenerateHistogram, hist_atomic, FillLightGrid, ParticleTileCulling; capg_rows_tga.tsv): flags bit 41, `#0x2004020<code>`, U<k>/2, #0, R<idx>L, #m, #0, #4, R<data>, #m */
   {12636, "atomtg",  "##W#s###s#", 0x20000000000ull},
   /* section 17: threadgroup atomic WITH a result (oracle tgr, capg_rows_tga2.tsv): `R<d>, #0x20 | token << 20 | flags, #0x2004020<code>, U<k>/2, #0, R<idx>L, #m, #off, #4, R<data>, #m`;
    * the result is an rld-type token (1..7) */
   {12668, "atomtgr", "d##W#s###s#", 0x20000000020ull},
   {12669, "atomtgx", "d##W#s###s#", 0x20000000020ull},   /* GG5SPEC A.4: threadgroup compare-exchange with a result, data = the (compare, new) register pair */
   /* GG5SPEC A.1 / A.2 (oracle k_atomret_*, capg_rows_gg5.tsv): device atomics with a result (op10962, every code), compare-exchange with (op10963) / without (op10915) a result: the
    * token (bits 20..23 of the flags) is an rld-type one; the data of op10963 / op10915 is a register pair */
   {10962, "atomlr",  "d##B#s###s#", 0},
   {10963, "atomlx",  "d##B#s###s#", 0},
   {10915, "atomlxn", "##B#s###s#", 0},
   {AGX3_ID_QBUILD, "qbuild", "dssss", 0},    /* pseudo: no code, lowered after allocation */
   {AGX3_ID_VFETCH, "vfetch", "d#d#d#d#d#d#", 0},   /* s2a pseudo: live-in values of a vertex body (never printed as code) */
   {AGX3_ID_VUSE, "vuse", "s#s#s#s#s#s#", 0},       /* s2a pseudo: live-out values of a vertex body */
   {11079, "iadd_imm", "d##s#",     0},
   {11082, "iadd",    "d#s#s#",     0},
   {12592, "isub",    "d#s#s#",     0},
   {11756, "imul",    "d#s#s##",    0},
   {11757, "imad",    "d#s#s#s#",   0},
   /* section 14: 32 x 32 -> 64 multiply into a register pair (the high word = umul_high / imul_high; source modifier 0x8 = signed): Apple's constant-division code (oracle s14_oracle d_*),
    * 21 / 21 gpudb rows byte-exact (capg_rows_mul64.tsv) */
   {11724, "mul64",   "d#s#s##",    0},
   {443,   "and",     "d#s#s#",     0},
   {14496, "or",      "d#s#s#",     0},
   {17880, "xor",     "d#s#s#",     0},
   /* the shift kernels write 0x1000000 (wait bit of token 1) in the flags word */
   {15312, "shl",     "d##s#s##",   0x1000000},
   {17166, "lshr",    "d##s#s##",   0x1000000},
   {16959, "ashr",    "d#s#s#",     0x1000000},
   /* the compare / convert kernels write the destination hint 0x20 */
   {12297, "isel_cmp", "d##s#s###", 0x20},
   {12104, "int2flt", "d###s#",     0x20},
   {10225, "flt2int", "d###s#",     0x20},
   {3313,  "fmul_h",   "d#s#s#",     0x20},   /* MSCOLOR2: R0, #0x20, R0, #0x10, R1L, #0x10 (alpha * a half register: the 4x alpha-to-coverage scale, oracle a2c_s4) */
   {584,   "msk_from_int", "d##s#",  0},      /* MSCOLOR2: R0H, #0x0, #0x2, R0, #0x10 (the sample mask of an 8-bit coverage value, oracle a2c_v_s4 / capture r3_a2c) */
   {12290, "isel",    "d##s##s#s#", 0},
   {12320, "isel_h",  "d##s##s#s#", 0},   /* GG4SPEC C.1: the select with a half-register condition (oracle ff_fs) */
   {1020,  "fadd",    "d#s#s#",     0},
   {3312,  "fmul",    "d#s#s#",     0},
   {2212,  "ffma",    "d#s#s#s#",   0},
   {10605, "fsel",    "d##s#s#s#s#", 0},
   /* coverage pass (COMPILER-COVERAGE.md): the four approximate transcendentals, hardware-proven (gate g1-3, opbatch kernels 17-20, hardware fact, ops 3680 / 3872 / 1294 / 2592:
    * "approximate, 1 ulp; denormal input gives inf, exp2 is 1 ulp high"). Operand shape R,#,R,# of c_f32_math1 / c_f32_math2 / c2_fdiv_fast; the destination hint is 0 in the kernels. */
   {3680,  "frcp",    "d#s#",       0},
   {3872,  "frsqrt",  "d#s#",       0},
   {1294,  "fexp2",   "d#s#",       0},
   {2592,  "flog2",   "d#s#",       0},
   /* capture session G (CAPTURE-G-COMPILER.md E6 / E7): Apple's own programs for floor / ceil / trunc / rint (g_k_round: ops 3808 / 3824 / 3840 / 3792, one instruction each, value-exact on the
    * M5 edge table incl. +-0, +-2^23, inf, NaN) and the sqrt step (g_k_sqrt fast-math kernel: sqrt(x) = x * op4000(x), specials measured on the M5). Operand shape R,#,R,# like frcp. */
   {3808,  "ffloor",  "d#s#",       0},
   {3824,  "fceil",   "d#s#",       0},
   {3840,  "ftrunc",  "d#s#",       0},
   {3792,  "frint",   "d#s#",       0},
   {4000,  "fsqrtstep", "d#s#",     0},
   /* INTEGRATION 016.1: the sin / cos primitive sin(pi/2 s) / s of Apple's fast-math sin / cos (oracle sc_cs__main, c_f32_math1; 15 / 15 gpudb rows, capg_rows_trig.tsv): R,#0x20,R,# */
   {3968,  "fsincos", "d#s#",       0x20},
   {10891, "umsb",    "d#s#",       0x20},    /* ufind_msb: bit index of the highest set bit (inferred from Apple's spvFindUMSB code, oracle s11_oracle f1); 30 / 30 gpudb rows */
   /* c_f32_cmp (corpus 1, Apple's == != < <= > >= over a 8 x 8 table of 0, -0, 1, -1, 2, inf, -inf, NaN; hardware fact, hw_proven): op10692 = (a cc b) ? #t : #f into a 16-bit half
    * (R.L), the high half cleared by op575. Operand shape of op12297 (isel_cmp). cc: 0 ==, 1 <, 2 >, 5 >=, 6 <=; != is cc 0 with the result immediates #0, #1; NaN compares false except !=. */
   {10692, "fcmp",    "d##s#s###", 0x20},
   /* S6 the stack: op615 (store) and op14982 (reload) occur in ktabx kernel 223 kx_spill_frame4 = the proven round trip rp2x_spill_own (docs/BACKEND.md S6) */
   {615,   "st_stack", "###s#",      0},   /* #slot (= 2 * word), #0, flags 0x80700000, Rsrc, #mod (bit 4 = last use) */
   {14982, "ld_stack", "d####",      0x800000},   /* Rd, #0x800000, #slot, #0, #0x800000: token 8 */
   {606,   "mov_u",    "d#B#",       0},   /* S6: Rd, #0, U<n>/4, #0: the uniform -> register move of Apple's own code (capture only; no kernel-table kernel has it) */
   {13555, "ld32",    "d##B#s###",  0x800000},  /* token 8 */
   {17333, "st32",    "S##B#s###",  0},
   /* S2 control flow: each of these ids and operand shapes occurs in a hardware-passed kernel
    * (cf_if_st, cf_ifelse, cf_nest3, cf_loop_dw, cf_loop_brk, cf_loop_brk3, cf_loop_if; docs/BACKEND.md) */
   {11169, "cmp_flag", "f##s##",     0},   /* FLAG = (R cc imm) for the active lanes */
   {11170, "cmp_flag_rr", "f##s#s#", 0},   /* S7: FLAG = (R cc R): cf_cmp_lt, cf_cmp_ge, cf_cmp_gt, cf_cmp_eq, cf_loop_* (cc c d e) */
   {17165, "lshr_imm", "d##s###",    0},   /* S7, NO hardware precedent (switch --peephole-unproven) */
   {12591, "isub_imm", "d#s##",      0},   /* S7, NO hardware precedent */   /* FLAG = (R cc imm) for the active lanes */
   {602,   "push",    "#F#",        0},   /* operand 0 = wait field (hardware: 0x1000000 / 0x80000000) */
   {603,   "push_not", "#F#",       0},   /* only #1 has hardware precedent; not emitted (see BACKEND.md) */
   {597,   "pop",     "##",         0},
   {595,   "else",    "#F#",        0},   /* `op595 #0x22200000000, FLAGTRUE, #1`: the else of a #1 if scope (oracle s11_oracle e1) */
   {598,   "break_not", "#F#",      0},
   {599,   "break",   "#F#",        0},
   {593,   "break_in", "#F#",       0},   /* section 18: a break inside if scopes of the loop, `op593 #0, FLAGn, #(2 + if scopes it leaves)` (oracle csnest_mix: #3 inside one #1 scope); AGX3C_NEST_APPLE only */
   {478,   "jump",    "#L",         0},
   {482,   "jump_none", "#L",       0},   /* S7: skip jump of an if arm (cf_jnone_fwd) */
   {AGX3_ID_LABEL, "label", "L",    0},   /* pseudo instruction: no code */
   /* E1 compute textures (CAPTURE-G-COMPILER.md section 10): 'W' = a uniform window / descriptor pair that is NOT a buffer base (no pointer-table slot of its own) */
   {612,   "copy_u",  "W##s#",      0},       /* copy U<n>/4 <- R: flags (wait + token) in operand 2 (AverageLuma, oracle k1) */
   {16349, "txf1",    "d####W##W##W#", 0},    /* Texture.Load, .x only (oracle k1) */
   {16257, "imgaddr", "d####W#s#W##W#", 0},      /* S6-W2 (AGX3_GG_PSATOM, capg_rows_psatom.tsv): the texel address of a RW texture's image state: R<d>_R<d+1>, flags, #0x180000001e904, #0, #0, U<table>/8, #0, U<handle>/4, #0, U<smp>/8, #0, #1, U<window>/8, wait */
   {10918, "atomimg", "##B####s#", 0},          /* S6-W2: the device atomic without a result at that address (register pair): flags, #0x2004020<code>, R<a>_R<a+1>, #m, #0, #0, #1, R<data>, #m */
   {10966, "atomimgr", "d##B####s#", 0},        /* UAVATOM1 (CSIMGATOM; oracle k_xchg / k_addr, capg_rows_csimgatom.tsv): the device atomic WITH a result at the texel address (register pair): R<d>, flags, #0x2004020<code>, R<a>_R<a+1>, #m, #0, #0, #1, R<data>, #m */
   {10967, "atomimgx", "d##B####s#", 0},        /* UAVATOM1 (oracle k_cmpx): compare-exchange with a result, data = the (new, compare) register pair */
   {16445, "txf4",    "d####W##W##W#", 0},    /* Texture.Load, four components (oracle k2, k6, k7) */
   {15677, "smpl",    "d####W##W##W#", 0},    /* SampleLevel (oracle k4, k11) */
   {15693, "smplb",   "d##W##W##W##W#", 0},   /* section 19: Sample with a bias half in a uniform (oracle ps_biascb: #0x21e884, U6/2 = pack(f16(bias), #0x102)) */
   /* GG2B (texture forms of every shape, GG2SPEC B.1): single-result compare samples (15581; 15597 with the layer half U<n>/2 as operand 3) and the array Load (16461, layer half) */
   {15581, "smplc",   "d####W##W##W#", 0},
   {15597, "smplca",  "d##W##W##W##W#", 0},
   {16461, "txf4a",   "d##W##W##W##W#", 0},
   {11840, "imgw",    "##W##W####", 0},       /* RW texture store, window /32 (oracle k6, k7) */
   {14741, "pack_u",  "W###s###",   0},
   /* GG2B3 (probes/tex k_cube, fs_impl): Apple's in-shader cube face selection.  op493 = major axis: R<n>L_R<n>H_R<n+1>L <- (x, y, z), the f32 |major| in the pair and the face (u16) in the third half
    * (the destination is a pair tuple with half = 3); op520 / op547 = the two other components selected by the major axis (s numerator, t numerator); op1574 U<n>/4 <- 0.5 + 0.5 * c * rcp (staging
    * word, token in operand 2) */
   {493,   "cube_ma",  "d#s#s#s#",  0},
   {520,   "cube_sc",  "d#s#s#s#",  0x20},
   {547,   "cube_tc",  "d#s#s#s#",  0x20},
   {1574,  "cube_st",  "W##s#s##",  0},
   /* 2-D array textures (CAPTURE-G-COMPILER.md section 13, oracle corpus O ParticleTileRender* / ParticlePS): the layer is rint (op3792) + f32 -> 16-bit (op10229 #0x2, #0x1), then the word 3 of the
    * /16 window: op14741 #0x4 (layer, constant lod) or op14745 #0x20404 (layer | lod half, register lod) */
   {14745, "pack2_u", "W###s#s##",  0},
   {14723, "pack_r",  "d##s###",    0x20},       /* SAMPLING3 CUBEARR: R<d> <- pack(R<s>L slice, #0x4) (oracle cubearr_var2; gpudb pack_smpir) */
   {14746, "pack3_u", "W###s#s#s#", 0},       /* SAMPLING3 CUBEARR: U<n>/4 <- pack(face R<a>L, lod half R<b>H, cube index f32 R<c>, #0x204ca) (oracle cubearr_var2) */       /* U<n>/4 <- pack(R<a>L, R<b>L, #0x20404) */
   {10229, "f2i16",   "d###s#",     0x20},    /* R<d>L, #0x20, #0x2, #0x1, R<s>, #m (Apple's layer conversion, 15 / 15 gpudb rows by the black box) */       /* U<n>/4 <- pack(R<s>L, #0x102): the register lod of SampleLevel, word 3 of a /16 window (oracle k18, s11_oracle l1..l4) */
   /* f32 <-> f16 (pack_half_2x16 / unpack_half_2x16): oracle corpus O compute programs, 228 / 228 gpudb rows byte-exact (capg_rows_fconv.tsv) */
   {1038,  "f2h",     "d#s##",      0x20},    /* R<d>L|H, #0x20, R<s>, #m, #0x80 */
   {1026,  "h2f",     "d#s##",      0x20},    /* R<d>, #0x20, R<s>L|H, #m, #0x80 */
   {14404, "nop",     "#",          0},
   {706,   "end",     "#",          0},
   /* s1a, fragment stage (docs/FRAGMENT.md): every id below occurs in a CAPTURED render program (tier "render capture", tests/data/render_precedent_db.json), none of them in a
    * kernel-table kernel. Patterns and base flags are the captured shapes (black-box dis of the code records of r2_t0, r_vary, r2_t_fspos, r2_f_front). */
   {2550,  "itrcoords", "d##",       0x20},   /* fs_vary: op2550 R0, #0x60, #0x0 (0x60 = 0x20 | 0x40 first-instruction flag) */
   {3664,  "f32rcp",   "d#s##",     0x20},   /* op3664 R2, #0x20, R0, #0x20, #0x0 */
   {2559,  "f32interp", "d##",       0x20},   /* op2559 R0, #0x20, #slot */
   /* capture session G (g_r_cent_mix, centroid_perspective + smooth): the centroid forms of itrcoords / f32interp. op2549 Rw, #0x20, #0, Rsel, #m = clip W at the centroid sample; op2558 Rc, #0x20, #cf, Rsel, #m =
    * the interpolant of cf register #cf at that sample; Rsel = op12622 of the coverage info (op14981 into a half from SR_CVGINFO). The CF table entry of a centroid varying is the smooth one (flags 0x1f / 0x1d). */
   {2549,  "itrcoords_c", "d##s#",   0x20},
   {2558,  "f32interp_c", "d##s#",   0x20},
   {12622, "cvgsel",   "d#s#",       0x20},
   {3248,  "f32mul_itr", "d#s#s###", 0x20},   /* op3248 R0, #0x20, Rc, #m, Rrcp, #m, #0x0, #slot */
   {10246, "packflt_rr", "d##s#s#",  0},      /* R0L, #0x0, #0x4, Ra, #m, Rb, #m */
   {10256, "packflt_ii", "d####",    0},      /* R0L, #0x0, #0x4, #code, #code */
   {10248, "packflt_ri", "d##s##",   0},      /* R0H, #0x0, #0x4, R, #m, #code (fs_layer: only the high half is captured) */
   {10245, "packflt_r", "d##s#",     0},      /* gaps: r_fmt_r8: R0L, #0x0, #0x4, R, #m (single source) */
   {13963, "lstcol_h", "S#######",   0},      /* gaps: r_fmt_r8 / r_fmt_rg8: R0L, #0x10, #0x10 / #0x30, #0, #1, #0, #0, #0 */
   {13971, "lstcol",   "S#######",   0},      /* R0, #0x10 (flags word: bit 4 = last use of the data), #0xf0, #0, #1, #0, #0, #0 */
   {990,   "f16fma",   "d#s##",      0},      /* formats: r_fmt_r16f / rg16f / rgba16f: R0L, #0x0, Rx, #m, #0x80 (f32 -> f16 into one half) */
   {13987, "lstcol_p", "S#######",   0},      /* formats: r_fmt_rgba16f / r3_fmt_rgba16unorm: R0_R1, #0x10, #0xf1, #0, #1, #0, #0, #0 */
   {13995, "lstcol_w", "S#######",   0},      /* formats: r_fmt_r32f / rgb10a2: R0, #0x10, #0x12, #0, #1, #0, #0, #0 */
   {14019, "lstcol_q", "S#######",   0},      /* formats: r_fmt_rgba32f: R0_R1_R2_R3, #0x10, #0xf2, #0, #1, #0, #0, #0 */
   {10257, "packflt_rw", "d##s#s#",  0},      /* GG3R oracle RG16Unorm / RGBA16Snorm: R0, #0x40, #0x6 / #0x7, Ra, #m, Rb, #m (a pair into a whole register) */
   {14003, "lstcol_pw", "S#######",  0},      /* GG3R oracle RG32Float: R0_R1, #0x10, #0x32, #0, #1, #0, #0, #0 */
   {14567, "packflt_3", "d##s#s#s#", 0},      /* GG3R oracle RG11B10Float: R0, #0x40, #0xe, Rr, #m, Rg, #m, Rb, #m */
   {14568, "packflt_4", "d##s#s#s#s#", 0},    /* formats: r_fmt_rgb10a2: R0, #0x0, #0x8, Rr, #m, Rg, #m, Rb, #m, Ra, #m */
   /* MSCOLOR (M1 oracle fs_col_s2 / s4 / f4_*_s4, rows capg_rows_mscolor.tsv): the colour store of a multisample target = the 1x id + 2 with the coverage half (rld SR_CVGINFO) as an extra source:
    * R0, #0x1000010, #0xf0, #0x0, R1L, #0x10, #0x0, #0x0, #0x0 */
   {13965, "lstcol_hc", "S###s####", 0},
   {13973, "lstcol_c",  "S###s####", 0},
   {13989, "lstcol_pc", "S###s####", 0},
   {13997, "lstcol_wc", "S###s####", 0},
   {14021, "lstcol_qc", "S###s####", 0},
   {14764, "pixwait",  "###",        0},
   {14763, "pixrel",   "##",         0},
   /* INTEGRATION.md 015: data-dependent discard, Apple's alpha-test frame (oracle CutoutDepthPS / DepthViewerPS, scenes/da_ps of the oracle run; rows capg_rows_discard.tsv):
    *   rld16 T.L = SR_INSTVAL; op11089 T.H = f(T.L); op11095 M.L = g(T.L, T.H); op10713 M.H = (a < imm8f) ? .. : U<zero>/2; copy U0/4 <- M; pixwait #1 #0x200; pixwait #0 #1; cmsk U0/4; pixrel #0 #1 */
   {11089, "cvg_a",    "d##s#",      0x20},   /* R3H, #0x1000020, #0x0, R3L, #0x420 */
   {11095, "cvg_b",    "d#s#s#",     0x20},   /* R0L, #0x20, R3L, #0x10, R3H, #0x410 */
   {10713, "fcmpsel_i", "d##s###s#", 0x20},   /* R0H, #0x20, #cc, Ra, #m, #imm8f, #0x0, U<z>/2, #0x0 */
   {14347, "cmsk",     "#W#",        0},      /* #wait, U0/4, #token | 0x10 */
   /* section 19 (oracle zd_var / mrt2z, r_depth_out): the depth output reads the pair U0 = coverage half | 0xff00 << 16, U1 = depth; the last operand is #0x100010 in every program */
   {1100,  "dfdx",     "d#s#",       0},      /* section 19 (oracle ddx_f): R0, #0x20, R0, #0x0 */
   {1132,  "dfdy",     "d#s#",       0},
   {622,   "depthf",   "#W#",        0},
   {12716, "ldimm_hw", "d##",        0x20},   /* R0H, #0x20, #0xff00: a 16-bit immediate into a half (zd_var@0112) */
   /* section 15: the immediate forms of the native peepholes (agx3_peep.c iimm_forms / fimm_forms; gpudb rows byte-exact, capg_rows_imm.tsv) */
   {2214,  "ffma_ci",  "d#s#s##",    0},      /* a * b + imm8f */
   {2220,  "ffma_bi",  "d#s##s#",    0},      /* a * imm8f + c */
   {2222,  "ffma_bci", "d#s###",     0},      /* a * imm8f + imm8f */
   {442,   "and_imm",  "d#s##",      0},
   {14495, "or_imm",   "d#s##",      0},
   {17879, "xor_imm",  "d#s##",      0},
   {12589, "isub_ri",  "d##s#",      0},      /* imm8 - b */
   {12300, "isel_umin", "d##s#s#s#s#", 0},
   /* INTRT (oracle ./scratch/intrt/probes: integer render targets with per-pixel values, rows capg_rows_intrt.tsv) */
   {12289, "isel_i8",  "d##s##s##",  0},      /* Rd = (a cc imm8) ? t : imm8: umin #0x9 / smin #0xd against #0xff / #0x7f (RGBA8Uint / RGBA8Sint) */
   {454,   "and16_imm", "d#s##",     0},
   {427,   "and16_imm_h", "d#s##",   0},      /* MSAAFIX3: r3_ms4_smask@0052 `R0H, #0x20, R0H, #0x10, #0xff` (the coverage frame of [[sample_mask]]) */      /* Rd.L = a.L & imm (#0xff: the byte of a signed / r8 / rg8 channel) */
   {15359, "merge8",   "d#s#s###",   0},      /* Rd.L|H = a.L[7:0] | b.L << 8 (#0x8, #0x8): two channels of an 8-bit integer target into one half */
   {610,   "copy_h",   "d#s#",       0},      /* Rd.H <- a.L (Apple's `copy`): the second channel of a 16-bit pair, the third byte of a masked rgba8 */   /* section 15: Rd = (a cc b) ? t : f (cc 9 / a), the array layer clamp (oracle s13 h1; 213 gpudb rows) */
   {1028,  "f32add_imm", "d##s#",    0x20},   /* fs_pos: op1028 R0, #0x20, #0x20, R0, #0x10 (immediate code 0x20 = 0.5) */
   {3320,  "f32setexp", "d##s#",     0x20},   /* fs_pos: op3320 R0, #0x20, #0x1, R0, #0x10 (the capture of `x / 64`) */
   {12416, "icmp16",   "d##s####",   0x20},   /* fs_front */
   {12704, "ldcfr",    "d###",       0},      /* r2_f_interp_flat, r_depth_out: Rt_Rt+1_Rt+2, #token field, #0x7, #cf register (flat varying component = the third register) */
   {10251, "packflt_hh", "d##s#s#",  0},      /* fs_front: R0L, #0x0, #0x4, R0H, #m, R0L, #m */
   /* blending (BLEND.md): every id below occurs in the captured r_bl_* programs (11 families), none in a kernel-table kernel */
   /* MSCOLOR5 (oracle v_*_s4, capg_rows_mscolor5.tsv): the per-colour-group wrapper of Apple's 4x blend */
   {13001, "lldcol_sel", "d###s####", 0},      /* the tile colour of the samples of a group: R, #0x2000800000, #0xf0, #0, R<sel>L/H, #0, #0, #0, #0 */
   {14753, "cvgsplit", "d#s####",    0},      /* R<n>_R<n+1> <- the coverage word split into four halves (two group masks each) */
   {17195, "shr16_imm", "d##s###",   0},      /* Rd.L = a.L >> #8 (the second group mask of a half) */
   {11172, "cmp16_flag", "f##s##",   0},      /* FLAG = (a.L cc 0): another colour group follows (#0xc: != 0) */
   {456,   "and16",    "d#s#s#",     0},      /* Rd.L = a.L & b.L: the coverage bits of one colour group (the store mask) */
   {12991, "lldcol_h", "d#######",   0x40},   /* section 19 (oracle bl_R8Unorm / bl_RG8Unorm): R2L, #0x2000800040, #0x10 / #0x30, #0, #1, #0, #0, #0: the tile colour into a half */
   {13015, "lldcol_p", "d#######",   0x40},   /* section 19 (oracle bl_RGBA16Float): R0_R1, #0x2000800040, #0xf1, ...: the four f16 of the tile into a pair */
   {12999, "lldcol",   "d#######",   0x40},   /* r_bl_*: R0, #0x2000800040, #0xf0, #0, #1, #0, #0, #0 (0x800000 = token 8 and bit 37 = the lddev batch flags of agx3_waits, 0x40 here) */
   {14433, "unpackflt2", "d##s#",    0},      /* R2_R3, #0x80000000 (token 8 wait), #0x4 (unorm8), R0L, #0x10: low half of the tile word -> r, g as f32; R0H -> b, a */
   {14432, "unpackflt1", "d##s#",    0x20},   /* R3, #0x20, #0x4, R3H, #0x10: one component (b) of the high half */
   {3184,  "f32mul_itrl", "d#s#s###", 0x20},  /* the saturating 12-byte form of the slot-token multiply op3248 (oracle varysat: saturate(in.col)); every rgba8 r_bl_* program */
   /* DWM (D3D11-PATH D.7): the saturating forms Apple's code uses for the blended source (oracle texsat / texk_alpha / varysat) */
   {926,   "f32mov_sat", "d#s##",     0x20},   /* R, #0x20, Rs, #0x10, #0x80: clamp to [0, 1] */
   {3128,  "f32setexp_sat", "d##s#",  0x20},   /* op3320 with the saturate: R, #0x20, #0x20, Rs, #0x10 (t.a * 0.5 clamped) */
   {3120,  "fmul_sat", "d#s#s#",      0x20},   /* op3312 with the saturate (oracle texvc_alpha: R, #0x20, Ra, #0x10, Rb, #0x10; texcb_alpha with a uniform source) */
};

const struct agx3_opinfo *agx3_opinfo(unsigned id)
{
   for (unsigned i = 0; i < sizeof(table) / sizeof(table[0]); i++)
      if (table[i].id == id) {
         if (id == 3312 && !agx3_opts.precedent_off) {      /* fix pass 1: the only passed kernel with op3312 (perf_apple_shape) writes the destination hint 0x20 */
            static AGX3_TLS struct agx3_opinfo fmul_strict;
            fmul_strict = table[i];
            fmul_strict.base_flags = 0x20;
            return &fmul_strict;
         }
         return &table[i];
      }
   return NULL;
}

bool agx3_is_cf_id(unsigned id)
{
   return id == 602 || id == 603 || id == 597 || id == 598 || id == 599 || id == 593 || id == 478 || id == 482 || id == 595;
}

bool agx3_is_stack_op(unsigned id) { return id == 615 || id == 14982; }

bool agx3_is_producer_load(unsigned id)
{
   return id == 14982 || id == 13555 || id == 13519 || id == 13564 || id == 13582 || id == 13237 || id == 13249 || id == 13273 || id == 13231 || id == 12999 || id == 12991 || id == 13015 || id == 13001;
}
bool agx3_is_producer_rld(unsigned id) { return id == 14980 || id == 14981 || id == 12704 || id == 12668 || id == 12669 || id == 10962 || id == 10963 || id == 10966 || id == 10967; }
bool agx3_is_render_id(unsigned id)
{
   return id == 2550 || id == 3664 || id == 2559 || id == 3248 || id == 10246 || id == 10256 || id == 10248 || id == 10251 || id == 13971 || id == 13963 || id == 10245 || id == 14764 || id == 14763 ||
          id == 1028 || id == 3320 || id == 12416 || id == 12999 || id == 12991 || id == 13015 || id == 1026 || id == 13001 || id == 14753 || id == 17195 || id == 11172 || id == 456 || id == 14433 || id == 14432 || id == 3184 || id == 926 || id == 3128 || id == 3120 || id == 990 || id == 13987 || id == 13995 || id == 14019 || id == 13965 || id == 13973 || id == 13989 || id == 13997 || id == 14021 || id == 14568 || id == 10257 || id == 14003 || id == 14567 || id == 12704;
}
bool agx3_is_pseudo(unsigned id) { return id == AGX3_ID_QBUILD || id == AGX3_ID_VFETCH || id == AGX3_ID_VUSE; }

unsigned agx3_flags_index(const struct agx3_instr *i)
{
   if (i->id == 615 || i->id == 612 || i->id == 14741 || i->id == 14745 || i->id == 14746 || i->id == 1574)
      return 2;
   const struct agx3_opinfo *oi = agx3_opinfo(i->id);
   if (oi && (oi->pattern[0] == 'd' || oi->pattern[0] == 'S' || oi->pattern[0] == 'f'))
      return 1;
   return 0;
}

static const char *sr_names[SR_COUNT] = {
   "SR_TP_IN_GRID_X", "SR_TP_IN_GRID_Y", "SR_TP_IN_GRID_Z", "SR_TG_X", "SR_TG_Y", "SR_TG_Z",
   "SR_LOCAL_X", "SR_LOCAL_Y", "SR_LOCAL_Z", "SR_TG_X_SIZE", "SR_TG_Y_SIZE", "SR_TG_Z_SIZE", "SR_LIN_ID", "SR_BACKFACE",
   "SR_VERTEXID", "SR_INSTID", "SR_CVGINFO", "SR_INSTVAL",
};

bool agx3_sr_is16(unsigned sr) { return sr >= SR_LOCAL_X && sr <= SR_BACKFACE; }   /* SR_BACKFACE is read by op14981 into a half too (fs_front) */

const char *agx3_sr_name(unsigned sr) { return sr < SR_COUNT ? sr_names[sr] : "SR_?"; }

int agx3_sr_from_name(const char *name)
{
   for (unsigned i = 0; i < SR_COUNT; i++)
      if (!strcmp(name, sr_names[i]))
         return (int)i;
   return -1;
}
