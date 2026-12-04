/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The boot-time life of the measured install slot (installer plan, .1). This unit is pure: it is handed bytes and pointers and touches no
 * hardware, ADT or boot-args page (obslot_boot_hw.c does that), so tests/dbg_host/test_obslot_fwd.c runs all of it.
 *
 * Where the authoritative slot comes from (src):
 *   measured  a normal boot: the slot region of the package this image was loaded from (Apple's local policy covers it, H3).
 *   parent    a sideloaded boot: the slot the image that sideloaded this one holds (measured, or itself from its parent), passed through the
 *             forward record and the bytes the parent left in the debug region, verified here (record CRC, sha256 of the bytes, obslot_parse).
 *   none      anything else: the slot is empty, bad, or this image was sideloaded and its parent had none. Read-only.
 * A sideloaded image never supplies its own slot. A valid slot in its own package feeds the printed line only (src=sideload-shadow, a way to
 * exercise derive_window on hardware with a development image); obslot_boot_get() never returns it, nothing is latched from it and it is never forwarded.
 *
 * The window is derive_window of the authoritative slot on the live disk, and nothing else: obslot_window_eval evaluates it, obslot_window_format makes the one
 * line `slot: window=<w> verdict=<v> src=<s> path=<p>`, obslot_window_decide opens it only for an authoritative slot. No window constant is compiled in. */

#ifndef OBSLOT_BOOT_H
#define OBSLOT_BOOT_H

#include "types.h"
#include "nvme_derive.h"
#include "nvme_med_guard.h"
#include "obslot.h"
#ifndef DBG_HOST
#include "dbg/dbg_config.h" /* NVME_NO_WRITE comes from build/dbg_cfg.h */
#endif
#ifndef OB_GATE_IGNORE_PARENT_SLOT
#define OB_GATE_IGNORE_PARENT_SLOT 0 /* gate image only (Makefile): a sideloaded child discards the parent's forwarded slot, so the slot is empty and the latch never opens */
#endif

enum obslot_src { OBSLOT_SRC_NONE, OBSLOT_SRC_MEASURED, OBSLOT_SRC_PARENT, OBSLOT_SRC_SIDELOAD_SHADOW };
const char *obslot_src_name(enum obslot_src s); /* "none" "measured" "parent" "sideload-shadow" */

/* ---- the forward record (64 bytes, in the tail of the boot-args page next to the sideload handover record) ----
 *  0 magic "OBSLFWD1"   8 u32 version = 1   12 u32 size (the slot's own size: the bytes the hash covers; the whole region is left in the debug region)   16 u32 src (OBSLOT_SRC_MEASURED or _PARENT)   20 u32 0
 * 24 sha256[32] of the first `size` bytes   56 u32 crc32 of bytes 0..55   60 u32 0 */
#define OBSLOT_FWD_REC_SIZE 64u
#define OBSLOT_FWD_MAGIC "OBSLFWD1"
#define OBSLOT_FWD_VERSION 1u

struct obslot_fwd {
    u32 size, src;
    u8 sha256[32];
};

void obslot_fwd_encode(u8 rec[OBSLOT_FWD_REC_SIZE], const struct obslot_fwd *f);
/* true with *f filled for a record with the magic, version, a good CRC, zero padding, src measured|parent and 0 < size <= OBSLOT_REGION_SIZE */
bool obslot_fwd_decode(const u8 rec[OBSLOT_FWD_REC_SIZE], struct obslot_fwd *f);

/* ---- init, once per boot ---- */
struct obslot_boot_in {
    const u8 *own;          /* the slot region of the package this image was loaded from, NULL when it has none (no package, a v1 package) */
    u64 own_avail;          /* bytes readable at own */
    bool sideloaded;        /* the sideload handover record was found: this image was started by another one */
    const u8 *fwd;          /* the bytes the parent left for it (the debug region), NULL when not readable */
    u64 fwd_avail;
    const u8 *fwd_rec;      /* the forward record page tail (OBSLOT_FWD_REC_SIZE bytes), NULL when none */
    const u8 *chosen_vgid;  /* /chosen apfs-preboot-uuid as the 16 GUID-order bytes (ll_gpt_parse_guid), NULL when absent or not a UUID */
};

/* The first call decides and copies the slot into EL2-private storage; later calls change nothing. */
void obslot_boot_init(const struct obslot_boot_in *in);
bool obslot_boot_done(void);
/* The authoritative slot (src measured or parent), NULL for none and for a sideload-shadow slot. */
const struct obslot_view *obslot_boot_get(void);
enum obslot_src obslot_boot_src(void);
/* What the window decision reads: the authoritative slot, else a sideload-shadow slot, else NULL. *src says which. */
const struct obslot_view *obslot_boot_shadow_view(enum obslot_src *src);
/* The one or two console lines of init (each ends in \n):
 *   obslot: empty src=none | obslot: bad <slot-...> src=none | obslot: none (sideloaded, no parent slot) src=none
 *   obslot: id=<8 hex> vgid=<ok|DIFFERS|unknown> mode=<n> src=<measured|parent>
 *   obslot: sideload-shadow id=<8 hex> vgid=<ok|DIFFERS|unknown> mode=<n>   (only when a sideloaded image carries a valid slot of its own)
 * Returns the length. */
u32 obslot_boot_describe(char *buf, u32 max);

/* The forward step of the parent, at handover: copies the authoritative slot region (OBSLOT_REGION_SIZE bytes, zero tail included) to dst and fills the
 * record. Returns the bytes copied (OBSLOT_REGION_SIZE), 0 (and a zero record) when there is nothing to forward: no authoritative slot, or cap below OBSLOT_REGION_SIZE. A sideload-shadow slot is not forwarded. */
u32 obslot_boot_forward(u8 *dst, u64 cap, u8 rec[OBSLOT_FWD_REC_SIZE]);

#ifdef DBG_HOST
void obslot_boot_reset_for_test(void);
#endif

/* ---- the latch ----
 * The only caller of nvme_wlatch_set (check_nvme_nowrite.sh rule 7a). Write builds only: a NVME_NO_WRITE image carries no latch object. A NULL or disabled window latches empty. */
#if defined(DBG_HOST) || !defined(NVME_NO_WRITE)
void obslot_boot_latch(const struct med_window *win, const struct med_window *win2);
#endif

/* ---- the window decision ----
 * The write window is derive_window of the authoritative slot on the live disk and nothing else (no compiled constants). */
struct obslot_wres {
    int rc;                 /* 0 a window, -1 refused */
    char why[28];           /* the refusal reason (a derive reason name), empty for a window */
    u64 first, last;        /* the window */
    bool has2;
    u64 first2, last2;      /* the second window (the log volume), only when has2 */
    u8 esp[16];             /* the unique GUID of the ESP inside the window (derive_window's esp_out), zero when there is none or no window */
    u32 esp_part;           /* its 1-based number in the live partition array, 0 when there is no ESP */
};

struct obslot_window {
    struct obslot_wres res;
    enum obslot_src src;    /* where the slot came from, none when there was no slot */
    bool accepted;          /* the slot refused only on the Apple set and the stored accept digest (this install, this live set) opened the live window (obslot_window_accept) */
    const char *verdict;    /* ok | slot-empty | slot-readonly | refused */
};

/* slot may be NULL (no slot: refused slot-empty). v, g and vgid are the live disk and /chosen (vgid NULL: refused slot-vgid). The pure derive_window does the rest. */
void obslot_window_eval(struct obslot_window *out, const struct obslot_view *slot, enum obslot_src src, const struct gpt_view *v, const struct nvme_geom *g,
                        const u8 *vgid);
/* The accept path (ob-apple-accept, installer plan 3.2). After obslot_window_eval: when the slot refused only on the Apple set (apple-count / apple-entries), every other
 * rule passes on the live disk (derive_window_live_apple) and nv (nv_len bytes, NULL when nothing is stored) is exactly "OBACC1" || install_id || live digest, res becomes the
 * live window (the slot's area and log entry) and s->accepted is set. Any other state, a digest of another live set and an install id of another install change nothing. */
bool obslot_window_accept(struct obslot_window *s, const struct obslot_view *slot, const struct gpt_view *v, const struct nvme_geom *g, const u8 *vgid, const u8 *nv,
                          u32 nv_len);

/* `slot: window=<w> verdict=<v> src=<s> path=<path>\n`; w is `<first>-<last>[+<first2>-<last2>]` in decimal LBAs or `refused:<why>`. Returns the length. */
u32 obslot_window_format(char *buf, u32 max, const struct obslot_window *s, const char *path);

/* true: *win and *win2 are the window to open (the slot's, as derive_window gave it). false: nothing opens; *win and *win2 are the disabled state and why holds
 * `refused <reason>`. A slot that is not authoritative (src none or sideload-shadow) never opens anything. */
bool obslot_window_decide(const struct obslot_window *s, struct med_window *win, struct med_window *win2, char *why, u32 whymax);
/* The release profile's build line (OB_PROFILE=release, with the slot decision): `nvme: build WRITE-CAPABLE profile=release lab-hold=<0|1> slot=<empty|id> window=<f>-<l>|refused <why>\n`.
 * slot is `empty` when no authoritative slot stands (none, a sideload-shadow or an unparsable one), else the first four bytes of its install id in hex. Returns the length. */
u32 obslot_release_banner(char *buf, u32 max, const struct obslot_view *slot, const struct obslot_window *s, bool opened);
/* `nvme: slot window=<f>-<l>\n` or `nvme: slot window=refused <why>\n` */
u32 obslot_window_banner(char *buf, u32 max, const struct obslot_window *s, bool opened);

/* The bytes readable at a package's slot region: what its header claims (slot_size), never more than the region (an over-read is never made). */
static inline u64 obslot_own_avail(u32 hdr_slot_size)
{
    return hdr_slot_size < OBSLOT_REGION_SIZE ? hdr_slot_size : OBSLOT_REGION_SIZE;
}

#endif
