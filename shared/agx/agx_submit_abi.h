// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agx_submit_abi.h - the private-data contract between the D3D12 user-mode driver (agxumd) and the
 * kernel-mode driver (agxkmd).  Portable C (stdint/stddef only), no Windows headers, so that the same
 * file is compiled by the UMD, by the KMD and by the Linux host tests.
 *
 * One WDDM submission (DxgkDdiSubmitCommandVirtual private data, copied by dxgkrnl to nonpaged pool)
 * carries ONE blob in the format below: a header and N render-pass records.  The KMD validates the blob
 * with agx_submit_validate() and then builds the firmware job records itself: one tiler (TA) job and one
 * 3D job per render pass.  Nothing in the blob is a pointer; every address is a GPU virtual address in the
 * context's address space (the user half; the kernel half is never named by the UMD).
 *
 * Encoding: fixed-width little-endian, natural alignment, every record size a multiple of 8, every
 * "mbz" field must be zero.  The structs below are the wire layout (static-asserted); both ends are
 * little-endian machines (x86-64 host tests, ARM64 Windows), so a plain copy is the encoding.
 * Validation never dereferences the blob through a typed pointer (it may be unaligned): it copies
 * fields out with agx_abi_copy().
 *
 * Version 2 (v1, which had no user block and could not be run, is gone).  Any change bumps AGX_SUBMIT_VERSION; the KMD rejects unknown versions.
 *   v2: every render record carries the 0x9d0-byte user block of its pass INLINE after the 152-byte record head (the kernel validates and
 *   uses its own copy, never memory the user process can still change), the colour target has a layout (compressed or linear), and
 *   every word of the user block is constrained, because the core turns most of them into register values and 3D-record words:
 *     - address words (agx_user_block.h, generated from agx3_user.xml): inside the user VA range here, zero only where a captured scene has zero (agx_user_seen.h),
 *       and the core additionally requires every non-zero one to name memory staged for the context (agx_gpu_submit_render);
 *     - words that only zero_* fields cover (zero in every captured scene): must be zero;
 *     - every other word (flags, sizes, counters, unknown words): one of the values some captured scene has in that word (agx_user_seen.h).
 *   The last rule is a BRING-UP RESTRICTION (AGX UNRESOLVED(user-block-unknown-words)): a value that no captured scene has is refused, not because it is known to be wrong
 *   but because nobody knows what the core's knobs and the firmware do with it. Not a safety proof either: the words that are addresses in 32-bit forms inside the pass
 *   memory (ESL programs, descriptors, the stream) are not validated at all.
 *   Size of the private data: 32 + 2664 = 2696 bytes for 1 pass, 32 + 8 * 2664 = 21344 bytes for 8 passes (AGX_SUBMIT_SIZE(n)).
 *   AGX UNRESOLVED(wddm-private-data-limit): whether DxgkDdiSubmitCommandVirtual accepts 21344 bytes of private data is not checked.
 *
 * Every field whose meaning is not settled is marked OPEN(<question>).
 */
#ifndef AGX_SUBMIT_ABI_H
#define AGX_SUBMIT_ABI_H

#include <stddef.h>
#include <stdint.h>
#include "agx_user_block.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_STATIC_ASSERT(c, m) typedef char agx_static_assert_##m[(c) ? 1 : -1]

#define AGX_SUBMIT_MAGIC      0x53584741u /* bytes 41 47 58 53 = "AGXS" */
#define AGX_SUBMIT_VERSION    2u
#define AGX_GPU_PAGE_SIZE     0x4000u     /* 16 KiB, the only GPU page size (knowledge hardware fact) */
#define AGX_VIDMM_PAGE        0x10000u    /* 64 KB: the page size of the VidMm segment (MemModel 1 design, MEMORY-MODEL.md 6.2): every mapping starts and ends on it */

/* The 64 KB page range VidMm maps for a GPU allocation [va, va + size): widened outward to whole pages.  The one rule of the generator's layout (agxumd_gen1.c next_va), the UMD's fixed
 * mappings (agxumd_kmt_*.c) and the validator (AGX_SUBMIT_E_OVERLAP): two allocations whose widened ranges intersect cannot both be mapped. */
static inline void agx_vidmm_range(uint64_t va, uint64_t size, uint64_t *base, uint64_t *end)
{
    *base = va & ~(uint64_t)(AGX_VIDMM_PAGE - 1);
    *end = (va + size + (AGX_VIDMM_PAGE - 1)) & ~(uint64_t)(AGX_VIDMM_PAGE - 1);
}

/* Hard ceilings of the format itself (the KMD may enforce lower ones through agx_submit_limits). */
#define AGX_SUBMIT_MAX_PASSES 8u          /* OPEN(how many TA+3D job pairs can the firmware queue hold per submit?) */
#define AGX_SUBMIT_NO_BARRIER 0xFFFFu
#define AGX_SUBMIT_MAX_DIM    16384u      /* OPEN(maximum render target dimension of the hardware) */

/* cmd_hdr.type */
#define AGX_CMD_RENDER        0u
#define AGX_CMD_COMPUTE       1u          /* one compute launch (agx_cmd_compute), submitted alone in a blob with agx_submit_hdr.flags = AGX_SUBMIT_FLAGS_COMPUTE (COMPUTE.md) */

/* The shader (USC) window base of the only GPU VA layout that is proven on hardware: the USC heap sits at exactly 2^40 (agxgen layout.py).
 * Shared by the UMD (context creation, every submission) and the host tests; the KMD takes it from the context. */
#define AGX_UMD_USC_EXEC_BASE 0x0000010000000000ull

