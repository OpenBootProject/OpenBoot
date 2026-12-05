// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Shared types of the agxkmd core.
//
// Provenance: every hardware constant carries a trailing comment naming its source,
//     /* observation <page>:<line> [PROVEN|INFERRED|UNRESOLVED] */   a fact from the driver notes
//     /* WEB <url> [unaudited] */                           taken from the web, not checked against the observation
// A step whose hardware detail is UNRESOLVED returns AGX_EUNRESOLVED and logs it; it never guesses.
#ifndef AGX_H
#define AGX_H

#include "agx_os.h"

typedef enum agx_status {
    AGX_OK = 0,
    AGX_EINVAL,
    AGX_ETIMEDOUT,
    AGX_EIO,
    AGX_ENOMEM,
    AGX_EUNRESOLVED,
    AGX_EAGAIN, /* a non-waiting attempt found the resource busy (mailbox inbox full, send queue full) */
    AGX_EPOLICY, /* refused by a driver policy switch; not a hardware fact */
} agx_status;

/* per-module state, defined by the module that owns it */
struct agx_mm;
struct agx_uat;
struct agx_rtkit;
struct agx_fwinit;
struct agx_chans;

/* The SAPT fault block as handleSAPTInterrupt reads it: four reads, no write anywhere (
 * [PROVEN at byte level]). status = 0xd24044 (bit 31 = access violation), err_status = 0xd24048, axi_req = 0xd24050, info = 0xd24054
 * (the address/SID decode; macOS does not print it, its bit layout is UNRESOLVED). Latched by agx_irq_read_status. */
struct agx_sapt_fault {
    uint32_t status, err_status, axi_req, info;
};

