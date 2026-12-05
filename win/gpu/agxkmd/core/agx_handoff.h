// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The GFX handoff region (ADT arm-io/sgx gfx-handoff-base / gfx-handoff-size): what the observation proves about it and the one read-only check the
 * driver makes. observation section 20.3-20.5 (request mcp-20261109-034108), cited
 * RTB-FW:<line>.
 *
 * OWNERSHIP (owner direction 2026-11-16, S1-B2; supersedes the 2026-11-09 "OpenBoot owns the region" decision recorded in
 * S1-INIT-RECON.md): on macOS SPTM owns the region's init, but this stack boots with no SPTM and H1B-MEM2
 * (gpu-s1-h1b-mem2/probe-1.txt, 2026-11-16) proved every sampled byte of the region — like the TTBAT and the shared-L2
 * page — reaches us ZERO on this KC path. Nobody else will write it, so the KMD owns the init, bounded and readback-verified
 * before ASC RUN. What the KMD writes is exactly what macOS proves: SPTM WRITES the microPPL magic 0x4b1d000000000002 at +0x00
 * (D 27.4/27.5 [PROVEN bytes]) and the same value is expected at +0x08 (RTB-FW:800; SPTM compares it on the no-ADT path; the
 * macOS-side writer of +0x08 stays UNRESOLVED, D 27.6). Nothing else in the page has a PROVEN writer the driver could mirror:
 * +0x18, the per-context records and the 0x80-stride slots stay untouched (RTB-FW:822, :826), and no payload-file image is
 * restored. The bounded builder is agx_handoff_init; agx_handoff_verify (the +0x08 magic check) is then the pre-ASC gate on
 * the bring-up ladder. There is no EL2/OpenBoot handoff writer.
 * What the driver does not do: it does not write +0x18, the per-context records or the slots, ever; a nonzero value the
 * builder did not place is reserved (AGX_EUNRESOLVED, the same rule as the nonzero TTBAT record, agx_uat_attach), and an
 * already-written pair of magic qwords is the documented idempotent same-value case (nothing is stored again).
 * The ONE extension the maintainer direction (H2-INIT6 P-LOG) made: +0x10 (AGX_HANDOFF_OFF_LOGBUF) takes the
 * KMD log-mirror page PA after the two magics are in place (agx_handoff_publish_logbuf, called only from the ladders,
 * never from agx_handoff_init), under exactly these zero-check/idempotent/reserved rules; nothing else changes.
 *
 * Layout (everything the observation proves; the rest of the page is UNRESOLVED, RTB-FW:822):
 *   +0x00  u64  0x4b1d000000000002, written by SPTM            D 27.4 [PROVEN bytes]; on this stack the KMD writes it (agx_handoff_init)
 *   +0x08  u64  microPPL magic 0x4b1d000000000002              RTB-FW:800 [PROVEN bytes]; SPTM compares, panics
 *                                                             VIOLATION_UAT_INVALID_MICROPPL_MAGIC_VALUE (only when SPTM did not get the ADT
 *                                                             properties; writer UNRESOLVED)
 *   +0x18  u32  context id, cross-checked by SPTM's TTBAT path RTB-FW:802 [PROVEN code]; writer UNRESOLVED
 *   +0x20 + ctx * 0x18  per-context records, read by SPTM's powered-off path          RTB-FW:822 [PROVEN code]; layout UNRESOLVED
 *   i * 0x80  per-context slots (SPTM zeroes them on reset, count UNRESOLVED)         RTB-FW:801 [PROVEN code]
 * Slots and records are cross-world bookkeeping: do not put payload there, never write them (RTB-FW:812). */
#ifndef AGX_HANDOFF_H
#define AGX_HANDOFF_H

#include "agx.h"

#define AGX_HANDOFF_MAGIC          0x4b1d000000000002ull /* RTB-FW:800 [PROVEN bytes] */
/* Task E (C8, Q9, hardware run rs2-a-1): after the firmware ran, +0x00 still reads the builder's value and +0x08 reads it with the low 16-bit field raised by one
 * (0x4b1d000000000003). Accepted ONLY on a boot that follows our own successful stop (dev->restart_boot): +0x00 == AGX_HANDOFF_MAGIC and +0x08 has the same upper 48
 * bits as AGX_HANDOFF_MAGIC with a low 16-bit field >= the builder's. Anything else stays refused. Default: both qwords are rewritten to AGX_HANDOFF_MAGIC (the
 * hand-off the firmware saw on the first boot); build with AGX_HANDOFF_KEEP=1 to leave the raised value as it is. */
