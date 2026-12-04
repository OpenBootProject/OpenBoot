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
 * A sideloaded image never supplies its own slot. A valid slot in its own package feeds the shadow print only (src=sideload-shadow, a way to
 * exercise derive_window on hardware with a development image); obslot_boot_get() never returns it, nothing is latched from it and it is never forwarded.
 *
 * Shadow mode: the old compiled-constant check keeps deciding. obslot_shadow_eval runs derive_window beside it and obslot_shadow_format makes the one
 * line `shadow: window old=<w> new=<w> verdict=<v> src=<s> path=<p>`. Dual enforcement (a later object, compiled out unless OB_DUAL_ENFORCE=1) uses the
 * same evaluation: obslot_dual_decide opens a window only when the old check and the slot agree and the slot is authoritative. */

#ifndef OBSLOT_BOOT_H
#define OBSLOT_BOOT_H

#include "types.h"
#include "nvme_derive.h"
#include "nvme_med_guard.h"
#include "obslot.h"
#ifndef DBG_HOST
#include "dbg/dbg_config.h" /* NVME_NO_WRITE, OB_DUAL_ENFORCE come from build/dbg_cfg.h */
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
/* What the shadow compare reads: the authoritative slot, else a sideload-shadow slot, else NULL. *src says which. */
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
 * The only caller of nvme_wlatch_set (check_nvme_nowrite.sh rule 7a). Write builds only: a NVME_NO_WRITE image carries no latch object. In shadow
 * mode it is given the old check's window (behaviour as before); a NULL or disabled window latches empty. */
#if defined(DBG_HOST) || !defined(NVME_NO_WRITE)
void obslot_boot_latch(const struct med_window *win, const struct med_window *win2);
#endif

/* ---- shadow and dual ---- */
struct obslot_wres {
    int rc;                 /* 0 a window, -1 refused */
    char why[28];           /* the refusal reason (a derive reason name or the old check's text), empty for a window */
    u64 first, last;        /* the window */
    bool has2;
    u64 first2, last2;      /* the second window (OBLLLOG), only when has2 */
};

struct obslot_shadow {
    struct obslot_wres oldr, newr;
    enum obslot_src src;    /* where the slot of newr came from, none when there was no slot */
    bool old_has_win2;      /* the old path of this image has a second window at all (ans-native yes, the mediator no): win2 is judged only then */
    bool accepted;          /* the slot refused only on the Apple set and the stored accept digest (this install, this live set) opened the live window (obslot_shadow_accept) */
    const char *verdict;    /* agree | disagree | slot-empty | slot-readonly | both-refused | new-refused | old-refused */
};

/* old_*: the old check's result (rc 0 with old_w, old_w2 NULL or disabled for none). slot may be NULL (no slot: new = refused slot-empty). v, g and
 * vgid are the live disk and /chosen (vgid NULL: refused slot-vgid). The pure derive_window does the rest. */
void obslot_shadow_eval(struct obslot_shadow *out, int old_rc, const char *old_why, const struct med_window *old_w, const struct med_window *old_w2,
                        bool old_has_win2, const struct obslot_view *slot, enum obslot_src src, const struct gpt_view *v, const struct nvme_geom *g,
                        const u8 *vgid);
/* The accept path (ob-apple-accept, installer plan 3.2). After obslot_shadow_eval: when the slot refused only on the Apple set (apple-count / apple-entries), every other
 * rule passes on the live disk (derive_window_live_apple) and nv (nv_len bytes, NULL when nothing is stored) is exactly "OBACC1" || install_id || live digest, newr becomes the
 * live window (the slot's area and log entry) and s->accepted is set. Any other state, a digest of another live set and an install id of another install change nothing. In a
 * dual build the old check still has to agree. */
bool obslot_shadow_accept(struct obslot_shadow *s, const struct obslot_view *slot, const struct gpt_view *v, const struct nvme_geom *g, const u8 *vgid, const u8 *nv,
                          u32 nv_len);

/* `shadow: window old=<w> new=<w> verdict=<v> src=<s> path=<path>\n`; w is `<first>-<last>[+<first2>-<last2>]` in decimal LBAs or `refused:<why>`. Returns the length. */
u32 obslot_shadow_format(char *buf, u32 max, const struct obslot_shadow *s, const char *path);

/* Dual enforcement. true: *win and *win2 are the window to open (the old check's own, equal to the slot's). false: nothing opens; *win and *win2 are
 * the disabled state, why holds `DIFFER <detail>` or `refused old=<why>|new=<why>` for the `dual:` line. A slot that is not authoritative
 * (src none or sideload-shadow) never opens anything. */
bool obslot_dual_decide(const struct obslot_shadow *s, struct med_window *win, struct med_window *win2, char *why, u32 whymax);
/* `nvme: dual old=<ok|why> new=<ok|why> window=<f>-<l>|refused\n` */
u32 obslot_dual_format(char *buf, u32 max, const struct obslot_shadow *s, bool opened);

/* The number of active namespaces a shadow build assumes when S1 has not read it. S1 reads the real count (nvme_s1_nn: Identify CNS 2, admin only); a dual-enforcing
 * build takes only that count (0 = unread, refused as `nn`) and never this assumption (obslot_boot_hw.c). */
#define OBSLOT_NN_ASSUMED 1u

/* The bytes readable at a package's slot region: what its header claims (slot_size), never more than the region (an over-read is never made). */
static inline u64 obslot_own_avail(u32 hdr_slot_size)
{
    return hdr_slot_size < OBSLOT_REGION_SIZE ? hdr_slot_size : OBSLOT_REGION_SIZE;
}

#endif