typedef struct agx_dev {
    agx_os *os;
    uint64_t gfx_base;
    uint64_t gfx_len;
    uint64_t asc_base;
    /* GPU-window offset of the ASC's RVBAR qword (agx_asc_start's precondition, agx_asc_state_read): 0 = AGX_OFF_ASC_GFX_RVBAR (gfx-asc).
     * The role-1 instance (gfx1-asc, agx_bringup.h struct agx_fw1) sets AGX_OFF_ASC_GFX1_REG1. */
    uint32_t asc_rvbar_off;
    /* OUTBOX0_CTRL bit 0 (the hardware enable of the outbox-not-empty line, AIC 2800; agx_asc_mbox.h). Policy, set by the
     * glue before agx_asc_start: 0 = macOS order (enabled by agx_asc_start, before the RTKit handshake), 1 = left clear
     * by agx_asc_start and enabled at the hand-off to the DPC. */
    _Bool asc_outbox_late;
    /* agx_asc_start ran, so bit 0 is this driver's to write. agx_rtkit_rx_disarm clears the bit first and then this flag;
     * the hand-off, the disarm and the ring-overflow gate-off write the bit only while it is set (a teardown after a bring-up that never reached the
     * ASC must not touch the window). Written by agx_asc_start (PASSIVE, before any other user) and inside sync_isr. */
    _Bool asc_started;
    uint32_t chip_id;
    uint32_t chip_subvariant;
    struct agx_uat *uat;
    /* GPU VA bookkeeping (core/agx_mm.h), set by the glue after agx_mm_init; NULL = the ranges that bring-up and agx_rtkit map themselves are
     * not recorded (host tests that do not look at agx_mm). FR2-R1 (T14 review M-1): when set, each of them records its range in the band
     * before it maps it, so no later agx_mm_map picks the same VA. */
    struct agx_mm *mm;
    struct agx_rtkit *rtkit;
    struct agx_fwinit *fw;
    struct agx_chans *chans;
    /* AIC 2465 (SAPT access violation) is fatal: no register write lowers it and macOS panics ( [PROVEN
     * negative, corpus-wide]). The first violation agx_irq_read_status sees is latched here and the source is never claimed again, the
     * device never acked; agx_rtkit_send_kick refuses from then on. Written at DIRQL under the interrupt lock, read at any IRQL. */
    _Bool sapt_fatal;
    struct agx_sapt_fault sapt_fault;
    /* Ruling D-6: zero (the default) makes agx_power_off refuse with AGX_EPOLICY before any register access or delay.
     * No code path sets it; only a deliberate, reviewed change of the glue may. */
    _Bool power_off_allowed;
    /* Task E: set by the EL2 host only for a boot that follows a successful `agxfw stop` in the same monitor session
     * (zero on every other path, and zero for the Windows driver). Effects, each only here: agx_uat_attach keeps an identical ctx record or
     * overwrites an invalidated one (the record a stop removed) instead of refusing it as reserved; agx_uat_ctx_install treats an invalidated
     * record as free; agx_uat_program refuses the never-run full programming path (0xd08000 reading 0) unless restart_uat_full_ok is also set. */
    _Bool restart_boot;
    _Bool restart_uat_full_ok;
    /* detach / attach (agx_attach.h): set by an instance that attached to a running firmware whose earlier host instance removed its user contexts (SPTM remove: valid bit cleared, CPU TLBI by ASID).
     * agx_uat_ctx_install then treats such an invalidated record as free instead of refusing it as foreign. Zero on every other path. */
    _Bool invalid_ctx_rec_free;
    /* S1-B: the EXCLUSIVE end of Windows-owned RAM (the max end of MmGetPhysicalMemoryRanges on the
     * WDDM glue). Every page handed to the firmware (UAT tables, fwinit buffers, dynamic RTKit
     * buffers) must lie below it; agx_winram_dev_check refuses anything else before the firmware
     * pointer / ASC RUN. 0 = not supplied: core checks stay off (host tests, unarmed probes); the
     * WDDM glue refuses an armed StartDevice without the bound, so hardware always runs checked.
     * See core/agx_winram.h. */
    uint64_t winram_top;
    /* PERF.md item 1 (registry RtmZeroNeed, default 0): agx_rnd_prepare zeroes and cleans only the part of the RTM buffer the job's layout uses (plus what earlier jobs used since the last
     * zeroing, agx_rnd_rtm_zero_span) instead of the whole 4 MiB buffer before every render job. 0 = the whole buffer, byte for byte as before */
    _Bool rtm_zero_need;
    /* RTMCAP (registry RtmZeroPass, default 1 = today): 0 = agx_rnd_prepare does not zero (nor clean) the RTM again when this slot's last zeroing already covers the pass (same buffer, same layout need, nothing that
     * could leave the tiler's structures in a state the next pass must not see happened since: agx_rnd_rtm_dirty). Stored inverted so that a zeroed agx_dev is today's behaviour (R8) */
    _Bool rtm_zero_pass_off;
    /* BYSTANDER (log only): 1 = agx_rnd_prepare times its steps and logs PREPSPLIT lines (set with PerfLedger); prep_n counts the prepares */
    uint32_t prep_split;
    uint32_t prep_n;
    /* CHAIN3 (PB_TAG 0 = auto): the tag record 0xf last carried for each HW-buffer ID in THIS image ({S1, context} it was bound with) and the newest tag handed out. The firmware asserts "PBState must be
     * unbind" only for the SAME tag with another S1 / context, so every new binding of an ID gets a tag that no earlier binding of the boot had (a CNTVCT value, strictly above pb_tag_last) */
    struct { uint64_t s1, tag; uint32_t ctx; } pb_tag[128];
    uint64_t pb_tag_last;
    /* CHAIN3 review: registry PbTag (WDDM StartDevice copy): non-zero = that fixed tag for every bind of every instance (rollback to the pre-CHAIN3 bytes: PbTag 1); 0 (default) = the PB_TAG knob decides (auto) */
    uint32_t pb_tag_fixed;
} agx_dev;

#endif