/* The low window of the proven layout (VA 0 table, the pools below 32 MiB) is below the first root entry VidMm uses (MEMORY-MODEL.md section 4), so the UMD maps those allocations at va + AGX_LOW_VA_ALIAS_BASE and
 * the KMD's translation layer writes the same pages at va too (core/agx_m2.h).  Shared by the UMD and the KMD. */
#define AGX_LOW_VA_LIMIT      0x2000000ull        /* 32 MiB */
#define AGX_LOW_VA_ALIAS_BASE 0x3000000000ull
/* run5: the completion word. The KMD is asynchronous (SubmitCommand returns long before the GPU is done) and the runtime accepts neither an escape nor a fence signal from the UMD, so the UMD maps one 64 KB
 * buffer at this fixed VA (the last 64 KB of the 32 MiB shader / target window) and the KMD writes the number of requests of the process that have finished (u64 at offset 0) through its extent. */
#define AGX_COMPL_VA          ((1ull << 40) + 0xFFF0000ull)   /* the last 64 KB of the 256 MiB window (m2-020: 0x1FF0000 lay inside a 4096 x 4096 target)  */
/* D3D11-PATH D.15: since 097 every context has its own completion word buffer at a VA VidMm chooses (agx_ctx_priv.compl_va); AGX_COMPL_VA stays reserved (the generators keep targets off it) and is the
 * KMD's fallback for a context without compl_va. The UMD writes AGX_COMPL_COOKIE(va) at +AGX_COMPL_COOKIE_OFF before it creates the context; the KMD reads it back through the page it resolved and
 * writes the word (u64 at +0, the number of this context's requests that finished) only when the cookie matches, so a write can never land in a page the UMD does not read. */
#define AGX_COMPL_BYTES       0x10000ull
#define AGX_COMPL_COOKIE_OFF  8u
#define AGX_COMPL_COOKIE(va)  ((uint64_t)(va) ^ 0x4C504D4F43584741ull)   /* "AGXCOMPL" xor the buffer's GPU VA */

/* agx_target_desc.layout */
#define AGX_LAYOUT_LINEAR     0u          /* row-major, pitch_bytes per row (the default of an all-zero descriptor) */
#define AGX_LAYOUT_COMPRESSED 1u          /* lossless-compressed target: data plane + tag plane, judged through the framebuffer codec decode */

/* target format ids: the six 8-bit formats of the generator (R8G8B8A8 unorm / BGRA8 unorm / RGBA8 sRGB / RGBA8 snorm / R8 / RG8; render-target-size task).  Ids 2..6 are new,
 * 1 is unchanged, 0 = none.  The size rules of the target are the generator's (agx_gen1_rt_size); the ABI needs the bytes per pixel only. */
#define AGX_FMT_RGBA8_UNORM   1u
#define AGX_FMT_BGRA8_UNORM   2u
#define AGX_FMT_RGBA8_SRGB    3u
#define AGX_FMT_RGBA8_SNORM   4u
#define AGX_FMT_R8_UNORM      5u
#define AGX_FMT_RG8_UNORM     6u
/* formats beyond 8 bits (a development stream): ids 8..16, bytes per pixel as agx_fmt_bpp says.  7 stays the depth id. */
#define AGX_FMT_RGBA16_FLOAT  8u
#define AGX_FMT_RG16_FLOAT    9u
#define AGX_FMT_R16_FLOAT     10u
#define AGX_FMT_R32_FLOAT     11u
#define AGX_FMT_RGBA32_FLOAT  12u
#define AGX_FMT_RGB10A2_UNORM 13u
#define AGX_FMT_BGRA8_SRGB    14u
#define AGX_FMT_BGRX8_UNORM   15u
#define AGX_FMT_BYTES_PER_PIXEL_RGBA8 4u
/* the depth plane (agx-depth task): depth32_float, the one depth format the generator builds.  A DEPTH allocation id only: agx_fmt_bpp stays 0 for it (it is no colour target, the render
 * record's colour validator keeps refusing it); the allocation private data of a depth resource (compressed layout, fixed VA behind the colour target) carries it, the KMD checker accepts it */
#define AGX_FMT_D32_FLOAT     7u
/* bytes per pixel of an AGX_FMT_*, 0 for an id that is none of them */
static inline uint32_t agx_fmt_bpp(uint32_t f)
{
    return (f >= AGX_FMT_RGBA8_UNORM && f <= AGX_FMT_RGBA8_SNORM) ? 4u : f == AGX_FMT_R8_UNORM ? 1u : f == AGX_FMT_RG8_UNORM ? 2u :
           f == AGX_FMT_RGBA16_FLOAT ? 8u : f == AGX_FMT_RG16_FLOAT ? 4u : f == AGX_FMT_R16_FLOAT ? 2u : f == AGX_FMT_R32_FLOAT ? 4u : f == AGX_FMT_RGBA32_FLOAT ? 16u :
           (f == AGX_FMT_RGB10A2_UNORM || f == AGX_FMT_BGRA8_SRGB || f == AGX_FMT_BGRX8_UNORM) ? 4u : 0u;
}

/* agx_cmd_render.load_action */
#define AGX_LOAD_LOAD         0u          /* keep what is in the target */
#define AGX_LOAD_CLEAR        1u          /* clear to clear_rgba (done by the UMD-built background program) */