#define AGX_HANDOFF_LOW_MASK       0xffffull
#ifndef AGX_HANDOFF_KEEP
#define AGX_HANDOFF_KEEP 0
#endif
#define AGX_HANDOFF_OFF_MAGIC      0x08u                 /* RTB-FW:800 [PROVEN bytes] */
#define AGX_HANDOFF_OFF_WORD0      0x00u                 /* D 27.4 [PROVEN bytes]: SPTM writes the magic here */
#define AGX_HANDOFF_OFF_LOGBUF     0x10u                 /* H2-INIT6 P-LOG: the KMD publishes its log-page PA here */
/* The same publication for a ladder that STARTS the firmware: the last qword of the first 16 KiB of the region. The running firmware
 * owns the head of the page (hardware run gpu-real-m1: it rewrites +0x08 to 0x4b1d000000000003; on Asahi's G13/G14 layout +0x10..+0x1f
 * are the AP/firmware lock bytes, the turn word and the current slot, and the flush slots follow), so a pointer at +0x10 could be read
 * as a held lock. Nothing is known to use the tail of the page [INFERRED]. */
#define AGX_HANDOFF_OFF_LOGBUF_LIVE 0x3ff8u
#define AGX_HANDOFF_OFF_CONTEXT    0x18u                 /* RTB-FW:802 [PROVEN code], not read by the driver */
#define AGX_HANDOFF_SLOT_STRIDE    0x80u                 /* RTB-FW:801 [PROVEN code], not touched by the driver */
/* SPTM refuses a handoff region smaller than a page or not a multiple of the SPTM page, 16 KiB (the panic strings, RTB-FW:796 [PROVEN
 * code]); the firmware maps one 16 KiB page of it (RTB-FW:793 [PROVEN bytes]) */
#define AGX_HANDOFF_PAGE           0x4000ull

/* The ADT pair plus the CPU access to the physical page (the core maps no physical memory itself; the glue sets the two hooks, the same
 * pair as struct agx_uat's). map_phys returns a mapping of bytes at pa or NULL; unmap_phys releases it. */
struct agx_handoff {
    uint64_t pa;   /* gfx-handoff-base; 0 together with size 0 = the platform did not describe the region */
    uint64_t size; /* gfx-handoff-size */
    void *(*map_phys)(agx_os *os, uint64_t pa, size_t bytes);
    void (*unmap_phys)(agx_os *os, void *va, size_t bytes);
};

/* Geometry only, no memory access. AGX_EUNRESOLVED: the region is not described (pa and size both 0): a non-Apple boot must describe it
 * (RTB-FW:811) and the glue has no resource for it yet. AGX_EINVAL: the rules of SPTM's parser, size >= 0x4000 and a multiple of 0x4000
 * (RTB-FW:796 [PROVEN code]), plus pa nonzero, 16 KiB aligned (the firmware maps pa >> 14, RTB-FW:793 [PROVEN bytes]; the alignment
 * rule itself is INFERRED from that shift) and pa + size not wrapping. */
agx_status agx_handoff_check(const struct agx_handoff *h);

/* The KMD-owned bounded init (owner direction 2026-11-16, S1-B2; the write-set half of the ownership note above). Exactly one page
 * mapping; the write set is exactly the two qwords +0x00 and +0x08 (AGX_HANDOFF_OFF_WORD0 / AGX_HANDOFF_OFF_MAGIC), each set to
 * AGX_HANDOFF_MAGIC — the two locally proven values (D 27.4, RTB-FW:800 [PROVEN bytes]). Before any store the two qwords must read zero
 * (the H1B-MEM2 zero state); the one documented exception is the idempotent same-value case, both qwords already AGX_HANDOFF_MAGIC from an
 * earlier run of this builder, in which case nothing is stored again. Any other nonzero pair is reserved: AGX_EUNRESOLVED with nothing
 * written, the same rule as the nonzero TTBAT record (agx_uat_attach). Every other byte of the region is left exactly as found — the
 * builder issues no other store and the host tests diff the page. After the two stores both qwords are read back through the mapping; a
 * mismatch is AGX_EIO (logged, left as read). unmap_phys runs after the read-back, as the visibility point for the GPU (the kext's DMB
 * position, D:1984-1985, same as agx_uat_attach). Call it on the bring-up ladder before agx_asc_start, then agx_handoff_verify is the
 * pre-ASC gate. *seen0 / *seen8 (may be NULL) receive the read-back values. Errors: as agx_handoff_check; AGX_EINVAL: no hooks or NULL;
 * AGX_ENOMEM: map_phys failed. Writes nothing at all on every error path. */
