/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* `monitor pmp-m5b` (PMP_M5B=1, non-RELEASE builds), plan 2026-11-15-pmp-m5b.md, stage M5B of the PMP start design
 * the one-attempt hold-state start of the iBoot-preloaded
 * T6050 PMP. This header is the pure policy half: it pins the M5A-validated live layout (the hardware answer of the
 * pmp-m5a run), derives the write set from the patch span (at most the two 32-bit payloads DIDB=0x0000000c and
 * DIVD=0x00000001, each stored only when its current LE value differs, every other tag untouched), and holds the
 * one-attempt latch. No IO here: the firmware binding in dbg_mon.c supplies guarded reads, the at most two stores,
 * the no-write dart_adopt_adt, and rtkit_boot_bounded as the sole RUN writer. */

#ifndef DBG_PMP_M5B_H
#define DBG_PMP_M5B_H

#include "types.h"

#include "dbg/dbg_pmp_m5a.h"

/* The M5A-validated live image (the hardware-queue notes (not published) M5A RESULT + hw/runs/pmp-m5a/probe-1.txt, 2026-11-15): head
 * prefix a5 00 00 14, valid span at off 0x79670 size 0x311 holding exactly DBG_PMP_M5B_NTAGS tags in the fixed
 * key/payload-size/value sequence of pmp_m5b_m5a_tags below. GKTS (tag 0) and ECAP (tag 37) carry per-boot values
 * (the KC run pmp-m5a-ro2 changed only those two payloads and the whole-image CRC), so their payloads are not
 * pinned; the whole-image CRC32 (raw M5A 0x34e5990e, KC 0x2627734a) is a per-boot diagnostic print, never a gate.
 * A changed or malformed layout is refused, never guessed. */
#define DBG_PMP_M5B_SPAN_OFF 0x79670u
#define DBG_PMP_M5B_SPAN_SIZE 0x311u
#define DBG_PMP_M5B_HEAD0 0xa5u
#define DBG_PMP_M5B_HEAD1 0x00u
#define DBG_PMP_M5B_HEAD2 0x00u
#define DBG_PMP_M5B_HEAD3 0x14u
#define DBG_PMP_M5B_HEAD_BYTES 4u

/* The structural pin: the tag count and the two per-boot tags excluded from the payload compare. */
#define DBG_PMP_M5B_NTAGS 58u
#define DBG_PMP_M5B_GKTS_IDX 0u
#define DBG_PMP_M5B_ECAP_IDX 37u

/* One M5A-validated span tag: the 4-byte key, the LE payload size and the LE payload bytes (only the first `size`
 * are significant) in MEMORY order, the order the M5A probe prints them in (`payload=0x01000000` is 01 00 00 00).
 * The payload of the two excluded indices is carried as zeros and never compared. */
struct pmp_m5b_m5a_tag {
    char key[4];
    u8 size;
    u8 payload[8];
};

/* The M5A-validated tag table (hw/runs/pmp-m5a/probe-1.txt, identical in the KC run except the two excluded
 * payloads). The walk of a valid span visits these in order, filling the span exactly. */
extern const struct pmp_m5b_m5a_tag pmp_m5b_m5a_tags[DBG_PMP_M5B_NTAGS];

/* The only two bootargs values M5B may change (plan Global Constraints), stored LE only when different. */
#define DBG_PMP_M5B_DIDB_VALUE 0x0000000cu
#define DBG_PMP_M5B_DIVD_VALUE 0x00000001u

/* The dart-pmp0 register witnesses of the M5A run (t8110 fields); the adoption precheck requires all four words
 * to equal these exact values, not merely a compatible configuration. */
#define DBG_PMP_M5B_DART_TCR 0x00000001u
#define DBG_PMP_M5B_DART_TTBR 0x10bffaddU
#define DBG_PMP_M5B_DART_PROTECT 0x000000e7u
#define DBG_PMP_M5B_DART_STREAMS 0x00000003u