/* agx_submit_hdr.flags: AGX_SUBMIT_FLAGS_COMPUTE = the blob is ONE agx_cmd_compute record (pass_count 1, total AGX_SUBMIT_COMPUTE_SIZE), not render records; blobs never mix the two */
#define AGX_SUBMIT_FLAGS_COMPUTE 1u
/* PERF.md item 2: cache-maintenance hints of a compute blob (refused on a render blob). The KMD honours them only with its registry CacheScope bit 0 set; without it they change nothing.
 * CPU_CLEAN_EXCEPT_CS: since the previous submission of this process the CPU wrote none of its GPU memory except the record's CS buffer (rec.cs): the clean before the job covers rec.cs only.
 * NO_CPU_READ: the CPU reads nothing the GPU wrote before the next submission of this process: the invalidate after the job is skipped (the next one without the hint, or a render job, does it). */
#define AGX_SUBMIT_FLAGS_CPU_CLEAN_EXCEPT_CS 2u
#define AGX_SUBMIT_FLAGS_NO_CPU_READ 4u
#define AGX_SUBMIT_FLAGS_CACHE_HINTS (AGX_SUBMIT_FLAGS_CPU_CLEAN_EXCEPT_CS | AGX_SUBMIT_FLAGS_NO_CPU_READ)
/* INTEGRATION.md 029 (PERF.md item 3, render cache scope): a render blob carries an agx_cache_ranges table behind its pass records (refused on a compute blob). The KMD honours it only with its registry
 * CacheScope bit 1; without it the table changes nothing. clean[]: every range the CPU may have written since the previous submission of this process (the UMD's locks, agxumd_dirty.h): the clean
 * before the job covers these only. inval[]: what the GPU writes in this submission besides the colour targets of the records (depth / stencil, ...): the invalidate after the job covers the whole
 * mapped extents that hold them and the colour targets. */
#define AGX_SUBMIT_FLAGS_RANGES 8u
/* PERF.md section 7 (compute cache scope, UMD switch ComputeScope, default off): a compute blob (one record or a chain) may carry the same table behind its records. The KMD honours it with its registry
 * CacheScope bit 0 (the compute hints bit): clean[] = what the CPU may have written since the previous submission of this process (the UMD's locks); the clean before the job covers clean[] and the
 * CS buffers of the records. inval[] = what the GPU writes in this job and every job before it whose invalidate was skipped (NO_CPU_READ): the UAV allocations of the dispatches. The invalidate after
 * the job (unless NO_CPU_READ) covers inval[] only. A failed job gets the full phases. A KMD older than 040 refuses the flag on a compute blob (E_FLAGS). */
/* PERF.md section 6 (compute batching, UMD switch ComputeBatch, default off): a compute blob of pass_count n (2..AGX_CS_RING) agx_cmd_compute records, total AGX_SUBMIT_COMPUTE_SIZE_N(n). The control
 * stream of record 0's CS buffer launches the state blocks of all n records in order, a CDM barrier after each launch (agxumd_cs.h agx_cs_chain_stream): the KMD checks every record (CS buffer and data
 * extents mapped, no data extent over any CS buffer) and runs ONE job, the user words derived from record 0. The cache hints cover the whole chain (CPU_CLEAN_EXCEPT_CS = the n CS buffers). An older KMD
 * refuses the flag (E_FLAGS). */
#define AGX_SUBMIT_FLAGS_CHAIN 16u
/* PERF.md section 8 (render target invalidate deferred, UMD switch RenderDefer, default off): a render blob with a range table (only with AGX_SUBMIT_FLAGS_RANGES, refused on a compute blob). The UMD
 * asks the KMD to invalidate nothing after the job (neither the colour targets of the records nor inval[]): it keeps the target ranges pending and, before the CPU touches any of them (every CPU view
 * goes through agx_kmt_lock; a currently locked target makes the UMD not set the flag), sends the settle escape (AGX_ESCAPE_SETTLE), which runs the deferred invalidates. The KMD honours it with
 * registry CacheScope bit 2 and DisplayMode 0, and also runs the deferred invalidates itself before a paging operation, an allocation's destruction and the process's end. Without bit 2 the flag
 * changes nothing (the invalidate runs after the job). A KMD older than 045 refuses the flag (E_FLAGS). */
#define AGX_SUBMIT_FLAGS_INVAL_DEFER 32u
/* PERF.md section 8 (UMD switch CodeSame, default off): a render blob whose program memory (the USC heap, vertex and fragment ESL pools of generator v1) holds byte for byte what the previous
 * render submission of this process had at the same VAs, in the same allocations (kept views). The KMD skips the USC instruction-cache invalidate before the job (ICACHE.md: needed for code
 * rewritten in place) when its registry IcacheInv bit 2 is set (IcacheInv 6 = back-to-back + skip). Refused on a compute blob; a KMD older than 045 refuses it (E_FLAGS). */
#define AGX_SUBMIT_FLAGS_CODE_SAME 64u
/* CHAIN stage 1 (RE-ANSWER-PERFPIPE.md section 2, KMD registry ChainPasses, default 0): a render blob of 2..AGX_SUBMIT_MAX_PASSES passes that the UMD says are LIGHT (few draws, no growth expected): the KMD may prepare and kick
 * its passes one after the other without waiting for the previous one (one kick-ring entry per pass, ordered on the GPU side by the parent fields) and wait once for the last pass's 3D stamp. A fault, a timeout, a partial
 * render or a refused heap growth in any pass ends the blob in the latch (no rerun). A KMD without ChainPasses (or older than this bit: E_FLAGS) runs the passes one at a time as before. Refused on a compute blob. R10: the bit
 * is a KMD-side scheduling request; it adds no word the GPU sees and no field of any record. */
