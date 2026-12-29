/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Replay containers read from the carrier stick at run time (`agxfw render 11 <id>`), pure part: the id -> file name table, the paths, CRC-32, the
 * sidecar parse and the container check. No I/O here; the reads are the two hooks agx_rplfile_size / agx_rplfile_read (strong in agx_fwboot_hw.c: the
 * stick's FAT32 volume of the OpenBoot USB host stack; host tests define their own). Layout on the stick (volume PIXEL), written by
 * openboot-windows-drivers/tools/agx3asm/agxreplay-stage.sh + `file-carrier send --verify`:
 *     /agxreplay/<name>.rpl   the container (openboot-windows-drivers/tools/agxcap/gen_replay.py output, magic AGXRPL01)
 *     /agxreplay/<name>.crc   8 hex digits, the CRC-32 (zlib) of the .rpl, then anything (a newline, the file name) */
#ifndef AGX_RPLFILE_H
#define AGX_RPLFILE_H

#include <stddef.h>
#include <stdint.h>

#define AGX_RPLF_DIR "/agxreplay/"
#define AGX_EXP_MAX 0x50000u /* the expected-target buffer: AGXEXP01 (one 0x8000 target) or AGXEXP02 (gate 12: up to AGX_EXP2_MAXT targets, a 256x256 rgba8 target is 0x44000) */
#define AGX_RPLF_MAX 0x100000u /* the load buffer in the EL2 pool: one MiB (the largest container, r2_t0_heap, is 585728 bytes) */

unsigned agx_rplf_count(void);
const char *agx_rplf_name(unsigned id); /* id 1.. ; NULL for 0 or out of range */
/* "/agxreplay/<name><ext>" (ext ".rpl" or ".crc"); 0, or -1 for a bad id or a too small buffer */
int agx_rplf_path_name(const char *name, const char *ext, char *out, size_t cap); /* "/agxreplay/<name><ext>" */
int agx_rplf_path(unsigned id, const char *ext, char *out, size_t cap);
uint32_t agx_rplf_crc32(uint32_t crc, const void *p, size_t n); /* zlib crc32: start with 0, chain the result */
/* first 8 hex digits of the sidecar text; 0 on success, -1 when it does not start with 8 hex digits */
int agx_rplf_parse_crc(const char *txt, size_t n, uint32_t *crc);
/* 0 = good; else a short reason: "no-magic/size/bounds" (agx_rpl_open refused), "crc" (the sidecar value differs from the data's) */
const char *agx_rplf_check(const void *buf, size_t len, uint32_t want_crc, uint32_t *got_crc);

/* Triangle sets (`agxfw render 11 <id>`, ids above the single containers): the scene piece + the shared heap pieces merged into one replay (agx_rpl_append), and the
 * expected render target of the capture. Files: /agxreplay/<piece>.rpl + .crc each, /agxreplay/<exp>.exp (AGXEXP01, its own CRC-32 inside):
 *   AGXEXP01 header (0x40): u32 version 1 @8, flags @0xc, w @0x10, h @0x14, rt_len @0x18 (0x8000), storage bytes @0x1c (w*h*4), tag_off @0x20, tag_len @0x24 (storage/128),
 *   data_off @0x28 (0x40), total_len @0x2c, crc32 of the rt_len data bytes @0x30, tag-03 groups expected @0x34; then rt_len bytes: the render target after the macOS pass. */
#define AGX_RPLF_SET_PIECES 3
struct agx_rplf_set {
    const char *name;
    const char *piece[AGX_RPLF_SET_PIECES]; /* first = scene (user block), others merged in; NULL ends */
    const char *exp;
};
/* Two id segments: ids 6 .. agx_rplf_count() + agx_rplf_set_count() (6..399, dense) and ids AGX_RPLF_ID2 .. AGX_RPLF_ID2 + agx_rplf_set2_count() - 1 (400..402, the big clear
 * targets); no id lies between them; ids 403..499 are not sets (NULL), the third segment below starts at 500. */
#define AGX_RPLF_ID2 400u
const struct agx_rplf_set *agx_rplf_set(unsigned id);
unsigned agx_rplf_set_count(void);  /* sets of the first segment (ids 6..): the last id is agx_rplf_count() + agx_rplf_set_count() */
unsigned agx_rplf_set2_count(void); /* sets of the second segment (ids AGX_RPLF_ID2 ..) */
/* The third segment: ids AGX_RPLF_ID3 .. AGX_RPLF_ID3 + agx_rplf_set3_count() - 1 (500..511: ub_tri0..ub_tri7, ub_v2_0..ub_v2_3), the bridge containers of `agxfw render 20` (agx_rplf_abi). Ids from
 * 403 to 499 and above the last are not sets. `render 11` / `render 17` take these ids like any other. */
#define AGX_RPLF_ID3 500u
unsigned agx_rplf_set3_count(void);
/* Bridge container (AGXRPL01 extended; the plain loader ignores flags, +0x2c.. and trailing bytes, so the same file runs as a plain replay): header flags (u32 @0xc) bit 0 =
 * "submission", u32 @0x2c abi_off, u32 @0x30 abi_len: the unmodified ABI v2 blob (shared/agx/agx_submit_abi.h) after the segment bodies. 0 and *off / *alen set when the flag is
 * set and the blob lies inside the file (abi_off >= 0x40, abi_len 8..0x10000 and a multiple of 8); -1 otherwise (no flag, or bad bounds). */
#define AGX_RPLF_FLAG_SUBMIT 1u
int agx_rplf_abi(const void *buf, size_t len, uint32_t *off, uint32_t *alen);
int agx_rplf_exp_path(const struct agx_rplf_set *s, char *out, size_t cap);

struct agx_exp {
    uint32_t w, h, rt_len, sto, tag_off, tag_len, ntag3;
    const uint8_t *rt;
};
struct agx_exp_res {
    uint32_t sto_words, sto_eq, sto_pre, sto_other;     /* storage words: equal to the expected, still the pre-run sentinel, other */
    uint32_t tag_bytes, tag_eq, tag_pre, tag_other;     /* tag plane bytes: equal, still 0x7f (macOS pre-pass), other */
    uint32_t tag3_got, tag3_exp;                        /* 0x03 (solid) groups in the target and in the expectation */
    uint32_t tail_words, tail_bad;                      /* the part of the segment behind the tag plane: words, differing */
    unsigned nrng;                                      /* differing ranges found (max AGX_EXP_RNG listed) */
    uint32_t rng[6][2];                                 /* {offset, length} in bytes, adjacent diffs (gap <= 16 bytes) merged */
    uint32_t first_got[4], first_exp[4];                /* first words of the first range */
    uint32_t pass;                                      /* 1 = every byte equals the expectation */
};
#define AGX_EXP_RNG 6
int agx_exp_open(struct agx_exp *e, const void *buf, size_t len); /* 0, or -1 (magic, version, bounds, crc) */
/* compare the replayed render target segment (rt, rt_len bytes) with the expectation; sentinel = the RT_SENTINEL knob (pre-run storage word) */
void agx_exp_check(const struct agx_exp *e, const uint8_t *rt, uint32_t rt_len, uint32_t sentinel, struct agx_exp_res *r);

/* Gate 12 sets (openboot-windows-drivers/tools/agxtri/mkset12.py, gate12-prep-report.md): one full container + AGXEXP02, every render target of the pass with a CPU mapping:
 *   header (0x40): "AGXEXP02", u32 version 2 @8, u32 target count n @0xc (1..AGX_EXP2_MAXT), u32 total_len @0x10, u32 crc32 of bytes 0x40..total_len @0x14, rest 0;
 *   n descriptors of 0x80 bytes from 0x40: u64 captured GPU VA @0 (the target's segment in the replay, by its captured VA), u32 len @8, u32 data_off @0xc
 *   (the post-pass bytes), u32 w @0x10, h @0x14, MTLPixelFormat @0x18, samples @0x1c, u32 nrun @0x20 (0..AGX_EXP2_RUNS), runs from @0x28: {u32 off, u32 len,
 *   u32 byte} x 4 (the macOS pre-pass contents: zero except these runs, i.e. the driver's tag-plane prefill), char name[16] @0x58;
 *   u32 flags @0x24: bit 0 = the pre-pass image is a full copy of len bytes at u32 pre_off @0x68 (a target whose pre-pass contents are no runs over zero:
 *   load action Load / DontCare on a prefilled texture, the untouched levels of a mip / array / cube / 3-D target; nrun is then 0), bit 1 = an extra verdict
 *   buffer that is no render target of the pass (the occlusion visibility buffer: w, h, fmt 0); batch 3, mkset14.py;
 *   then the post-pass images (the d001 dump of each target, len bytes, 16-aligned) and the full pre-pass images. The runs are the tag planes for the verdict's split. */
#define AGX_EXP2_F_PREIMG 1u
#define AGX_EXP2_F_EXTRA 2u
#define AGX_EXP2_MAXT 8
/* header flags (u32 @0x18, 0 in every file written before; the header is outside the crc): bit 0 = "pixels only": the .exp bytes are an encoding of the reference
 * image (our codec's solid / raw records, not the GPU's compressed ones), so a byte difference at an edge subtile is no failure; `render 12` prints the byte lines as
 * information and the PASS / FAIL of the set is the pixel verdict (<name>.rgba + <name>.mask against the decoded target 0). openboot-windows-drivers/tools/agxtri/exp_flags.py sets it. */
#define AGX_EXP2_H_PIXELS 1u
#define AGX_EXP2_RUNS 4
struct agx_exp2_tgt {
    uint64_t gpu;
    uint32_t len, w, h, fmt, samples, nrun;
    uint32_t run[AGX_EXP2_RUNS][3]; /* off, len, byte */
    char name[16];
    const uint8_t *post; /* NULL for an AGXEXP03 target (checksums only) */
    const uint8_t *pre; /* AGX_EXP2_F_PREIMG: the full pre-pass image (len bytes), else NULL */
    /* AGXEXP03 only (post == NULL): */
    uint32_t chunk_log2, nchunk, tag_len, tag_pos; /* chunk = 1 << chunk_log2 bytes of the target; tag plane copy: tag_len bytes at tag_pos of the target (0 = none) */
    const uint8_t *crc;  /* nchunk little-endian u32: crc32 of the post-pass chunk, dead words of the data plane read as zero */
    const uint8_t *tags; /* the expected tag plane (tag_len bytes) */
};
struct agx_exp2 {
    unsigned n;
    _Bool crc;      /* AGXEXP03 (agx_exp3_open) */
    uint32_t flags; /* header u32 @0x18: AGX_EXP2_H_PIXELS */
    struct agx_exp2_tgt t[AGX_EXP2_MAXT];
};
int agx_exp2_open(struct agx_exp2 *e, const void *buf, size_t len); /* 0, or -1 (magic, version, count, bounds, runs, crc) */
uint8_t agx_exp2_pre(const struct agx_exp2_tgt *t, uint32_t off);  /* the macOS pre-pass byte at off */
void agx_exp2_prefill(const struct agx_exp2_tgt *t, uint8_t *dst); /* write the pre-pass image (len bytes) */
struct agx_exp2_res {
    uint32_t data_words, data_eq, data_pre, data_other; /* words outside the runs: equal to the expected, still the pre-pass word, other */
    uint32_t data_dead; /* of data_words: words past the end of their 16x16 tile's records (the expected tag plane gives each tile's record sizes) that differ from the
                         * expected word: bytes no decoder reads (left over by an earlier store, e.g. macOS's partial-render passes); counted, not a failure */
    uint32_t tag_bytes, tag_eq, tag_pre, tag_other;     /* bytes inside the runs (tag planes) */
    unsigned nrng;                                      /* differing ranges (adjacent differences, gap <= 16 bytes, merged) */
    uint32_t rng0[2];                                   /* the first range {offset, length} */
    uint32_t first_got[4], first_exp[4];                /* the first words of the first range */
    uint32_t pass;                                      /* 1 = every byte equals the expectation */
};
/* compare one replayed target (got, got_len bytes) with its expectation. A compressed colour target (MTLPixelFormat of 1, 2, 4 or 8 bytes per pixel, one sample) whose
 * tag plane is one of the runs (at the data-plane size of the layout): data words past the end of their tile's records per the EXPECTED tags are dead (data_dead) */
void agx_exp2_check(const struct agx_exp2_tgt *t, const uint8_t *got, uint32_t got_len, struct agx_exp2_res *r);
/* the dead-word rule alone: 1 = byte offset off of the data plane lies past the records of its tile, 0 = live, -1 = the rule does not apply to this target */
int agx_exp2_dead(const struct agx_exp2_tgt *t, uint32_t off);

/* AGXEXP03: the expectation of a target too big for a verbatim copy (AGX_EXP_MAX is 0x50000 bytes; a 3840x2160 RGBA8 target is 33 MiB). Same header as AGXEXP02
 * ("AGXEXP03", version 3 @8, n @0xc, total_len @0x10, crc32 of bytes 0x40..end @0x14, flags @0x18 = 0), same 0x80-byte descriptors for the fields of AGXEXP02 (gpu @0, len @8,
 * w @0x10, h @0x14, fmt @0x18, samples @0x1c, nrun @0x20, runs @0x28, name @0x58), but the post-pass image is not in the file:
 *   u32 @0xc   tags_off   the expected tag plane of a compressed colour target, tag_len bytes at tags_off of the file (@0x74), 0 when the target has none
 *   u32 @0x24  flags      0 (a full pre-pass image or an extra buffer is not carried: the pre-pass is the runs over zero)
 *   u32 @0x68  chunk_log2 12..24: the target is cut into chunks of 1 << chunk_log2 bytes (the last one may be shorter)
 *   u32 @0x6c  nchunk     ceil(len / chunk)
 *   u32 @0x70  crc_off    nchunk little-endian u32 at crc_off of the file: crc32 (zlib) of the post-pass chunk with every DEAD word of the data plane read as zero
 *   u32 @0x74  tag_len    = the layout's tag plane size (agx_exp2_layout rules), 0 = no dead-word rule (any other target: the chunk is hashed as it is)
 *   u32 @0x78  tag_pos    offset of the tag plane inside the target (= the data plane size; also the start of one pre-pass run)
 * Dead words are those of agx_exp2_dead (past the end of their 16x16 tile's records per the EXPECTED tag plane); the tag plane is carried so the monitor finds the same
 * words in the replayed target. Verdict: every chunk crc equal. Bytes of the target are compared exactly everywhere else (tag plane included), so a pass is as strong as
 * AGXEXP02's except for the 2^-32 chance of a CRC collision per chunk. The pure functions are host-tested (test_fwboot.c exp3_*). */
#define AGX_EXP3_MAX 0x400000u  /* the file: descriptors + tag planes + crc tables (a 3840x2160 RGBA8 file is 0x80000 + 0x880 + 0x240 bytes) */
#define AGX_EXP3_RNG 6
int agx_exp3_open(struct agx_exp2 *e, const void *buf, size_t len); /* 0, or -1: magic, version, count, bounds, runs, chunking, tag plane vs the layout, crc */
struct agx_exp3_res {
    uint32_t chunks, eq, pre, other;     /* chunks equal to the expectation / still the macOS pre-pass image / other */
    uint32_t tag_bytes, tag_eq, tag_pre, tag_other; /* tag plane bytes (when the target carries one) against the expected plane */
    uint32_t dead_words;                 /* data-plane words skipped as dead (all of them, equal or not) */
    unsigned nrng;                       /* ranges of differing chunks (adjacent chunks merged), counted in full; rng[] keeps the first AGX_EXP3_RNG */
    uint32_t rng[AGX_EXP3_RNG][2];       /* {offset, length} in bytes */
    uint32_t first_got[4];               /* the first words of the first differing chunk of the replayed target */
    int tile_x, tile_y;                  /* the 16x16 tile (in tiles) holding the first differing data-plane byte; -1 when it is outside the data plane or the layout does not apply */
    uint32_t pass;                       /* 1 = every chunk equals the expectation and the target is complete */
};
void agx_exp3_check(const struct agx_exp2_tgt *t, const uint8_t *got, uint32_t got_len, struct agx_exp3_res *r);
/* crc32 of target bytes [a, b) with dead words zero: the value the file carries per chunk (also the builder's reference; tests); *dead += dead words skipped */
uint32_t agx_exp3_crc(const struct agx_exp2_tgt *t, const uint8_t *data, uint32_t a, uint32_t b, uint32_t *dead);

/* Which target of a set a reference picture belongs to (the pixel verdict of a pixels-only set; a parallel work stream-fixes defect 2: it used to be target 0 always, which is the DEPTH
 * buffer in the generated depth sets). A colour target is one whose format is not a depth / stencil MTLPixelFormat (250..262) and whose name field is "color0", else any
 * "colorN", else an unnamed one; candidates in that preference order. ref_bytes != 0: the size of the .rgba file (0x20 + w*h*4): the first candidate of the order whose
 * size agrees wins, none agrees -> the first candidate (the loader then refuses the size with its own line). Returns the target index or -1 (no colour target). */
int agx_exp2_pick_colour(const struct agx_exp2 *e, uint64_t ref_bytes);
/* the depth plane the .depth.bin belongs to: the first target of format 252 (depth32float), or -1 (none; D16 / depth-stencil formats have no depth reference path) */
int agx_exp2_pick_depth(const struct agx_exp2 *e);
int agx_exp2_fmt_is_depth(uint32_t fmt); /* 1 for the depth / stencil MTLPixelFormats 250..262 */

/* Hooks. size: 0 and *size set for a regular file, -1 no such file, -2 no stick volume. read: bytes read or -1. */
int agx_rplfile_size(const char *path, uint64_t *size);
int agx_rplfile_read(const char *path, uint64_t off, void *dst, uint32_t n);

#endif
