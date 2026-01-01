/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The handover record: what the image that sideloaded this one left running or stopped. The old image writes it into the tail of iBoot's boot-args page
 * (the page is 16 KiB, struct boot_args uses the first few hundred bytes, and a real reset gives the next boot a page iBoot wrote again, so a record
 * never outlives the power cycle that makes it wrong); the new image reads it at its start, says on the console what it found and how it handles
 * each coprocessor, and clears it. Pure: tests/dbg_host/test_sideload_rec.c.
 */

#ifndef SIDELOAD_REC_H
#define SIDELOAD_REC_H

#include "types.h"

#define SL_REC_OFF        0x3f00u /* from the start of the boot-args page */
#define SL_REC_VERSION    6u      /* 6: native, the port is in native KIS mode and the previous image served ch-0 */
#define SL_REC_VERSION_V5 5u      /* the MTP session may be left running with a state block in the DBG region (mtp_st_off, mtp_st_size, mtp_abi) */
#define SL_REC_VERSION_V4 4u      /* c3cfb93..c36a674: the MTP DART pool stays in the DBG region (pool_off, pool_size) */
#define SL_REC_VERSION_V3 3u      /* 0a57c47 to 4880e79: the debug core is parked and restartable from its slot (park_cpu, park_abi); the pool was in the image's .bss */
#define SL_REC_VERSION_V2 2u      /* 48e7c1c: 36 bytes, a burned-core mask; its debug core parks for good (no go word) */
#define SL_REC_VERSION_V1 1u      /* e51f817 and earlier: 32 bytes; its debug core was stopped by PMGR and does not start again */
#define SL_REC_SIZE       64u
#define SL_REC_SIZE_V5    60u
#define SL_REC_SIZE_V4    48u
#define SL_REC_SIZE_V3    40u
#define SL_REC_SIZE_V2    36u
#define SL_REC_SIZE_V1    32u

/* mtp: the MTP RTKit coprocessor (built-in keyboard and trackpad) */
enum {
    SL_MTP_NOT_RUN = 0,   /* the previous image never started it (or it was not up): iBoot's state */
    SL_MTP_QUIESCED = 1,  /* AP and IOP power states acknowledged QUIESCED: it waits for a new handshake */
    SL_MTP_AP_ONLY = 2,   /* the AP state was acknowledged, the IOP's was not */
    SL_MTP_NO_ACK = 3,    /* neither: the IOP is running with a live RTKit session (and its DART stream is off) */
    SL_MTP_LIVE = 4,      /* the session was not shut down: the IOP keeps running it, its DART tables and pool stay in the DBG region and the driver's state is in a block there */
};
/* The ABI of that state block (ui_mtp_probe.c, the DBG region at DBG_MTP_STATE_OFF): bump it whenever what the driver saves or the layout of a saved structure changes. A new image
 * adopts a live session only from a record that names this value; any other is left alone and said on the screen. */
#define SL_MTP_STATE_ABI 1u
/* dbg: the debug core */
enum {
    SL_DBG_NONE = 0,      /* there was none */
    SL_DBG_PARKED = 1,    /* it wrote the magic into its park slot: MMU off, exceptions masked, waiting for the new image's go word (dbg_park.h) */
    SL_DBG_UNCONFIRMED = 2, /* no magic after the wait: it may still run the old image, and cannot be started */
    SL_DBG_STOPPED = 3,   /* a version 1 record: stopped by a PMGR request and a deep WFI, and a stopped core does not start again */
    SL_DBG_PARKED_FOREVER = 4, /* a version 2 record: parked, but its routine has no go word: it never starts again until a power cycle */
};

