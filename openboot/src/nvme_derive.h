/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* derive_window: the write window from the measured install slot and the live disk (installer plan, .4; no-build-time-constants.md 2.2).
 * Pure: no MMIO, no globals, no allocation, no print. The independent model is tools/slot/derive.py; tools/slot/fuzz_derive.py runs both.
 *
 * Rules, in this order (the first that fails names the refusal):
 *  R0 slot state      slot-empty (no slot), slot-readonly (mode 0)
 *  R1 binding         slot-vgid, slot-geometry (nsze, lba_bytes, NGUID, EUI-64), nn, ns-id, gpt-geometry (primary header unreadable), disk-guid
 *  R2 geometry        lba-size (not 4096), then the canonical layout: gpt-geometry, gpt-rev, gpt-hdrsize, gpt-crc, gpt-mismatch (primary my_lba 1,
 *                     alt_lba nsze-1, entries at LBA 2, backup my_lba nsze-1, alt_lba 1, entries at nsze-5, revision 0x00010000, header size 92,
 *                     128 entries of 128 bytes, header and array CRCs good, arrays equal, usable range clear of the structures)
 *  R4 area sane       usable (area inside the usable range, every used entry has a range inside it)
 *     log-dup, dup-guid (a unique GUID twice, or an all-zero one on a used entry)
 *  R3 Apple set       apple-count, apple-entries: the used entries that do not touch the area, minus the log entry, equal the slot's, verbatim, in order
 *  R5 Windows only    straddle (an entry touches the area without lying inside it), type (inside the area and not ESP/MSR/Basic Data/Recovery)
 *  R6 ESP             esp-outside (ESP type outside the area), esp-dup (two ESPs inside)
 *  R7 log             log-inside (the log entry touches the area), log-overlap (not the slot's range, or overlaps an Apple entry)
 * The window is exactly the slot's area; win2 is the log entry's range when the slot's log GUID names one. */

#ifndef NVME_DERIVE_H
#define NVME_DERIVE_H

#include "types.h"
#include "nvme_gpt.h"
#include "nvme_med_guard.h"
#include "obslot.h"

struct nvme_geom {
    u64 nsze;
    u32 lba_bytes;
    u32 nn;   /* active namespaces */
    u32 nsid; /* the namespace the GPT was read from */
    u8 nguid[16];
    u8 eui64[8];
};

/* 0: *win (and *win2, enabled only with a log entry) set, *esp_out = the unique GUID of the ESP inside the area (zero if none; esp_out may be
 * NULL). -1: *why is one of the reason names above (a string literal), win and win2 are the disabled all-zero state. s NULL = no slot. */
int derive_window(const struct obslot_view *s, const struct gpt_view *v, const struct nvme_geom *g, const u8 vgid[16], struct med_window *win,
                  struct med_window *win2, u8 esp_out[16], const char **why);

/* The same with R3 skipped; *live_sha = sha256 of the live Apple set (the used entries that touch neither the area nor the log entry), concatenated
 * as 128-byte entries. For the accept path: the caller compares it, never trusts it for a window. On a refusal before R3, live_sha is zero. */
int derive_window_live_apple(const struct obslot_view *s, const struct gpt_view *v, const struct nvme_geom *g, const u8 vgid[16], struct med_window *win,
                             struct med_window *win2, u8 esp_out[16], const char **why, u8 live_sha[32]);


/* The number of active namespaces on the Apple ANS controller, from admin Identify commands only (no I/O). ANS answers Identify CNS 0x02 (active namespace ID list)
 * with status 0x0B (Invalid Namespace or Format; seen on hardware), so the count comes from two reads that work: Identify Controller (CNS 0x01), whose field NN
 * (bytes 516..519, little endian) is the number of namespaces, and a probe of NSID 2 with Identify Namespace (CNS 0x00; NSID 1 is the one S1 reads).
 * nvme_ctrl_nn: false (and *nn 0) for no page or NN == 0. nvme_nn_decide: 0 = unknown (ctrl_nn 0); NN as read, but at least 2 when NSID 2 identified as a namespace
 * with a non-zero size (ns2_active), because a probe that finds a second namespace beats a controller that says 1. A failed or empty probe leaves NN: NN above 1 stays
 * above 1 (derive_window refuses `nn`), NN 1 stays 1. */
#define NVME_CTRL_NN_OFF 516u
bool nvme_ctrl_nn(const u8 *page, u32 *nn);
u32 nvme_nn_decide(u32 ctrl_nn, bool ns2_active);

#endif