#define AGX_SUBMIT_FLAGS_CHAINOK 128u
#define AGX_SUBMIT_FLAGS_MASK (AGX_SUBMIT_FLAGS_COMPUTE | AGX_SUBMIT_FLAGS_CACHE_HINTS | AGX_SUBMIT_FLAGS_RANGES | AGX_SUBMIT_FLAGS_CHAIN | AGX_SUBMIT_FLAGS_INVAL_DEFER | AGX_SUBMIT_FLAGS_CODE_SAME | AGX_SUBMIT_FLAGS_CHAINOK)
/* PERF.md section 8: the settle escape (agx_kmt_escape, DxgkDdiEscape): in w[0] = AGX_ESCAPE_SETTLE, w[1] = 0; out w[2] = the deferred extents invalidated, w[3] = 1 (the KMD knows the escape).
 * An older KMD fails it (STATUS_NOT_IMPLEMENTED): the UMD then never sets AGX_SUBMIT_FLAGS_INVAL_DEFER. */
#define AGX_ESCAPE_SETTLE 0x49584741u      /* 'AGXI' */
#define AGX_SUBMIT_MAX_RANGES 48u                 /* clean + inval entries of one table */

#pragma pack(push, 8)

typedef struct agx_submit_hdr {            /* offset 0, 32 bytes */
    uint32_t magic;                        /* AGX_SUBMIT_MAGIC */
    uint16_t version;                      /* AGX_SUBMIT_VERSION */
    uint16_t hdr_size;                     /* sizeof(agx_submit_hdr) = 32 */
    uint32_t pass_count;                   /* number of agx_cmd_render records that follow, 1..max_passes */
    uint32_t total_size;                   /* header + all records; must equal PrivateDriverDataSize */
    uint64_t usc_exec_base;                /* the shader window base fixed at context creation; must match the context.
                                              OPEN(is the 4 GiB USC window base chosen by the UMD or by the KMD?) */
    uint32_t flags;                        /* AGX_SUBMIT_FLAGS_MASK */
    uint32_t mbz;
} agx_submit_hdr;

typedef struct agx_cmd_hdr {               /* 8 bytes, starts every record */
    uint16_t type;                         /* AGX_CMD_RENDER */
    uint16_t size;                         /* payload bytes after this header (v2: exactly AGX_RENDER_REC_BYTES - 8 = 2656: record head + user block).
                                              OPEN(accept shorter, zero-extended payloads like the Linux UAPI?) */
    uint16_t render_barrier;               /* index of an EARLIER render record of this submit that must finish
                                              before this one starts, or AGX_SUBMIT_NO_BARRIER */
    uint16_t compute_barrier;              /* same for compute records; v1: must be AGX_SUBMIT_NO_BARRIER */
} agx_cmd_hdr;

typedef struct agx_va_range {              /* 16 bytes: [va, va+size) in the context address space */
    uint64_t va;
    uint32_t size;                         /* bytes; 0 = range absent (allowed only where noted) */
    uint32_t mbz;
} agx_va_range;

typedef struct agx_target_desc {           /* 48 bytes: the colour target of one pass */
    uint64_t va;                           /* base of the target, 16 KiB aligned */
    uint64_t size_bytes;                   /* extent of the memory behind it, >= pitch_bytes * height */
    uint32_t width;                        /* pixels, 1..AGX_SUBMIT_MAX_DIM */
    uint32_t height;
    uint32_t pitch_bytes;                  /* >= width * bytes per pixel; OPEN(pitch alignment of the hardware, linear vs twiddled) */
    uint32_t format;                       /* AGX_FMT_* */
    uint32_t samples;                      /* v1: 1 */
    uint32_t layers;                       /* v1: 1 */
    uint32_t layout;                       /* v2: AGX_LAYOUT_*.  AGX UNRESOLVED(compressed-extent): the tag plane of a compressed target lies behind the data plane
                                              (64x64 rgba8: data 0x4000, tag at +0x4000 in every proven set); its extent is not part of size_bytes' lower bound here */
    uint32_t mbz;
} agx_target_desc;

typedef struct agx_cmd_render {            /* 152 bytes, the HEAD of a render record: the user block (AGX_USER_BLOCK_BYTES) follows it on the wire.
                                              One render pass = one TA job + one 3D job, built by the KMD */
    agx_cmd_hdr    hdr;
    agx_va_range   vdm_stream;             /* tiler (TA/VDM) control stream written by the UMD generator; 16 byte aligned, size > 0;
                                              its va must equal user word 0 (stream_va) */
    agx_va_range   state;                  /* state records the stream points to (vertex/fragment state, uniforms); size may be 0.
                                              OPEN(does the KMD need to know this extent, or only the stream?) */
    agx_va_range   shaders;                /* shader code records; must lie inside the USC window; size may be 0 */
    agx_target_desc color;
    uint32_t       bg_program_off;         /* v2: informational, the user block (background_args_va) is authoritative; a generator without a number writes 0.
                                              AGX UNRESOLVED(bg-eot-offsets) */
    uint32_t       eot_program_off;        /* v2: informational, same */
    uint32_t       clear_rgba[4];          /* IEEE-754 float bits; informational for load_action == CLEAR.
                                              OPEN(does firmware need it, e.g. in an ISP background-colour register, or is it only in bg_program?) */
    uint32_t       load_action;            /* AGX_LOAD_* */
    uint32_t       utile_w;                /* tile size the generator used, e.g. 32; OPEN(units, allowed set) */
    uint32_t       utile_h;
    uint32_t       flags;                  /* none in v1, must be zero */
    uint32_t       mbz[2];
} agx_cmd_render;

