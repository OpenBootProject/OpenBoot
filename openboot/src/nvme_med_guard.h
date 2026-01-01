/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The LBA window of the vANS mediator (B5, design 9.4): the only LBAs a write build may WRITE, and the check that decides whether the
 * window may exist at all. Pure: no MMIO, no globals, no print. */

#ifndef NVME_MED_GUARD_H
#define NVME_MED_GUARD_H

#include "types.h"
#include "nvme_gpt.h"

/* Build constants from the maintainer's diskutil text and the G2a print: the window [first, last], the disk GUID, the unique GUIDs of the ESP
 * and Windows entries (required) and of the MSR and WinRE entries, and the digest and count of the Apple-set entries (med_apple_digest).
 * lba_bytes must be 4096 or 512. The WinRE GUID pins the window's last LBA to that entry's last LBA: a Setup that deletes that entry makes
 * the window refuse. With it all-zero the last LBA must be the last LBA of an entry inside the window (last-edge). The MSR GUID is not
 * used by the check. */
struct med_window_cfg {
    u64 first, last;
    u8 disk_guid[16];
    u8 esp[16], win[16], msr[16], winre[16];
    u32 apple_digest, apple_count;
    u32 lba_bytes;
};

/* CRC32 over every Apple-set slot in ascending order, each as its slot number (u32 LE) then its 128-byte entry; *count is the number
 * of such slots. Apple-set: a used slot (non-zero type GUID) that does not lie wholly inside [first, last]. */
u32 med_apple_digest(const struct gpt_view *v, u64 first, u64 last, u32 *count);

/* first/last are set only when enabled; a refusal leaves first = last = 0 and enabled = false */
struct med_window {
    u64 first, last;
    bool enabled;
    char why[24]; /* storage of the reason string of a refusal ("overlap 127" is built here) */
};

/* 0: enabled; else *reason names the first failed rule (cfg-empty, gpt-crc, gpt-mismatch, disk-guid, apple-digest, esp-missing,
 * win-missing, esp-dup, "straddle <n>", "type <n>", "dup-guid <n>", esp-type, win-type, winre-type, "esp-outside <n>", esp-edge, winre-edge,
 * last-edge, usable, lba-size),
 * points into *w, and w->enabled = false. On 0 *reason is "". */
int med_window_check(const struct gpt_view *v, const struct med_window_cfg *c, struct med_window *w, const char **reason);

/* Compiled in host tests and write builds only: NO_WRITE images do not link it (check_nvme_nowrite rule 1). nlb0 is the 0-based NLB of cdw12. */
bool med_guard_write(const struct med_window *w, u32 nsid, u64 slba, u32 nlb0, u32 lba_bytes, u32 mdts_bytes);

#endif