agx_status agx_handoff_init(agx_dev *dev, struct agx_handoff *h, uint64_t *seen0, uint64_t *seen8);
/* agx_handoff_check, then one read of the u64 at +0x08 through map_phys (mapped for that qword only, unmapped before returning), compared
 * with AGX_HANDOFF_MAGIC. Nothing is written. *seen (may be NULL) = the value read. AGX_OK: magic present. AGX_EIO: the read value
 * differs (logged). AGX_EINVAL: no hooks or bad geometry. AGX_ENOMEM: map_phys failed. AGX_EUNRESOLVED as agx_handoff_check. Call it
 * before agx_asc_start: the firmware maps the page at its MMU init (RTB-FW:793). If the firmware turns out to write the magic itself
 * (writer UNRESOLVED, RTB-FW:822-823) the value logged here is the evidence and the check belongs after the ready word instead.
 * agx_handoff_verify is kept as the read-back gate run right after agx_handoff_init on the pre-ASC ladder. */
agx_status agx_handoff_verify(agx_dev *dev, const struct agx_handoff *h, uint64_t *seen);

/* H2-INIT6 P-LOG (owner direction 2026-11-17): publish the KMD log-mirror page PA (core/agx_logbuf.h) at +0x10 of
 * the region so the run's EL2 `hwprobe agxlog` finds the page. The same bounded rules as agx_handoff_init's pair:
 * exactly one store, only at AGX_HANDOFF_OFF_LOGBUF, only after the qword there reads zero; a value already equal
 * to logpa is the documented idempotent same-value case (nothing stored again); any other nonzero value is
 * reserved (AGX_EUNRESOLVED, nothing written). The store is read back through the mapping; a mismatch is
 * AGX_EIO (logged, left as read). Call it on the ladders after agx_handoff_init + agx_handoff_verify, never
 * before (the magics go first); every other byte of the region stays exactly as found. logpa 0 is AGX_EINVAL
 * (nothing to publish). Errors: as agx_handoff_check; AGX_EINVAL: no hooks or NULL; AGX_ENOMEM: map_phys failed. */
/* agx_handoff_publish_logbuf with the offset named: AGX_HANDOFF_OFF_LOGBUF or AGX_HANDOFF_OFF_LOGBUF_LIVE (anything else AGX_EINVAL) */
agx_status agx_handoff_publish_logbuf_at(agx_dev *dev, struct agx_handoff *h, uint64_t logpa, uint32_t off);
agx_status agx_handoff_publish_logbuf(agx_dev *dev, struct agx_handoff *h, uint64_t logpa);

/* Informational look at the region, for the log only: agx_handoff_inspect (Ruling D-10) never stops bring-up and no ladder step
 * depends on it (the armed ladder writes and verifies the two magic qwords instead, see agx_handoff_init; the glue may call this for
 * the log before the builder runs). The region is named by the ADT properties gfx-handoff-base and
 * gfx-handoff-size (RU H-01 [PROVEN registry]), so the glue can tell it from the other 0x4000-byte regions by name. */
struct agx_handoff_info {
    _Bool described;       /* pa/size nonzero */
    agx_status geometry;   /* agx_handoff_check result */
    _Bool read;            /* the two qwords were read */
    uint64_t word0, word8; /* +0x00 (SPTM writes 0x4b1d000000000002, D 27.4 [PROVEN]) and +0x08 (checked on the no-ADT path only, D 27.4) */
};
/* Never stops bring-up: AGX_OK unless dev or info is NULL (AGX_EINVAL). Reads +0x00 and +0x08 (one 8-byte map_phys each) only when the
 * geometry is valid and both hooks are set; a failed map leaves read false. Logs one line "agx: handoff described=%d geom=%d w0=0x%llx
 * w8=0x%llx". Writes nothing. agx_handoff_verify (the +0x08 magic check) is kept as it is; what each word means is D 27.4. */
agx_status agx_handoff_inspect(agx_dev *dev, const struct agx_handoff *h, struct agx_handoff_info *info);

/* One firmware-private cached segment {PA, length}. */
struct agx_handoff_seg {
    uint64_t pa, len;
};
/* The cache-flush protocol before an unmap: SPTM's powered-off path flushes every firmware-private segment of its state-object list to the
 * point of coherency before it tears the context down, then invalidates the TLB by context (RTB-FW:803 [PROVEN code]). The rule is proven;
 * what the driver needs to apply it is not: where the AP side finds the segment list (SPTM's state object is its own memory; the list the
 * firmware side hands over, and which macOS component does the flush without SPTM, are UNRESOLVED, RTB-FW:826), and agx_os has a clean but no
 * invalidate primitive. AGX_EUNRESOLVED, no memory or register access. */
agx_status agx_handoff_flush_firmware_segments(agx_dev *dev, const struct agx_handoff_seg *segs, unsigned nsegs);

#endif