#pragma pack(pop)

/* ---- compute (COMPUTE.md): one CDM launch = one record.  The UMD builds a 64 KiB "CS buffer" in the process address space (agxumd_cs.h: CDM stream at +0, the 0x200 USC state block, pointer table, shader, the four
 * user-word slots at +0x2000, scratch at +0x3000); the KMD never reads inside it, it only names it: the job's control-stream register (user word 0) is cs.va, user word 0xb / 0xe..0x11 / 0x13 are the
 * slot / scratch addresses derived from cs.va exactly as the proven kernel jobs do (agx_chan.c cl_send), every other user word is the proven constant.  What the kernel reads and writes are the buffers whose
 * pointers are in the table: `data` lists their extents so the KMD can check they are mapped for the context (the GPU's own translation is the real isolation, as for render). */
#define AGX_CS_BYTES       0x10000u            /* the CS buffer, 64 KiB, 64 KiB aligned (VidMm page) */
#define AGX_CS_SLOTS_OFF   0x2000u
#define AGX_CS_SCRATCH_OFF 0x3000u
#define AGX_CS_MAX_DATA    8u
#define AGX_CS_MAX_LOCAL   1024u               /* threads per group (product) */
#define AGX_CS_VA_BASE     (AGX_UMD_USC_EXEC_BASE + 0x20000000ull)   /* first CS buffer: inside the bit-40 window the ESL address pairs need (agx_chan.h AGX_KSM_VAWIN comment) and outside the generators' pools */
#define AGX_CS_VA_STRIDE   0x20000ull          /* one buffer + one unmapped guard buffer */
#define AGX_CS_RING        8u

#pragma pack(push, 8)
/* RTVSUB: the kernel reads / writes a LOSSLESS-COMPRESSED image in place (GENMIPS): the KMD puts Apple's 0x104054b into compute user word 0x2f (register 0xd4a0) instead of 0x54b.  All four g6_genmips captures carry 0x104054b,
 * the uncompressed image kernel g6_cs_mipchain 0x4054b, the buffer kernels 0x54b.  A chain takes it from record 0 (one job).  Never set without AGX_GG_GENMIPS. */
#define AGX_CMD_COMPUTE_F_CMPR 1u

typedef struct agx_cmd_compute {           /* 192 bytes */
    agx_cmd_hdr    hdr;                    /* type AGX_CMD_COMPUTE, size 184, both barriers AGX_SUBMIT_NO_BARRIER (the blob holds one record) */
    agx_va_range   cs;                     /* the CS buffer: va 64 KiB aligned, size exactly AGX_CS_BYTES, inside the user window and the 4 GiB USC window (the shader is addressed from the window base) */
    uint32_t       groups[3];              /* thread groups of the dispatch, each 1..65535 */
    uint32_t       local[3];               /* threads per group (numthreads), each 1..0x7ff, product <= AGX_CS_MAX_LOCAL */
    uint32_t       tgmem_bytes;            /* threadgroup memory, 0..32768 (already inside the state block's SPECLM word; the KMD only range-checks it) */
    uint32_t       ndata;                  /* valid entries of data[], 0..AGX_CS_MAX_DATA */
    uint32_t       flags;                  /* AGX_CMD_COMPUTE_F_* (RTVSUB), else zero */
    uint32_t       mbz;
    agx_va_range   data[AGX_CS_MAX_DATA];  /* extents of the buffers the pointer table names (size > 0 for the first ndata, absent after) */
} agx_cmd_compute;
#pragma pack(pop)
AGX_STATIC_ASSERT(sizeof(agx_cmd_compute) == 192, cmd_compute_size);
#define AGX_SUBMIT_COMPUTE_SIZE (32u + 192u)
#define AGX_SUBMIT_COMPUTE_SIZE_N(n) (32u + 192u * (n))   /* AGX_SUBMIT_FLAGS_CHAIN */

AGX_STATIC_ASSERT(sizeof(agx_submit_hdr) == 32, submit_hdr_size);
AGX_STATIC_ASSERT(sizeof(agx_cmd_hdr) == 8, cmd_hdr_size);
AGX_STATIC_ASSERT(sizeof(agx_va_range) == 16, va_range_size);
AGX_STATIC_ASSERT(sizeof(agx_target_desc) == 48, target_desc_size);
AGX_STATIC_ASSERT(sizeof(agx_cmd_render) == 152, cmd_render_size);
AGX_STATIC_ASSERT(offsetof(agx_cmd_render, color) == 56, cmd_render_color_off);
AGX_STATIC_ASSERT(offsetof(agx_cmd_render, load_action) == 128, cmd_render_load_off);

/* INTEGRATION.md 029: the range table of AGX_SUBMIT_FLAGS_RANGES, 16 bytes + (nclean + ninval) agx_va_range (clean first), right behind the last pass record */
#pragma pack(push, 8)
typedef struct agx_cache_ranges {
    uint32_t nclean, ninval;               /* nclean + ninval <= AGX_SUBMIT_MAX_RANGES; every entry size > 0, inside the user window */
    uint64_t mbz;
} agx_cache_ranges;
#pragma pack(pop)
AGX_STATIC_ASSERT(sizeof(agx_cache_ranges) == 16, cache_ranges_size);
#define AGX_SUBMIT_RANGES_BYTES(n) (16u + (n) * 16u)

