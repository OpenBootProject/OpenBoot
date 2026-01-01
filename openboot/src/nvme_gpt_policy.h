/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef NVME_GPT_POLICY_H
#define NVME_GPT_POLICY_H

#include "types.h"
#include "nvme_gpt.h"

/* The Windows window, in LBAs, both ends inclusive. */
struct gpt_win {
    u64 first, last;
};

/* A slot of the reference that was used at boot and does not lie wholly inside w (OBLLLOG included). */
bool gpt_slot_apple(const struct gpt_raw *ref, u32 slot, struct gpt_win w);

/* Judges a staged 16384-byte entry array against the reference. Every Apple slot must be byte-identical. Every other slot must be
 * all-zero or an ESP, MSR, Basic Data or WinRE entry with first <= last inside w, a unique GUID and no overlap with another used
 * entry. 0 ok, -1 refuse, with the first failing slot in ascending order as "apple-slot <n>", "win-type <n>", "win-range <n>",
 * "dup-guid <n>" or "overlap <n>" in why (cap bytes, always terminated when cap > 0). */
int gpt_policy_array(const struct gpt_raw *ref, const u8 *staged_arr, struct gpt_win w, char *why, u32 cap);

/* True when both header CRCs and both array CRCs of the 11 blocks verify and the two arrays are equal: the set is a whole table, not a
 * half-staged one. */
bool gpt_set_sealed(const struct gpt_raw *r);

enum gpt_verdict { GPV_ALLOW, GPV_NOOP, GPV_REFUSE };

/* Judges a staged set of the 11 GPT blocks against the reference. NOOP when every block is byte-identical. Otherwise the PMBR must be
 * identical; each header must keep signature, revision, size, my/alt LBA, usable range, disk GUID, entries LBA, entry count and entry
 * size of the same reference copy (bytes after the header size are not compared); the header CRCs (both copies) and then the array
 * CRCs (both copies) must be right; the backup array must equal the primary array; and gpt_policy_array must accept the primary.
 * REFUSE says "pmbr", "hdr <pri|bak> <sig|rev|size|my|alt|first|last|disk|entries|count|esize>", "hdr-crc <pri|bak>",
 * "arr-crc <pri|bak>", "pair", or the gpt_policy_array reason, in why (cap bytes, always terminated when cap > 0; empty on
 * ALLOW and NOOP). */
enum gpt_verdict gpt_policy_check(const struct gpt_raw *ref, const struct gpt_raw *staged, struct gpt_win w, char *why, u32 cap);

#endif
