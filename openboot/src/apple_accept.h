/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The Apple-entry diff and the accepted digest (installer plan, .6). The slot records the Apple partitions as they were at install time.
 * When macOS later changes one (an update resizes Recovery, a new volume), derive_window refuses (apple-entries / apple-count) and the menu shows
 * the difference; the owner may accept the live set. An acceptance is one NVRAM value bound to this install and to exactly this live set:
 * "OBACC1" || install_id[16] || live_sha[32] (54 bytes). Pure: no I/O, no globals. */

#ifndef APPLE_ACCEPT_H
#define APPLE_ACCEPT_H

#include "types.h"
#include "nvme_gpt.h"
#include "obslot.h"

#define APPLE_ACCEPT_TAG "OBACC1"
#define APPLE_ACCEPT_LEN 54u /* 6 + 16 + 32 */

enum apple_kind { APPLE_ADDED = 1, APPLE_REMOVED = 2, APPLE_CHANGED = 3 };
enum apple_field { APPLE_F_NONE = 0, APPLE_F_TYPE, APPLE_F_UNIQUE, APPLE_F_FIRST, APPLE_F_LAST, APPLE_F_ATTR, APPLE_F_NAME };

/* slot_index: the entry's index in the slot's Apple list (REMOVED, CHANGED) or its GPT table index (ADDED). len: bytes used in old_v / new_v: 16 for
 * TYPE and UNIQUE (the GUID as on disk), 8 for FIRST, LAST and ATTR (little endian), 72 for NAME (UTF-16LE as on disk). ADDED has only new_v and
 * REMOVED only old_v, with field NONE and len 0. */
struct apple_diff_line {
    u32 slot_index;
    u8 kind;
    u8 field;
    u8 len;
    u8 old_v[72], new_v[72];
};

/* The slot's Apple list against the live Apple set (the used entries that touch neither the slot's area nor its log entry), paired by unique GUID, then by
 * identical type and range. Returns the number of differences found, 0 = the sets are the same; at most max lines are stored. v must be a view from gpt_read. */
int apple_diff(const struct obslot_view *s, const struct gpt_view *v, struct apple_diff_line *out, int max);

bool apple_accept_ok(const u8 live_sha[32], const u8 install_id[16], const u8 *nv_val, u32 nv_len);
void apple_accept_value(const u8 install_id[16], const u8 live_sha[32], u8 out[APPLE_ACCEPT_LEN]);

#endif