/* The wire record of one pass: agx_cmd_render, then the user block.  hdr.size = AGX_RENDER_REC_BYTES - sizeof(agx_cmd_hdr). */
#define AGX_RENDER_REC_BYTES   (152u + AGX_USER_BLOCK_BYTES)
#define AGX_SUBMIT_SIZE(n)     (32u + (n) * AGX_RENDER_REC_BYTES)
AGX_STATIC_ASSERT(AGX_RENDER_REC_BYTES == 2664u, render_rec_bytes);
AGX_STATIC_ASSERT(AGX_RENDER_REC_BYTES % 8u == 0u, render_rec_align);
AGX_STATIC_ASSERT(AGX_SUBMIT_SIZE(1) == 2696u, submit_size_1);
AGX_STATIC_ASSERT(AGX_SUBMIT_SIZE(8) == 21344u, submit_size_8);
/* the largest private data of a submission: eight passes and a full range table (INTEGRATION.md 029; DmaBufferPrivateDataSize of a context) */
#define AGX_SUBMIT_PRIV_MAX (AGX_SUBMIT_SIZE(AGX_SUBMIT_MAX_PASSES) + AGX_SUBMIT_RANGES_BYTES(AGX_SUBMIT_MAX_RANGES))

/* ------------------------------------------------------------------------------------------------ */
/* allocation and context private data (UMD -> KMD at CreateAllocation / CreateContext time)          */
/* ------------------------------------------------------------------------------------------------ */
#define AGX_ALLOC_MAGIC       0x41584741u /* "AGXA" */
#define AGX_CTX_MAGIC         0x43584741u /* "AGXC" */
#define AGX_PRIV_VERSION      1u          /* version of the allocation / context private data below (independent of AGX_SUBMIT_VERSION) */
#define AGX_ALLOC_KIND_BUFFER 1u          /* heap / buffer */
#define AGX_ALLOC_KIND_TARGET 2u          /* 2D texture (render target) */
#define AGX_ALLOC_FLAG_CPU_VISIBLE 1u     /* the UMD will lock it */
#define AGX_ALLOC_FLAG_READBACK    2u     /* D3D12 READBACK heap (CPU reads): informational, same segment */
#define AGX_ALLOC_FLAG_UPLOAD      4u     /* D3D12 UPLOAD heap: informational */
#define AGX_ALLOC_FLAG_FIXED_VA    8u     /* the UMD maps it at a fixed VA (pfnMapGpuVirtualAddressCb BaseAddress, see agx_alloc_priv.fixed_va) */
#define AGX_ALLOC_FLAG_GPU_ONLY    0x10u  /* the UMD never locks it: with the KMD's SharedGpuOnly switch on, DXGK_ALLOCATIONINFO CpuVisible is 0 (PRESENT-PATH "Swapchain back buffer": a shared CpuVisible
                                                 * allocation outside an aperture / ReservedSysMem segment is refused by VidMm, dxgmms2 line 0x33bb). Never together with CPU_VISIBLE. */
#define AGX_ALLOC_FLAG_PREFILL     0x20u  /* agx_alloc_priv.prefill holds the pre-fill of a compressed target (AGX_PREFILL_* below): the KMD writes it at the first residency, the UMD cannot (GPU_ONLY) */
#define AGX_ALLOC_FLAG_PRIMARY     0x40u  /* DISPLAY.md 2A: a scan-out surface (D3D12 heap flag PRIMARY, or a standard allocation dxgkrnl asked for): the KMD may copy it into the panel at a flip; a 2-D target only */
/* agx_alloc_priv.prefill: bits 0..23 data-plane bytes / 128, bits 24..47 tag-plane bytes / 128 (the tag plane starts right behind the data plane), bits 48..55 the tag byte, bits 56..63 zero.
 * The image is: data plane zero, tag plane the tag byte, everything behind it zero (the UMD's agx_front_prefill_target_ex for a lockable target). Both sizes are multiples of 128 below 2^31 (agx_fbc_layout). */
#define AGX_PREFILL_PACK(data_bytes, tag_bytes, tag) \
    ((((uint64_t)(data_bytes) >> 7) & 0xFFFFFFull) | ((((uint64_t)(tag_bytes) >> 7) & 0xFFFFFFull) << 24) | (((uint64_t)(tag) & 0xFFull) << 48))
#define AGX_PREFILL_DATA_BYTES(pf) (((uint64_t)(pf) & 0xFFFFFFull) << 7)
#define AGX_PREFILL_TAG_BYTES(pf)  ((((uint64_t)(pf) >> 24) & 0xFFFFFFull) << 7)
#define AGX_PREFILL_TAG(pf)        ((uint8_t)((uint64_t)(pf) >> 48))

#pragma pack(push, 8)
/* pPrivateDriverData of one D3D12DDI_ALLOCATION_INFO (DXGK_ALLOCATIONINFO.pPrivateDriverData in CreateAllocation).
 * LAYOUT RULE: size_bytes is the FIRST 8 bytes.  agxkmd m1b (AgxDdiCreateAllocation, wddm/agx_wddm.c) already reads a UINT64 size from offset 0 of any private block of >= 8 bytes;
 * the fields behind it are what the KMD should validate next (magic / version / kind) and log.  56 bytes. */
