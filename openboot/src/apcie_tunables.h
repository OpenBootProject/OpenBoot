/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* apcie_tunables: the macOS ADT tunable rule as one pure applier (stream D, plan WU5-11). No MMIO, no globals, no libc, no print: the
 * caller passes the property blob, the size of the register window the offsets are relative to, and an ops struct for the 32-bit
 * accesses. Firmware caller: apcie_t6050_ctrl (plan WU5-12, the stage-2 controller rows; the port stage is the later user).
 *
 * Record rule, PROVEN (recon-unk-R5-Q6 2.1-2.2, recon-unk-R5-Q1 B1, verdict r5 7.1): AppleEmbeddedPCIE::_applyTunablesFromData
 * (EPCIE 0x19ac4) and its port twin (EPCIE 0x38b20). The blob is an array of 24-byte little-endian records
 *     { u32 offset @0, u32 size @4, u64 mask @8, u64 value @16 }
 * and its length must be 24 * n (assertion string, fat 0x621d). size 4 = one 32-bit register; size 0 = elided, no access; any other
 * size panics the kext. Per record: old = rd(offset); if ((old & m) == (v & m)) no write, else wr(offset, (old & ~m) | (v & m)), with
 * m and v the low 32 bits. A missing property returns at once (EPCIE 0x19b30-0x19b3c): NULL blob with length 0 is OK, 0 records.
 *
 * OpenBoot's own rule (Ruling, not Apple): the whole blob is validated before the first access, so a refusal leaves the register file
 * untouched and the access log empty. Refused: length not 24 * n, a size other than 0 and 4, offset not 4-aligned, offset + 4 beyond
 * window_len, a non-zero high half of mask or value. A size-0 record is elided before any other field is looked at (the kext makes no
 * access for it), so its other fields are not checked. A refusal reports the first record that fails; the counters then stay 0. */
#ifndef APCIE_TUNABLES_H
#define APCIE_TUNABLES_H

#include "types.h"

/* rd32/wr32 take the offset inside the window (not an address). apcie_tun_apply needs both; apcie_tun_diff needs rd32 only (a NULL
 * wr32 is allowed there, so a caller can pass a read-only ops struct and be sure no write can happen). */
struct apcie_tun_ops {
    u32 (*rd32)(void *ctx, u32 off);
    void (*wr32)(void *ctx, u32 off, u32 val);
    void *ctx;
    /* diff only, optional (NULL = no reports, the pre-DIFFALL behavior): called from the walk's own
     * single read, once per would-write record in blob order, with the record index, the offset,
     * the value the read returned, the mask and the value an apply would store. Return false to
     * silence every later report of this walk (e.g. the caller's read context faulted and its reads
     * return no real data); the walk itself runs to the end unchanged — the result counts and
     * first_mm stay intact. check and apply never call it, and it adds no access of any kind. */
    bool (*mm)(void *ctx, u32 idx, u32 off, u32 cur, u32 mask, u32 want);
};

enum {
    APCIE_TUN_OK = 0,
    APCIE_TUN_E_LEN = -1,   /* length is not a multiple of 24 */
    APCIE_TUN_E_SIZE = -2,  /* a record size other than 0 and 4 */
    APCIE_TUN_E_RANGE = -3, /* offset + 4 > window_len (computed without overflow) */
    APCIE_TUN_E_HIGH = -4,  /* high half of mask or value is not 0 */
    APCIE_TUN_E_ALIGN = -5, /* offset not a multiple of 4 */
    APCIE_TUN_E_NULL = -6   /* NULL blob with a length, or a missing ops hook the call needs */
};

struct apcie_tun_result {
    u32 records;   /* records in the blob (OK only) */
    u32 elided;    /* size-0 records: no access */
    u32 matched;   /* size-4 records whose masked bits already equal the value (apply and diff only): no write */
    u32 written;   /* apply: registers written; diff: records that would be written; check: 0 */
    int first_bad; /* index of the first refused record, -1 if none or if the length itself is refused */
    /* diff only, a caller diagnostic: the first record that would be written (the first mismatch) */
    int first_mm; /* its record index, -1 when every record matched or the walk was refused */
    u32 mm_off;   /* its offset */
    u32 mm_cur;   /* the value the read returned */
    u32 mm_mask;  /* its mask */
    u32 mm_want;  /* (cur & ~mask) | (val & mask): the value an apply would store */
};

/* No register access at all. Counts records and elided; matched and written are 0. */
int apcie_tun_check(const void *blob, u32 len, u32 window_len, struct apcie_tun_result *r);

/* check, then apply every record in blob order. Any check failure: zero accesses. r may be NULL. */
int apcie_tun_apply(const void *blob, u32 len, u32 window_len, const struct apcie_tun_ops *ops, struct apcie_tun_result *r);

/* check, then reads only: the same walk as apply with the write replaced by a count (written = would-write
 * records). On success r->first_mm/mm_* describe the first record that would be written (-1 when none). An
 * optional ops->mm callback reports every would-write record from the same single read (WU5-S2-DIFFALL). */
int apcie_tun_diff(const void *blob, u32 len, u32 window_len, const struct apcie_tun_ops *ops, struct apcie_tun_result *r);

#endif /* APCIE_TUNABLES_H */