/* The write set the firmware binding may execute: span-relative payload offsets of the two tags, their current LE
 * values, one flag per store, and the parsed tag count. bad_tag is diagnostic only (the first tag index that
 * failed the structural compare, ~0u when not set). Nothing else is carried out of the parse: no other tag can
 * be written by construction. */
struct pmp_m5b_plan {
    u32 didb_off;  /* span-relative offset of the DIDB payload */
    u32 divd_off;
    u32 didb_cur;
    u32 divd_cur;
    u8 didb_store; /* 1 when didb_cur != 0x0000000c */
    u8 divd_store;
    u32 ntags;
    u32 bad_tag;   /* diagnostic: the tag index a refusal stopped at, ~0u when unset */
    u32 bad_off;   /* diagnostic: span-relative offset of that tag's header, ~0u when unset */
};

/* One attempt per image: the binding's static latch. pmp_m5b_attempt_begin returns true exactly once per state. */
struct pmp_m5b_attempt {
    u8 attempted;
};

bool pmp_m5b_attempt_begin(struct pmp_m5b_attempt *st);

/* 0 when the layout is the M5A-validated one; 1 span off, 2 span size, 3 head otherwise. The whole-image CRC is
 * deliberately not an argument: it changed per boot with only the two excluded tags, so the binding prints it as
 * a diagnostic and never gates on it. */
int pmp_m5b_layout_check(u32 span_off, u32 span_size, const u8 *head, u32 head_len);

/* The structural compare of one walked tag against pmp_m5b_m5a_tags (shared with the M5C1 walk). */
bool pmp_m5b_span_tag_is_m5a(u32 idx, const u8 *tag, u32 size);

/* Walk the span tags with the M5A grammar (every tag key[4]+size[4]+payload, printable keys, truncation and
 * overflow refused, bounded by the span size) and additionally require exactly DBG_PMP_M5B_NTAGS tags whose keys,
 * payload sizes and order equal pmp_m5b_m5a_tags, with every payload byte equal to the table except the two
 * excluded per-boot tags; any key/size/order/count/value difference is a refusal (plan.bad_tag names the index).
 * The write set is resolved as before. 0 on success; 1 trunc, 2 overflow, 3 key, 4 a missing or duplicated
 * DIDB/DIVD, 5 a patch target whose payload is not exactly 4 bytes, 6 a structural mismatch. */
int pmp_m5b_span_parse(const u8 *span, u32 span_size, struct pmp_m5b_plan *plan);

/* The refusal diagnosis, two lines: `<pfx>: observed tag[i] off=0x.. key=KKKK (hex) size=n payload=0x<memory-order
 * bytes>` from the span at the refused position (bounded by the span, at most 8 payload bytes), and `<pfx>:
 * expect   tag[i] key=.. size=.. payload=..` from pmp_m5b_m5a_tags (or that no such tag exists). idx/off are
 * plan.bad_tag/plan.bad_off. Writes at most cap bytes with a NUL; returns the length. */
size_t pmp_m5b_tag_diag_format(const char *pfx, u32 idx, u32 off, const u8 *span, u32 span_size, char *buf,
                               size_t cap);

/* The no-write DART adoption precheck: the four dart-pmp0 words must equal the M5A-observed values exactly. */
bool pmp_m5b_dart_matches(u32 tcr, u32 ttbr, u32 protect, u32 enable_streams);

/* The patch report, one `pmp-m5b: patch DIDB pa=0x<pa> cur=0x<v> -> 0x<t> store|ok (no store)` line per target and a
 * `pmp-m5b: <n> tags, <s> store[s]` summary. Writes at most cap bytes with a NUL; a cut text still ends in a
 * newline. Returns the length. */
size_t pmp_m5b_plan_format(const struct pmp_m5b_plan *plan, char *buf, size_t cap);

#endif