typedef struct agx_alloc_priv {
    uint64_t size_bytes;                   /* offset 0: requested size in bytes (>0); the KMD rounds up to 64 KB (the segment's page) and answers via DXGK_ALLOCATIONINFO.Size */
    uint32_t magic;                        /* AGX_ALLOC_MAGIC */
    uint16_t version;                      /* AGX_PRIV_VERSION */
    uint16_t kind;                         /* AGX_ALLOC_KIND_* */
    uint32_t flags;                        /* AGX_ALLOC_FLAG_* */
    uint32_t layout;                       /* AGX_LAYOUT_*: of the texture inside (compressed = data plane + tag plane); LINEAR for buffers */
    uint32_t width, height;                /* texture extent in pixels, 0 for a buffer */
    uint32_t pitch_bytes;                  /* linear layout: row pitch; compressed: 0 */
    uint32_t format;                       /* AGX_FMT_* (0 = none / buffer) */
    uint64_t fixed_va;                     /* AGX_ALLOC_FLAG_FIXED_VA: the GPU VA the memory is for (64 KB aligned; 0 is legal: the VA 0 window; below AGX_LOW_VA_LIMIT the UMD maps it at + AGX_LOW_VA_ALIAS_BASE), else 0 */
    uint64_t prefill;                      /* AGX_ALLOC_FLAG_PREFILL: AGX_PREFILL_PACK of the target, else 0 (was mbz: an old UMD sends 0) */
} agx_alloc_priv;

typedef struct agx_ctx_priv {              /* pPrivateDriverData of D3DDDICB_CREATECONTEXTVIRTUAL */
    uint32_t magic;                        /* AGX_CTX_MAGIC */
    uint16_t version;                      /* AGX_SUBMIT_VERSION */
    uint16_t node;                         /* 0 = the 3D node; OPEN(compute node later) */
    uint64_t usc_exec_base;                /* requested shader-window base; OPEN(chosen by KMD and returned? the private data is one-way) */
    uint64_t compl_va;                     /* D3D11-PATH D.15: the GPU VA of THIS context's completion word buffer (AGX_COMPL_BYTES, its own allocation at a VidMm-chosen VA, cookie at
                                            * +AGX_COMPL_COOKIE_OFF); the KMD counts and writes per context. 0 = the old process word at the fixed AGX_COMPL_VA (one per process; every device of a process
                                            * mapped its own buffer at that one VA, so VidMm's silent remap left all but the newest device reading a page nobody writes) */
} agx_ctx_priv;
#pragma pack(pop)

AGX_STATIC_ASSERT(offsetof(agx_alloc_priv, size_bytes) == 0, alloc_priv_size_first);
AGX_STATIC_ASSERT(sizeof(agx_alloc_priv) == 56, alloc_priv_size);
AGX_STATIC_ASSERT(sizeof(agx_ctx_priv) == 24, ctx_priv_size);

/* ------------------------------------------------------------------------------------------------ */
/* validation (shared by the KMD and the host tests)                                                  */
/* ------------------------------------------------------------------------------------------------ */

typedef enum agx_submit_status {
    AGX_SUBMIT_OK = 0,
    AGX_SUBMIT_E_NULL,         /* null blob or limits */
    AGX_SUBMIT_E_SIZE,         /* blob shorter than a header, larger than max_total_size, or not 8-aligned */
    AGX_SUBMIT_E_MAGIC,
    AGX_SUBMIT_E_VERSION,
    AGX_SUBMIT_E_HDR_SIZE,
    AGX_SUBMIT_E_FLAGS,        /* nonzero flags / mbz field */
    AGX_SUBMIT_E_PASS_COUNT,   /* zero or above max_passes */
    AGX_SUBMIT_E_TOTAL_SIZE,   /* total_size != blob length, or records do not add up to total_size */
    AGX_SUBMIT_E_USC_BASE,     /* usc_exec_base != the context's value */
    AGX_SUBMIT_E_CMD_TYPE,     /* unknown or unsupported record type */
    AGX_SUBMIT_E_CMD_SIZE,
    AGX_SUBMIT_E_BARRIER,      /* barrier index not an earlier record */
    AGX_SUBMIT_E_RANGE,        /* address range wraps, is outside [user_va_min, user_va_max) or inside the USC window rule */
    AGX_SUBMIT_E_ALIGN,
    AGX_SUBMIT_E_OVERLAP,      /* stream/state/shaders/target overlap inside one pass */
    AGX_SUBMIT_E_TARGET,       /* width/height/pitch/format/samples/layers/size invalid */
    AGX_SUBMIT_E_LOAD_ACTION,
    AGX_SUBMIT_E_SHADER_WINDOW,/* shaders range or program offset outside the 4 GiB USC window */
    AGX_SUBMIT_E_LAYOUT,       /* v2: target layout is neither compressed nor linear */
    AGX_SUBMIT_E_USER_ADDR,    /* v2: an address word of the user block is non-zero and outside [user_va_min, user_va_max) (the staged-memory check is the core's: agx_gpu_submit_render) */
    AGX_SUBMIT_E_USER_STREAM,  /* v2: user word 0 (stream_va) differs from vdm_stream.va */
    AGX_SUBMIT_E_USER_ZERO,    /* v2: a word that only zero_* fields cover (zero in every captured scene) is not zero */
    AGX_SUBMIT_E_USER_ADDR_ZERO,/* v2: an address word that is non-zero in every captured scene (agx_user_seen.h) is zero */
    AGX_SUBMIT_E_USER_VALUE,   /* v2: a word that is neither an address word nor must-be-zero holds a value no captured scene has (agx_user_seen.h) */
    AGX_SUBMIT_E_COMPUTE       /* a compute record: the CS buffer, dimensions, tgmem or a data extent is out of range / misaligned / overlaps the CS buffer (last: the older values stay what logs and tests name) */
} agx_submit_status;

