/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Parking the debug core for a sideload, and starting the same core again from the park. A core that has been stopped (PMGR stop request and a deep WFI) does not
 * start again: the sideloaded image saw cpu17's PMGR status unchanged across two start attempts and the reset-vector probe at 0, and the maintainers' lesson is the
 * same for every stopped core and for the stopped IOP. So the old image does not stop the debug core, and it does not give the core away either. It parks it:
 * the main core writes a short routine into a slot of the DBG region (memory neither the image nor the guest owns, so the new image's copy cannot overwrite it
 * and Windows never sees it), and the core jumps there with the MMU off and every exception masked. The routine writes DBG_PARK_MAGIC at the start of its slot
 * (the main core reads it to know the core no longer touches the old image) and then waits in WFE for a word at DBG_PARK_GO_OFF: the new image writes its reset
 * vector there, cleans the line and executes SEV, and the routine invalidates the instruction cache and jumps to it. That is a software reset of the same core:
 * the new image's debug core starts on the core that was parked, no core is lost and the guest keeps all its cores. The USB link goes down with the old
 * runtime (dwc3_halt at the quiesce) and the new runtime brings it up again, so the host re-enumerates.
 *
 * The slot is position independent: DBG_PARK_CODE_OFF bytes after its start, the code at dbg_park_slot_code (dbg_park.S) is copied there. DBG_PARK_ABI says
 * what the routine does: 1 = park, wait for the go word, jump; a handover record from an image whose routine parks for good names no ABI.
 */

#ifndef DBG_PARK_H
#define DBG_PARK_H

#include "types.h"

#include "dbg_region.h"

#define DBG_PARK_MAGIC     0x504152414b454421ULL /* "!DEKARAP" little endian: the first u64 of a slot once its core has parked */
#define DBG_PARK_GO_OFF    0x08 /* the entry address the new image writes, 0 = stay parked */
#define DBG_PARK_CODE_OFF  0x10
#define DBG_PARK_ABI       2u /* 2: the routine is the park pad in the image text (dbg_park_pad.inc); 1: it was copied into the slot. Both wait for the go word at slot + 8 */
#define DBG_PARK_ABI_SLOT  1u
#define DBG_PARK_PAD_OFF   0x780 /* the pad's offset from _vectors_start (start.S checks it) */
#define DBG_PARK_PROBE_OFF 0xc0 /* the probe pair (dbg_park_probe_code): the park routine ends below it */
#define DBG_PARK_PROBE_RET 0x5052ULL /* what the pair leaves in x0 */
#define DBG_PARK_CODE_MAX  (DBG_PARK_PROBE_OFF - DBG_PARK_CODE_OFF)
#define DBG_PARK_PROBE_MAX (DBG_PARK_SLOT - DBG_PARK_PROBE_OFF)
#define DBG_PARK_MAX_CPUS  (0x4000 / DBG_PARK_SLOT) /* a 16 KiB page of slots */

_Static_assert(DBG_PARK_OFF + 0x4000 <= DBG_REGION_SIZE && DBG_PARK_OFF >= DBG_FBSHOT_OFF + DBG_FBSHOT_SIZE, "the park page lies in the region, past every user");
_Static_assert((DBG_PARK_SLOT & (DBG_PARK_SLOT - 1)) == 0 && DBG_PARK_SLOT >= 0x40, "slots are powers of two, at least one cache line");

_Static_assert(DBG_MTP_OFF >= DBG_FBSHOT_OFF + DBG_FBSHOT_SIZE && DBG_MTP_OFF + DBG_MTP_SIZE <= DBG_PARK_OFF && DBG_MTP_OFF % 0x4000 == 0 && DBG_MTP_SIZE % 0x4000 == 0,
               "the MTP pool lies past every user of the region and below the park page, in whole 16 KiB DART pages");

_Static_assert(DBG_MTP_DART_OFF >= DBG_MTP_OFF + DBG_MTP_SIZE && DBG_MTP_STATE_OFF >= DBG_MTP_DART_OFF + DBG_MTP_DART_SIZE && DBG_MTP_STATE_OFF + DBG_MTP_STATE_SIZE <= DBG_PARK_OFF &&
                   DBG_MTP_DART_OFF % 0x4000 == 0 && DBG_MTP_DART_SIZE % 0x4000 == 0 && DBG_MTP_STATE_OFF % 0x4000 == 0,
               "the dart-mtp tables and the MTP state block lie between the pool and the park page, tables in whole 16 KiB DART pages");

/* What dbg_prepare clears of the region at a start: everything below the MTP pool. The pool (DBG_MTP_OFF) holds the buffers the MTP coprocessor's firmware keeps pointers
 * into, and a core parked by the previous image executes in its slot of the park page, whose state the new image's start of the debug core reads: both stay as they are. */
#define DBG_REGION_CLEAR_SIZE DBG_MTP_OFF

/* The slot of core cpu: its physical address (the DBG region is identity mapped). 0 for a core without one. */
static inline u64 dbg_park_slot(int cpu)
{
    return cpu >= 0 && cpu < DBG_PARK_MAX_CPUS ? DBG_REGION_BASE + DBG_PARK_OFF + (u64)cpu * DBG_PARK_SLOT : 0;
}

/* The routine copied into a slot, and its end (dbg_park.S). */
extern const u8 dbg_park_slot_code[];
extern const u8 dbg_park_slot_code_end[];
/* The park pad and its probe pair in the image's vector table (start.S, dbg_park_pad.inc), and the end of both. */
extern const u8 dbg_park_pad[];
extern const u8 dbg_park_pad_probe[];
extern const u8 dbg_park_pad_end[];
/* The probe pair copied to slot + DBG_PARK_PROBE_OFF (ABI 1), and its end. */
extern const u8 dbg_park_probe_code[];
extern const u8 dbg_park_probe_code_end[];

/* The debug core's MMU-off fetch test of its slot before the go (dbg_park.S): DBG_PARK_PROBE_RET when the pair at target ran with the MMU off, 0 when the fetch
 * faulted (an instruction abort while dbg_guard_armed is set comes back here). The caller arms the guard and cleans its words to memory. The host build's fake
 * (tests/dbg_host/fake_mem.c) returns fake_park_probe_ret. */
u64 dbg_park_probe(u64 target);

/* The debug core's side (dbg_park.S): masks every exception, clears SCTLR_EL2.I/C/M as mmu_shutdown does, then runs the park pad in the image text (pad != 0, ABI 2) or
 * the routine at slot + DBG_PARK_CODE_OFF (pad == 0, ABI 1). Never returns on hardware. The host build has a fake in tests/dbg_host/fake_mem.c that records the call. */
#ifdef DBG_HOST
void dbg_park(u64 slot, u64 pad);
#else
void dbg_park(u64 slot, u64 pad) __attribute__((noreturn));
#endif

#endif
