/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* `monitor pmp-m5c` (PMP_M5C=1, non-RELEASE builds), plan 2026-11-15-pmp-m5c1.md, stage M5C1 of the PMP design: the
 * pure debug-core policy of the ApplePMPv2 hold-state run. The layout check is M5B's (the M5A-validated live image);
 * the write set extends M5B's two tags to the macOS-parity sextet, each stored only when its current LE value
 * differs: DIDB=0x0000000c, DIVD=1, _CMP=1, VCMP=1, BCMP=1, MCMP=1000000. Every other tag — PACD/PMC_/PMCV/PMCB/
 * PMCX/CVAR, the live dApC/dArW patches — is untouched. No IO here: the firmware binding in dbg_mon.c supplies the
 * guarded reads, the at most six stores and the mailbox post; the main core owns the protocol (src/soc/t6050/pmp_m5c.c). */

#ifndef DBG_PMP_M5C_H
#define DBG_PMP_M5C_H

#include "types.h"

#include "dbg/dbg_pmp_m5b.h" /* the M5A layout constants and the layout check */

/* The six macOS-parity targets and their LE values (plan Global Constraints). */
#define DBG_PMP_M5C_NTAGS 6u
#define DBG_PMP_M5C_DIDB_VALUE 0x0000000cu
#define DBG_PMP_M5C_DIVD_VALUE 0x00000001u
#define DBG_PMP_M5C__CMP_VALUE 0x00000001u
#define DBG_PMP_M5C_VCMP_VALUE 0x00000001u
#define DBG_PMP_M5C_BCMP_VALUE 0x00000001u
#define DBG_PMP_M5C_MCMP_VALUE 1000000u

/* The write set: one slot per target, in the plan's order. Only what is carried out of the parse: no other tag can
 * be written by construction. bad_tag is diagnostic only (the first tag index that failed the structural compare,
 * ~0u when not set). */
struct pmp_m5c_plan {
    struct {
        u32 off;  /* span-relative offset of the payload */
        u32 cur;  /* current LE value */
        u8 store; /* 1 when cur != the target value */
    } tag[DBG_PMP_M5C_NTAGS];
    u32 ntags;
    u32 bad_tag; /* diagnostic: the tag index a refusal stopped at, ~0u when unset */
    u32 bad_off; /* diagnostic: span-relative offset of that tag's header, ~0u when unset */
};

/* One attempt per image: the binding's static latch. pmp_m5c_attempt_begin returns true exactly once per state. */
struct pmp_m5c_attempt {
    u8 attempted;
};

bool pmp_m5c_attempt_begin(struct pmp_m5c_attempt *st);

/* Walk the span tags with the M5A grammar and the M5A structure (exactly DBG_PMP_M5B_NTAGS tags in the
 * pmp_m5b_m5a_tags key/size/value sequence, GKTS/ECAP payloads excepted) and resolve the six-tag write set.
 * 0 on success; 1 trunc, 2 overflow, 3 key, 4 a missing or duplicated target, 5 a target whose payload is not
 * exactly 4 bytes, 6 a structural mismatch (plan.bad_tag names the index). */
int pmp_m5c_span_parse(const u8 *span, u32 span_size, struct pmp_m5c_plan *plan);

/* The patch report: one `pmp-m5c: patch <KEY> pa=0x<pa> cur=0x<v> -> 0x<t> store|ok (no store)` line per target and
 * a `pmp-m5c: <n> tags, <s> store[s]` summary. Writes at most cap bytes with a NUL; a cut text still ends in a
 * newline. Returns the length. */
size_t pmp_m5c_plan_format(const struct pmp_m5c_plan *plan, char *buf, size_t cap);

#endif