/* What the KMD knows about the context the blob is submitted on. */
typedef struct agx_submit_limits {
    uint64_t user_va_min;      /* lowest legal GPU VA of the user half */
    uint64_t user_va_max;      /* one past the highest legal GPU VA of the user half */
    uint64_t usc_exec_base;    /* the context's shader window base (4 GiB aligned, window = [base, base + 4 GiB)) */
    uint32_t max_passes;       /* <= AGX_SUBMIT_MAX_PASSES */
    uint32_t max_total_size;   /* upper bound for the blob */
    uint32_t flags;            /* AGX_SUBMIT_LIM_*; 0 in every positional initializer that names only the fields above */
} agx_submit_limits;
/* P9HANG round 13: the KMD's file render job (RenderJob 1, an administrator's file under RenderBase) replays macOS user blocks verbatim; their identifiers (pass id +0x810 ...) are on no
 * captured-values list, and record 1's stream starts at 0x180a4 (4-aligned). This flag skips only that list (F2 of review 2) and takes a 4-aligned VDM stream; address, zero-word, size and every
 * other range check stay. Never set on the DDI submit path. */
#define AGX_SUBMIT_LIM_REPLAY 1u

/* Pure function of (blob, len, limits): no allocation, no global state, no libc, no large stack object (the user block is read in place, 8 bytes at a time). */
agx_submit_status agx_submit_validate(const void *blob, size_t len, const agx_submit_limits *lim);
/* the same, plus the rule of a VidMm-mapped context: the render target may not share a mapped 64 KB page (agx_vidmm_range) with the stream / state / shader ranges -> AGX_SUBMIT_E_OVERLAP */
agx_submit_status agx_submit_validate_mapped(const void *blob, size_t len, const agx_submit_limits *lim);
const char *agx_submit_status_str(agx_submit_status st);

/* Little-endian field copy helper (no libc), usable on unaligned input. */
static inline void agx_abi_copy(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--)
        *d++ = *s++;
}

/* ------------------------------------------------------------------------------------------------ */
/* low-level builder: appends already-resolved records (the IR -> record step lives in agxumd_cmd.c)  */
/* ------------------------------------------------------------------------------------------------ */
typedef struct agx_submit_builder {
    uint8_t *buf;
    size_t cap;
    size_t used;
    uint32_t pass_count;
    int err;                   /* sticky: nonzero after any failure */
} agx_submit_builder;

int agx_submit_begin(agx_submit_builder *b, void *buf, size_t cap, uint64_t usc_exec_base);
/* Appends a copy of *r with hdr.type/size filled in, then the AGX_USER_BLOCK_BYTES bytes at user. Returns 0 or -1 (buffer full, too many passes, null). */
int agx_submit_add_render(agx_submit_builder *b, const agx_cmd_render *r, const void *user);
/* Fills the header counts and returns the blob size in *out_size. */
int agx_submit_finish(agx_submit_builder *b, size_t *out_size);
/* A complete compute blob (header + one record, hdr fields filled in) into buf (cap >= AGX_SUBMIT_COMPUTE_SIZE); 0, or -1. */
int agx_submit_build_compute(void *buf, size_t cap, uint64_t usc_exec_base, const agx_cmd_compute *c, size_t *out_size);
/* PERF.md section 6: a chain blob (AGX_SUBMIT_FLAGS_COMPUTE | AGX_SUBMIT_FLAGS_CHAIN) of n records (2..AGX_CS_RING) into buf (cap >= AGX_SUBMIT_COMPUTE_SIZE_N(n)); 0, or -1 */
int agx_submit_build_compute_chain(void *buf, size_t cap, uint64_t usc_exec_base, const agx_cmd_compute *c, uint32_t n, size_t *out_size);
/* PERF.md item 2: ORs AGX_SUBMIT_FLAGS_CACHE_HINTS bits into the header of a built compute blob. 0, or -1 (not a compute blob, or other bits) */
int agx_submit_set_cache_hints(void *buf, size_t len, uint32_t hints);
/* INTEGRATION.md 029: appends a range table to a finished render blob (PERF.md section 7: or compute blob) of len bytes in buf (cap bytes): sets AGX_SUBMIT_FLAGS_RANGES and total_size. 0 and *out_len,
 * or -1 (not a finished blob, already has a table, too many ranges, does not fit) */
int agx_submit_add_ranges(void *buf, size_t cap, size_t len, const agx_va_range *clean, uint32_t nclean, const agx_va_range *inval, uint32_t ninval, size_t *out_len);
/* PERF.md section 8: ORs AGX_SUBMIT_FLAGS_INVAL_DEFER / AGX_SUBMIT_FLAGS_CODE_SAME into a built render blob (INVAL_DEFER: after agx_submit_add_ranges). 0, or -1 (a compute blob, other bits, no table) */
int agx_submit_set_render_flags(void *buf, size_t len, uint32_t flags);
/* the range table of a VALIDATED render or compute blob: 1 and the pointers into blob, or 0 when it has none */
int agx_submit_get_ranges(const void *blob, size_t len, agx_cache_ranges *tab, const unsigned char **entries);

/* LAYERED4 (R10): the layer count of a pass.  `knob` = the render layer knob (derive_knobs took it from the user block word +0x898 for 1 < ly <= 2048), `user_word` = that word's low 32 bits.  Accepted: one layer, or 4 / 8
 * layers equal to the user block's word (g8_layer_vs_rgba8 / r2_f_layered: 4; g8_layer_vs_rgba32f / g9_layer_vs_level1: 8); anything else is refused by agx_gpu_submit_render */
static inline int agx_submit_layers_ok(uint32_t knob, uint32_t user_word) { return knob == 1u || ((knob == 4u || knob == 8u) && user_word == knob); }

#ifdef __cplusplus
}
#endif
#endif /* AGX_SUBMIT_ABI_H */
