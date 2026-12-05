// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_cs.h - the compute launch of the UMD: the "CS buffer" of one dispatch (CDM control stream, USC state block, kernel pointer table, root-constant pool, shader) built from the compiled kernel
 * and the bound buffers, plus the compute record (agx_cmd_compute, agx_submit_abi.h) that names it.  Portable C, no Windows headers.
 *
 * The encodings are the ones the KMD's proven kernel jobs use (win/gpu/agxkmd/core/agx_chan.c: agx_cdm_build_launch_at, agx_cdm_set_dims_ex, agx_esl_tab_block_ex, agx_ktab_place_at; hardware: `agxlog -r`
 * compute PASS, kernel table) re-implemented here without the KMD's device types; tests/agxkmd_host/test_cs_umd.c links both and compares the bytes (a drift between the two fails the test).
 *
 *   +0x0000 CDM stream: 10 launch words, barrier, end       +0x0200 USC state block (pointer-table loads, SPECLM, LDSHDR, sizes, moves, end)
 *   +0x0800 pointer table: one 8-byte VA per kernel slot k (the compiler's slot numbering, U(2k)/8 in the program); a threadgroup-memory slot (0) follows when tgmem != 0
 *   +0x1000 root-constant pool: 0x100 bytes per constant buffer the dispatch passes as root 32-bit constants (agx_cs_desc.cbv_words)
 *   +0x2000 the four user-word slots (the KMD points user words 0xe..0x11 at them)    +0x3000 scratch page (user word 0x13)
 *   +0x4fc0 the constant-program line in front of the shader (as agx_ktab_place_at)   +0x5000 the shader
 */
#ifndef AGXUMD_CS_H
#define AGXUMD_CS_H

#include <stddef.h>
#include <stdint.h>
#include "agx_submit_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_CSB_CDM       0x0000u
#define AGX_CSB_USC       0x0200u
#define AGX_CSB_TABLE     0x0800u
#define AGX_CSB_CBV_POOL  0x1000u
#define AGX_CSB_CBV_BYTES 0x0100u
#define AGX_CSB_CODE      0x5000u
#define AGX_CSB_CODE_MAX  (AGX_CS_BYTES - AGX_CSB_CODE)
#define AGX_CS_MAX_SLOTS  8u
extern uint32_t agx_cs_code_cap;             /* largest kernel agx_cs_build takes (default 0x4000) */
/* E1 compute textures (tools/agx3c/be/agx3_binding.h AGX3_CS_PAIR_*): the descriptor-pair arrays live in the CS buffer, the pair slots 0.. point at them */
#define AGX_CSB_TEXSTATE  0x1800u            /* P_tex: 32-byte texture states, element i = resource i of the kernel's texture index space */
#define AGX_CSB_IMGSTATE  0x1900u            /* P_img: image states (AGX UNRESOLVED(uav-hw-state): the 32-byte texture state of the same texture is used, layout not decoded) */
#define AGX_CSB_SMPSTATE  0x1a00u            /* P_smp: 8-byte sampler words at stride 0x20 (agx3_binding.h), element load_sampler = the default Load sampler */
#define AGX_CS_MAX_TEX    8u
#define AGX_CS_MAX_SMP    17u                /* 16 kernel samplers + the Load sampler */
#define AGX_CS_TEX_STATE_BYTES 32u
#define AGX_CS_IMG_STATE_BYTES 32u
#define AGX_CS_SMP_STRIDE 0x20u
#define AGX_CS_PAIR_TEX   1u
#define AGX_CS_PAIR_IMG   2u
#define AGX_CS_PAIR_SMP   4u
/* the default Load sampler (point, clamp to edge, no lod limit: texstate.sampler_word of {nearest, clamp}) [needs evidence: Apple's own state for the implicit sampler of `read`] */
/* INTEGRATION.md 013: Apple's own word for the implicit sampler of `read` (M5 capture c_tex_read, sampler array element 0 at 0x100000e1be0: 00 00 0f 68 1b 07 00 00 = max lod 15, mip filter
 * nearest, wrap s / t / r 3, compare field 14); the word used before (ours: wraps 0, mip none, compare field 15) was a guess */
#define AGX_CS_LOAD_SAMPLER_WORD 0x0000071b680f0000ull
uint8_t agx_cs_sampler_field(uint32_t pairs, uint32_t nsmp, uint32_t load_sampler);   /* the LDSHDR sizes sampler-state field (agxumd_cs.c) */

#define AGX_CS_OK            0
#define AGX_CS_E_ARG        -1
#define AGX_CS_E_CODE       -2     /* no code, not 4-byte aligned, or longer than the buffer holds */
#define AGX_CS_E_DIMS       -3     /* group / local counts outside what the CDM launch encodes (Y / Z thread counts above 1: the launch word bits 19:17 are not decoded) */
#define AGX_CS_E_SLOTS      -4
#define AGX_CS_E_VA         -5     /* the CS buffer VA is not 64 KiB aligned / not inside the window the address pairs encode */

typedef struct agx_cs_desc {
    uint64_t cs_va;                         /* where the buffer is mapped */
    const uint8_t *code; size_t code_size;  /* the compiled kernel, ends with `end` (agx3c_result.code) */
    uint32_t nslots;                        /* the compiler's nbuf (highest slot + 1), 0..8; the table always has at least 2 qwords (the proven state block form) */
    uint64_t slot[AGX_CS_MAX_SLOTS];        /* the 64-bit value of every slot: a buffer's GPU VA (UAV / SRV / CBV) */
    uint32_t cbv_words[AGX_CS_MAX_SLOTS];   /* != 0: slot k is a root-constant buffer of that many 32-bit values, held in cbv_data[k] (slot[k] is ignored: the pool VA is used) */
    uint32_t cbv_data[AGX_CS_MAX_SLOTS][64];
    uint32_t groups[3], local[3];
    uint32_t tgmem_bytes;                   /* 0..32768 */
    uint32_t frame_words;                   /* per-thread stack frame (agx3c_result.frame_words) */
    /* E1: descriptor pairs (agx3c_result.tex_pairs); slots 0 .. popcount(pairs) - 1 are the pairs in the order tex, img, smp (the builder writes them, slot[] there is ignored) */
    uint32_t pairs;
    uint32_t ntex, nsmp;                    /* elements used in the texture index space / sampler states (nsmp includes the Load sampler at load_sampler) */
    uint32_t load_sampler;                  /* agx3c_result.load_sampler: the builder writes AGX_CS_LOAD_SAMPLER_WORD there when P_tex is present */
    uint8_t tex_state[AGX_CS_MAX_TEX][AGX_CS_TEX_STATE_BYTES];
    uint8_t img_state[AGX_CS_MAX_TEX][AGX_CS_IMG_STATE_BYTES];
    uint64_t smp_state[AGX_CS_MAX_SMP];
    /* IMGSTORE.md: bits OR-ed into the CDM barrier word (launch word 10, 0x60000160).  Apple sets bit 12 (0x60001160) exactly in the kernels that write an image (c_tex_write,
     * c2_twr_*, g_k_tex; read / sample kernels keep 0x60000160), and every hardware-proven image store (kerns 325-333, agx_ktab_cfg.w10x = 0x1000) ran with it.  0 = the old word. */
    uint32_t barrier_or;
    /* IMGSTORE.md: the LDSHDR sizes instruction (`07 01 00 0d` in Apple's c2_twr_lin_rgba8 and in the proven kern 325 block; ours `47 00 00 0d`).  sizes_img_on: write byte 1 =
     * sizes_b1 (nonzero only in image-writing kernels: c2_twr_* 1, g_k_tex 2, c_tex_write 3; meaning beyond that unknown) and, when sizes_smp0, clear the sampler field (bits 6..7 of
     * byte 0) as Apple's image-only c2_twr_* kernel has it */
    uint8_t sizes_img_on, sizes_b1, sizes_smp0;
} agx_cs_desc;
/* SECS0 (SECPLAN section 6, P1 / P-UNMAP): the security probe knobs.  AGXUMD_SECPROBE_SLOT0=<va> replaces the VA of pointer-table slot 0 (a cspass2 kernel's t0, the LOAD) and
 * AGXUMD_SECPROBE_SLOT1=<va> that of slot 1 (its u0, the STORE: a separate knob, off unless set) of one dispatch; hex, with or without 0x.  The dispatch's declared extents are not touched, so the
 * job reads / writes the address with no buffer behind it: the attacker's own capability (the KMD never reads inside the CS buffer).  agx_cs_secprobe_parse: 0 and *va, or -1 (NULL / empty /
 * not hex / more than 16 digits).  agx_cs_secprobe_apply: overrides cd->slot[0] / [1] from the two texts (NULL = not set); returns a bit mask (1 = slot 0, 2 = slot 1) of what it changed. */
int agx_cs_secprobe_parse(const char *text, uint64_t *va);
unsigned agx_cs_secprobe_apply(agx_cs_desc *cd, const char *slot0, const char *slot1);
void agx_cs_set_sizes(agx_cs_desc *d, uint32_t ustage_end, int image_only);   /* IMGSTORE.md 6: sizes byte 1 = ustage_end >> 3, sampler field 0 for an image-only kernel (agxumd_cs.c) */
#define AGX_CS_BARRIER_IMG_WRITE 0x1000u

/* Fills image (AGX_CS_BYTES, all of it written) and, when rec != NULL, the compute record for the same launch (data[] and ndata left to the caller: only it knows the extents). */
int agx_cs_build(const agx_cs_desc *d, uint8_t *image, agx_cmd_compute *rec);
/* the VA of the pointer table / of the root-constant pool entry k / of the shader, in a buffer mapped at cs_va */
uint64_t agx_cs_table_va(uint64_t cs_va);
uint64_t agx_cs_cbv_va(uint64_t cs_va, uint32_t slot);

/* PERF.md section 6 (compute batching): the control stream of a chain of n launches in the CS buffer of the chain's first record.  The single-dispatch stream of agx_cs_build is 10 launch words
 * (AGX_CS_LAUNCH_BYTES), the barrier 0x60000160 and the end word (macOS's c_* captures, hardware-proven).  A chain is n of those 0x2c-byte records (launch + barrier) and one end word: each launch names the
 * state block of its own CS buffer (the launch words agx_cs_build wrote there), the barrier after launch i < n - 1 is `barrier`, the one after the last launch the proven 0x60000160.
 * barrier: AGX_CS_BARRIER_FULL = Mesa's agx_cdm_barrier (libagx_dgc.h: bits 0..19, "with multiple launches in the same CDM stream ... set these after every launch", hk_dispatch_with_usc_launch), or
 * AGX_CS_BARRIER_SINGLE = the macOS word after a single launch.  No capture in ./scratch/agxcap-m5-* has two launches in one stream (every c_* / c2_* / c3_* scene is one dispatch per command buffer),
 * so neither form is hardware-proven for dependent launches on the M5: [unverified] until the cspass2 scenes pass with ComputeBatch. */
#define AGX_CS_LAUNCH_BYTES   0x28u
#define AGX_CS_CHAIN_REC      0x2cu
#define AGX_CS_BARRIER_SINGLE 0x60000160u
#define AGX_CS_BARRIER_FULL   0x600fffffu
#define AGX_CS_STREAM_END     0x40000000u
#define AGX_CS_BARRIER_IMG    0x60001160u          /* GENMIPS4: Apple's barrier of an image-writing kernel (bit 12), twice between the launches of generateMipmaps */
#define AGX_CS_CHAIN_MAX      AGX_CS_RING          /* (0x200 - 4) / 0x2c = 11 would fit before the state block */
/* writes the chain stream at image + AGX_CSB_CDM (image = the CS buffer of the first record, already built by agx_cs_build); launch[i] = the first AGX_CS_LAUNCH_BYTES of record i's CS buffer.
 * Returns the stream bytes, or AGX_CS_E_ARG (n outside 1..AGX_CS_CHAIN_MAX). n = 1 with any barrier gives agx_cs_build's own stream. */
int agx_cs_chain_stream(uint8_t *image, const uint8_t launch[][AGX_CS_LAUNCH_BYTES], uint32_t n, uint32_t barrier);
/* GENMIPS4: Apple's generateMipmaps stream shape (leading 0x60000160, 2 x 0x60001160 between launches, none behind the last); returns the stream bytes */
int agx_cs_chain_stream_img(uint8_t *image, const uint8_t launch[][AGX_CS_LAUNCH_BYTES], uint32_t n);

/* CDM launch word 0 of a dispatch with this threadgroup size (bit 19 = more than one thread in Y or Z) */
uint32_t agx_cs_launch_word0(const uint32_t threads[3], const uint32_t local[3]);   /* threads = groups * local per axis */

#ifdef __cplusplus
}
#endif
#endif