struct sl_rec {
    u32 mtp, dbg;
    u32 xhci;      /* host xHCI controllers halted */
    u32 dbg_ms;    /* how long the debug core took to park */
    u32 park_cpu;  /* the core that is parked (dbg PARKED) */
    u32 park_abi;  /* DBG_PARK_ABI of the routine it runs (dbg_park.h); 0 for the records that predate it */
    u32 mtp_st_off, mtp_st_size, mtp_abi; /* SL_MTP_LIVE: where the driver's state block lies in the DBG region, how many bytes it holds and the SL_MTP_STATE_ABI it was written with; 0 otherwise */
    u32 native; /* 1: the port is in native KIS mode and the previous image served ch-0; 0: the port is the gadget's or unknown (v5 and older) */
    u32 pool_off, pool_size; /* where the MTP coprocessor's DART pool lies in the DBG region (DBG_MTP_OFF) and how big it is, 0 when it was in the image's .bss (v3 and older): the IOP keeps
                              * pointers into its buffers, so a resumed IOP must find the same bytes at the same physical pages */
};

static inline bool sl_rec_native(const struct sl_rec *r) { return r->native == 1; }

/* True when the new image can map the previous image's MTP pool again: the record names the place and size this image uses (a different layout is a pool that was left elsewhere). */
static inline bool sl_rec_pool_kept(const struct sl_rec *r, u32 off, u32 size)
{
    return r->pool_size && r->pool_off == off && r->pool_size == size;
}

/* True when the new image can start the debug core on core cpu from the previous image's park: the core is parked, in a routine with the go word, and it is
 * the core this image reserves. Everything else (a stopped core, a core that never confirmed, a routine that parks for good) is a core only a power cycle
 * brings back. `abi` is this image's DBG_PARK_ABI; a record of an older ABI (1) restarts the same way. */
static inline bool sl_rec_restartable(const struct sl_rec *r, int cpu, u32 abi)
{
    /* every ABI from 1 up waits for the same go word at slot + 8 (ABI 1 in a routine in the slot, ABI 2 in the previous image's park pad): an image knows its own ABI and the older ones */
    return r->dbg == SL_DBG_PARKED && r->park_abi >= 1 && r->park_abi <= abi && cpu >= 0 && r->park_cpu == (u32)cpu;
}

/* Writes the record at p (SL_REC_SIZE bytes): magic, version, the fields and a CRC. */
void sl_rec_encode(u8 *p, const struct sl_rec *r);
/* true with *r filled when p holds a whole record of this version, or of version 5 to 1, with the right CRC (native is 0 or 1 in a version 6 record) */
bool sl_rec_decode(const u8 *p, struct sl_rec *r);
/* True when the previous image was a debug-hold session: it had a debug core, and only a boot whose hold verdict was DEBUG starts one (a dark boot never does, dbg_prepare) and
 * only that core's monitor can run `sideload image`, which wrote this record. Every record version carries the field (v1 and v2 decode to a state other than NONE for a core). The new
 * image takes the verdict from it instead of racing the host's bus reset in a detection window (dbg_hold.c). */
static inline bool sl_rec_debug_hold(const struct sl_rec *r)
{
    return r->dbg != SL_DBG_NONE;
}
/* What the console says about each field (inline: the MTP driver's object, which check_mtp_quiet.sh holds to an exact list of callees, uses it) */
static inline const char *sl_rec_mtp_name(u32 v)
{
    return v == SL_MTP_NOT_RUN    ? "not started by the previous image"
           : v == SL_MTP_QUIESCED ? "quiesced (RTKit AP and IOP power acknowledged)"
           : v == SL_MTP_AP_ONLY  ? "AP power acknowledged, IOP power not"
           : v == SL_MTP_NO_ACK   ? "no RTKit acknowledgement: the IOP runs with a live session"
           : v == SL_MTP_LIVE     ? "live: the session keeps running, its state is saved"
                                  : "unknown";
}

static inline const char *sl_rec_dbg_name(u32 v)
{
    return v == SL_DBG_NONE             ? "there was none"
           : v == SL_DBG_PARKED         ? "parked in its slot, waiting for the go word"
           : v == SL_DBG_UNCONFIRMED    ? "told to park, no confirmation"
           : v == SL_DBG_STOPPED        ? "stopped by PMGR (does not start again)"
           : v == SL_DBG_PARKED_FOREVER ? "parked without a go word (does not start again)"
                                        : "unknown";
}

#endif
