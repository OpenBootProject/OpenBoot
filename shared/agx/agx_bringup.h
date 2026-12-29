// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The bring-up ladder, steps 1 and 2 (design section 3), as portable code: the order agx_wddm_bring_up used to hold, moved into the
 * core so the host tests run the same sequence the driver runs. The glue fills the inputs, calls agx_bringup_run from StartDevice at
 * PASSIVE_LEVEL (agx_rtkit_boot and agx_rtkit_gfx_init block) and agx_bringup_teardown from StopDevice / a failed StartDevice.
 *
 * Step 1 (armed == 0, registry AgxArmed absent or 0): agx_probe_run and agx_probe_log, then the stop "armed=0" with AGX_EPOLICY. Reads
 * only, no write, no allocation, no delay.
 * Step 2 (armed == 1): the armed order documented at agx_bringup_run. Two invariants the order carries:
 *   - uat->fw_live is set right before agx_asc_start (Ruling D-11): from then on the UAT is grow-only and teardown frees nothing the
 *     firmware may still read;
 *   - everything the firmware reads at its first look is written and cleaned before the ASC starts: the ring table (+0x1a0..+0x1c8 of
 *     the role-0 0x4c0 state block, gap G-2 [PROVEN]), the 12 DataMaster descriptors (+0x20..+0x19f, U-12, VR T-2 [PROVEN]), the log,
 *     trace and statistics slots (+0x1d0..+0x1f8, stop "agx_chan_auxtab"), the devctl and DataMaster ring resets, the 0x2850 block (its
 *     PROVEN constants and the region table), the config block, the e730 / 0x780 cross pointers and init words;
 *   - the fw-regwin gate (plan AU1-3, U-13) has two lines with the same stop name and rule: agx_fwinit_regwin_precheck on the params
 *     right after the probe and before agx_power_on (final-review-2 N-2 option a), and agx_fwinit_regwin_check before agx_rtkit_init and
 *     fw_live (kept fail-closed). Without a nonzero firmware register window (0x2850 +0x8f0, region 17) the first line stops the ladder
 *     with AGX_EUNRESOLVED before any write, allocation or delay (reached stays AGX_BS_PROBE); the second line only fires if region 17
 *     changed in between, and then nothing is live and no ASC register is written;
 *   - the S1-B Windows-owned-RAM bound (agx_dev.winram_top, core/agx_winram.h): installed into uat before agx_uat_init (every UAT table
 *     page passes it, GPTBAT and roots included) and verified over all six firmware buffers by agx_fwinit_alloc before any of them is mapped;
 *     anything at or above the top is refused before the firmware pointer / ASC RUN (the glue refuses an armed start without the bound, so a
 *     zero bound only ever means an unarmed probe or a host test);
 *   - the shared-l2 stop (plan AU4-4, U-13c), right after the fw-regwin pre-check and before agx_power_on: every firmware-visible buffer lives in
 *     the firmware CPU's TTBR1 slot 2 (kext gart ranges 8/9, design round-4 C.1), whose tables hang off the shared L2 page that the firmware
 *     and the SPTM share; nothing is written to that page by an armed run until HWQ-A25 (2) shows its contents and the maintainer allows the write
 *     (params.shl2_write_ok, set only from the registry value AgxHwqA25Shl2Write, absent by default, A8-SWITCH). agx_bringup_shl2_precheck stops the ladder with AGX_EUNRESOLVED before any write,
 *     allocation or delay (reached stays AGX_BS_PROBE), so on hardware the armed ladder ends there (or at fw-regwin before it).
 * Power: agx_power_on is the only PMGR writer here (AFR, GPX, GFX in ApplePMGR's order, plan AU2-4) and writes nothing when iBoot left
 * the domains on; agx_power_off is never called (Ruling D-6). Nothing here touches disp0 or the DCP.
 * What is NOT on this ladder (pure code and decoders written by plan AU1-AU3, not called from an armed path, each with its
 * UNRESOLVED id in openboot-windows-drivers/drivers/gpu/agxkmd/README.md "UNRESOLVED ids after the amendment tasks"): the live-leaf encoder and the FW_MMIO leaf
 * class (U-15), the SPTM unmap invalidate and the secure-unmap MemDesc ring (U-1a, U-1c), the DataMaster channel state, header and push
 * and the barrier record (U-4b, U-4c), the recovery-packet and GPU MMU fault-record decoders and agx_mmu_fault_read (U-16, U-16f), Table D fills (F-10a-D) and
 * agx_fwinit_region17. Armed-path changes of the AU tasks that are NOT on this list: the allowlist (AU1-7), buffer units (AU1-8), the crashlog
 * offer (AU2-2), the type-4 / type-7 event handling in agx_fwring_drain, run from the poll DPC (AU2-3), and the power-on order (AU2-4). map_fw uses the PROVEN per-resource kext classes (agx_fwinit_res_kext, AU4-3, R-VR3-1) and, since AU4-4, slot-2 VAs mapped through the shared L2
 * (behind the shared-l2 stop); an RTKit buffer request is AGX_EUNRESOLVED (no allocation, no reply) while its class is UNRESOLVED (0x3 or 0x1,
 * HWQ-A18 add. 6 item 3 (unk-Q3-r4); struct agx_rtkit.buf_flags, copied from the bring-up input rtkit_buf_flags, registry AgxHwqA18RtkitBufFlags, absent by default, A8-SWITCH). */
#ifndef AGX_BRINGUP_H
#define AGX_BRINGUP_H

#include "agx.h"
#include "agx_chan.h"
#include "agx_fwinit.h"
#include "agx_handoff.h"
#include "agx_logbuf.h"
#include "agx_mm.h"
#include "agx_probe.h"
#include "agx_rtkit.h"
#include "agx_uat.h"

/* The firmware init buffers get slot-2 VAs from agx_fwinit_alloc: range 8 from fw->params.va8_base, range 9 from fw->params.va9_base (0 = the
 * gart record bases AGX_MM_FW8_BASE / AGX_MM_FW9_BASE, agx_mm.h; plan AU4-4). */

/* How far the ladder got; each value means the step and everything before it succeeded. */
enum agx_bstep {
    AGX_BS_NONE,      /* nothing ran */
    AGX_BS_PROBE,     /* agx_probe_run */
    AGX_BS_POWER,     /* agx_power_on */
    AGX_BS_CHIP,      /* dev->chip_id / chip_subvariant decoded */
    AGX_BS_UAT,       /* agx_uat_init + agx_uat_program */
    AGX_BS_ROW,       /* agx_fwinit_select_row */
    AGX_BS_FW_ALLOC,  /* agx_fwinit_gart_build + agx_fwinit_alloc: the fw buffers exist */
    AGX_BS_FW_MAPPED, /* every fw buffer is UAT-mapped (fw_mapped == AGX_FWRES_COUNT) */
    AGX_BS_FW_DATA,   /* init block (0x2850 constants and region table included), rings bound, ring table, DataMaster descriptors and log/trace/statistics slots written, rings reset, first record */
    AGX_BS_HANDOFF,   /* agx_handoff_init + agx_handoff_verify (S1-B2: the KMD-owned two-qword init is a stop, then the pre-ASC magic gate) */
    AGX_BS_LIVE,      /* agx_rtkit_init done and uat->fw_live set: the ASC may run from here on */
    AGX_BS_RTKIT,     /* agx_asc_start + agx_rtkit_boot */
    AGX_BS_READY,     /* agx_rtkit_gfx_init returned (ready word, 0x89 ack) and submission enabled */
};

/* the register window mapping: AGX_FWINIT_REGWIN_LEN (0x21500) rounded up to whole 16 KiB pages */
#define AGX_BRINGUP_REGWIN_MAP_BYTES 0x24000ull
/* the other PIO regions' mappings start here above regwin_fwva (inside gart record 10, driver placement) */
#define AGX_BRINGUP_PIO_VA_OFF 0x100000ull

/* The role-1 firmware (GFX1-BRINGUP-DESIGN.md; armfw1_g17x, iBoot-preloaded on gfx1-asc): b->fw1 boots it next to role 0, as macOS does.
 * NULL (the default) keeps the one-firmware ladder and every block it writes byte-for-byte. Set: fw->params.fw1_present (agx_fwinit.h) is
 * set before the allocation (role-1 init block, state block, power block, 363.3.1 cross-links with the macOS words: role 0 asks GFX1 for
 * GPU power itself), the role-1 init block is mapped like the role-0 one, the region-table entries of agx_fw1_regions are supplied and
 * mapped with the other PIO regions (b->pio_regions), and after role 0's ready word is RECEIVED and before any 0x89 ack: gfx1-asc is
 * started (RVBAR bit 0 required, read at gfx_base + AGX_OFF_ASC_GFX1_REG1 [INFERRED]), RTKit-booted, given the role-1 init word, and its
 * ready word awaited (role 0's outbox is served meanwhile); then 0x89 goes to role 0 and then to role 1 (kext [PROVEN]).
 * dev is filled by the ladder from b->dev; rtkit is the second instance (its RTKit buffers from AGX_RTKIT_BUF_VA_FW1). After READY the
 * caller polls both instances (agx_rtkit_poll(&fw1->dev, ...)). Stops in the role-1 stage are named "gfx1 <step>". */
struct agx_fw1 {
    agx_dev dev;
    struct agx_rtkit rtkit;
    uint64_t rvbar;  /* output: gfx1-asc's RVBAR qword as read before RUN */
    _Bool stage;     /* output: the ladder entered the role-1 stage (gfx1-asc may have been written) */
    _Bool mapped;    /* the role-1 init block is mapped (teardown before live unmaps it) */
};

struct agx_bringup {
    /* inputs, set by the caller */
    agx_dev *dev;
    struct agx_uat *uat;
    struct agx_rtkit *rtkit;
    struct agx_fwinit *fw;
    struct agx_chans *chans;
    struct agx_handoff *handoff; /* pa/size from the platform (0/0 = not described); NULL is the same as not described */
    struct agx_logbuf *logbuf;   /* H2-INIT6 P-LOG: the armed guest-RAM log mirror (core/agx_logbuf.h), NULL = none;
                                    the ladders publish its page PA at handoff+0x10 after the magic pair */
    /* CPU access to a physical page, installed into uat and handoff (agx_uat_attach, agx_handoff_init / agx_handoff_verify); may be NULL */
    void *(*map_phys)(agx_os *os, uint64_t pa, size_t bytes);
    void (*unmap_phys)(agx_os *os, void *va, size_t bytes);
    _Bool armed;            /* registry AgxArmed (glue); 0 = probe only */
    /* A8-SWITCH: the RTKit buffer class (registry AgxHwqA18RtkitBufFlags through agx_switch_rtkit_buf_flags; 0 = UNRESOLVED, the default).
     * agx_bringup_run copies it into rtkit->buf_flags right after agx_rtkit_init, which zeroes struct agx_rtkit. */
    uint32_t rtkit_buf_flags;
    /* The firmware register window (region 17 of the 0x2850 block, U-13): 0 = not supplied, the ladder stops at "fw-regwin" as before
     * (the WDDM glue supplies nothing). Nonzero: a 16 KiB-aligned slot-2 VA inside gart record 10 (AGX_MM_REGWIN_BASE..+SIZE); the ladder
     * then fills region 17 with agx_fwinit_region17(dev->gfx_base, regwin_fwva) (a caller-filled region 17 with another fwva is AGX_EINVAL, stop
     * "fw-regwin input", nothing written), and maps
     * [regwin_fwva, +AGX_BRINGUP_REGWIN_MAP_BYTES) onto the GPU window base with class FW_MMIO right after the firmware buffers (stop
     * "map fw regwin"). The value macOS uses is expected to be AGX_MM_REGWIN_BASE (first fit of an empty record, INFERRED); the EL2
     * bring-up host passes it as an explicit probe input. */
    uint64_t regwin_fwva;
    /* With regwin_fwva: also supply every other PIO region of agx_fw_pio_regions[] that has a size (types 0x1f CHIP_INFO/UAT, 0x22, 0x24,
     * 0x26, 0x27, 0x21, 0x25, 0x28, 0x2a, 0x30, 0x32) as region-table entry [type] {base = GPU window + offset, length = size, count 1,
     * flags 2} with a FW_MMIO mapping, one after the other from regwin_fwva + AGX_BRINGUP_PIO_VA_OFF. Hardware run gpu-real-m1h: the
     * resident RTKit 3514.60.8 image ("SKSM Enabled mode") loads the fwva of entry 0x1f (its copy at 0xfffffc00001098f8) and
     * dereferences it at +0x10, a NULL fault when only entry 17 is supplied. The entry contents other than base/fwva are INFERRED from
     * entry 17's shape. 0 = entry 17 only. */
    _Bool pio_regions;
    /* Task E: optional hook, called for each role right after its ASC RUN (agx_asc_start returned) and before agx_rtkit_boot waits for HELLO; role 0 for gfx-asc, 1 for gfx1-asc.
     * NULL = nothing (the Windows driver, and every EL2 build without AGX_STOP_RTKIT_WAKE). The EL2 host uses it for the RTKit wake word of a restart. */
    void (*pre_hello)(void *ctx, agx_dev *dev, unsigned role);
    void *pre_hello_ctx;
    /* WORK-SUBMISSION-RE.md section 3: NULL = no KSM (unchanged ladder). Set: agx_ksm_alloc(dev, dev->mm, ksm) runs right before
     * agx_fwinit_init_data (stop "agx_ksm_alloc") and its VAs go into fw->params.ksm, so the 0x2850 block carries the KSM fields (only for
     * AGX_INIT_MAGIC_3514_60; any other magic stops at agx_fwinit_init_data with AGX_EUNRESOLVED). Needs dev->mm. Teardown before live
     * frees it (agx_ksm_free). */
    struct agx_ksm *ksm;
    /* the role-1 firmware; NULL = not booted (struct agx_fw1 above) */
    struct agx_fw1 *fw1;
    /* outputs */
    struct agx_probe_result probe;
    struct agx_handoff_info hinfo;
    const agx_fw_row *row;
    enum agx_bstep reached;
    const char *stop;   /* the step that stopped the ladder (a function name, or "armed=0"); NULL after a full run */
    agx_status stop_st; /* its status; AGX_OK after a full run */
    unsigned fw_mapped; /* leading fw->res[] entries mapped into the UAT (teardown unmaps exactly those) */
    _Bool regwin_mapped; /* the register window is mapped at regwin_fwva (teardown unmaps it before live) */
    uint64_t pio_mapped_bytes; /* bytes mapped from regwin_fwva + AGX_BRINGUP_PIO_VA_OFF for the other PIO regions */
    /* the H2-INIT dedicated sequence (agx_bringup_init_probe, the AGX_INIT_PROBE binary only): init_probe_va is the
     * slot-2 VA the sequence linked its probe page at, set the moment the link succeeds (0 = nothing linked, so
     * teardown knows there is no probe leaf to clear); init_probe_held is the successful run's hold flag — the run
     * keeps the TTBAT ctx-0 record, the bounded shared-L2 link and the two handoff magic qwords in place after
     * StartDevice for the external EL2 readback (monitor hwprobe agxmem), and StopDevice/unload teardown returns the
     * shared-L2 page to zero (both fields are cleared by that teardown) */
    uint64_t init_probe_va;
    _Bool init_probe_held;
};

/* Unarmed: agx_probe_run, agx_probe_log, then stop "armed=0" with AGX_EPOLICY (no write). Armed, in order: probe; agx_fwinit_regwin_precheck
 * (stop "fw-regwin", AGX_EUNRESOLVED, logged with the U-13 line, unless fw->params.regions[17] gives a nonzero window; nothing written,
 * allocated or delayed before it, final-review-2 N-2 option a); agx_bringup_shl2_precheck (stop "shared-l2", AGX_EUNRESOLVED, logged
 * "agx_bringup: stopped at shared-l2 (AGX_EUNRESOLVED ...)", unless fw->params.shl2_pa is a nonzero 16 KiB-aligned PA, fw->params.shl2_size is
 * 0x4000 and fw->params.shl2_write_ok is set; nothing written, allocated or delayed before it, plan AU4-4, A8-SWITCH); agx_power_on; chip
 * decode (agx_chip_decode of the probe's CHIP_INFO_0 if the GFX domain was on, else one read of CHIP_INFO_0 after power-on); agx_uat_init
 * + map_phys/unmap_phys hooks + the shared-L2 view (uat->shl2 = map_phys(params.shl2_pa, 16 KiB), uat->shl2_pa; stop "shared-l2 view",
 * AGX_ENOMEM, when there is no map_phys hook or it fails) + agx_uat_program; agx_fwinit_select_row; agx_fwinit_gart_build; agx_fwinit_alloc
 * (slot-2 VAs, kext gart ranges 8 and 9); map every fw buffer (each with its kext class from agx_fwinit_res_kext, AU4-3, through the shared L2,
 * AU4-4); agx_fwinit_init_data; agx_chan_init_fw; agx_chan_ringtab_from_fw + agx_chan_ringtab_write into the CPU va of
 * table-1 entry 21 + agx_chan_devctl_reset(fresh=1) + agx_chan_dm_reset + agx_chan_dm_desc_from_chans + agx_chan_dm_desc_write (stop
 * "agx_chan_dm_desc") + agx_chan_auxtab_from_fw + agx_chan_auxtab_write (stop "agx_chan_auxtab", state +0x1d0..+0x1f8) + agx_dcache_clean of the state block, the 12 DataMaster and both devctl ring headers; agx_fwinit_prepare_boot;
 * the handoff pair (S1-B2, owner direction 2026-11-16): agx_handoff_init writes exactly the two proven magic qwords at +0x00/+0x08 into
 * the described region (undescribed = stop "agx_handoff_init", AGX_EUNRESOLVED: a non-Apple boot must describe the region, RTB-FW:811; the
 * two qwords must read zero or already be the documented idempotent same-value pair, else AGX_EUNRESOLVED with nothing written) and
 * agx_handoff_verify (the +0x08 magic read-back) is the pre-ASC gate (stop "agx_handoff_verify", AGX_EIO on a mismatch); no other byte of
 * the region is ever written; agx_fwinit_regwin_check (the second, fail-closed fw-regwin line: stop "fw-regwin", AGX_EUNRESOLVED, logged with the U-13 line, unless fw->params.regions[17]
 * still gives a nonzero window at 0x2850 +0x8f0; the glue supplies none, no override, Ruling unk-verify-r1; agx_fwinit_region17 builds the M5
 * descriptor but nothing calls it, because the fwva, a mapping with a decided leaf, is U-13 / U-15); agx_rtkit_init; rtkit->buf_flags =
 * b->rtkit_buf_flags (A8-SWITCH); uat->fw_live = 1; agx_asc_start; agx_rtkit_boot;
 * agx_rtkit_gfx_init(agx_fwinit_block_gpu_va(fw)); chans->submission_enabled = 1 (D 18.4).
 * Every failure records stop/stop_st, logs "bring-up stopped at %s: %d" and returns that status. AGX_EINVAL (stop "agx_bringup_run",
 * nothing touched) for a NULL b / dev / dev->os, or, armed, a NULL uat / rtkit / fw / chans. PASSIVE_LEVEL. */
agx_status agx_bringup_run(struct agx_bringup *b);
/* A ladder that went live (uat->fw_live set, armed or not afterwards) runs again only on new structs after adapter removal (D-11): a
 * second run on the same structs returns AGX_EPOLICY, stop "fw_live", with no register access and no allocation. */

/* Reverse as far as reached: agx_rtkit_rx_disarm; agx_chan_fini; if !uat->fw_live: unmap the fw buffers that were mapped and
 * agx_fwinit_free, then (plan AU4-4) agx_uat_shl2_unlink_all (the shared-L2 entries the driver linked go back to zero, so the page never names an
 * L3 page the glue frees later) and unmap_phys of the shared-L2 view; else log "agx: firmware live, buffers kept (Ruling D-11)" and free,
 * unlink and unmap nothing. Never calls agx_power_off (Ruling D-6).
 * The H2-INIT dedicated sequence (init_probe_va != 0): teardown first clears the probe leaf (agx_uat_unmap of
 * init_probe_va; agx_uat_shl2_unlink_all forgets the L3 pages, so the leaf must go before it), then unlinks exactly as
 * above, and when init_probe_held is set reads every shared-L2 entry back and logs the zero restore as the cleanup
 * witness (a non-zero/foreign entry is logged factually, left as it is). The probe page and the UAT tables stay with
 * the glue: its pre-live free-all releases them after this call. Both init-probe fields are cleared here.
 * The UAT tables themselves (agx_uat_init, the L3 pages included) have no free entry point and stay with the glue. Safe on a b that never ran. */
void agx_bringup_teardown(struct agx_bringup *b);

/* The dedicated H2-INIT sequence (owner init-test consent 2026-11-16, S1-B2; called only from the AGX_INIT_PROBE build of the WDDM
 * glue, never from agx_bringup_run — check_init_probe_gated.sh pins that). It exercises the driver-owned init over the H1B-MEM2
 * zero state and stops long before the firmware: read-only probe; the shared-l2 params pre-check (with the consent the glue
 * supplies); agx_power_on (no write when iBoot left the domains on); chip decode; agx_uat_init + the shared-L2 view;
 * agx_uat_program (on this hardware the existing agx_uat_attach: only the 16-byte ctx-0 record in iBoot's zero GPTBAT page and the one
 * proven invalidate); one bounded shared-L2 link of a driver-owned probe page through the existing slot-2 builder (agx_uat_map ->
 * slot2_map -> agx_uat_shl2_link: a zero entry only); agx_handoff_init + agx_handoff_verify (the two magic qwords). ASC CPU_CONTROL is
 * read before anything is written and again after the last write: any nonzero value is a stop ("cpu-control-before" /
 * "cpu-control-after", AGX_EPOLICY). A SUCCESSFUL run then HOLDS the state instead of reversing it (owner direction
 * 2026-11-16, the H2-INIT gate): the TTBAT ctx-0 record, the bounded shared-L2 link and the two handoff magic qwords
 * stay in place after StartDevice returns, with init_probe_va/init_probe_held recording the hold, so the run's external
 * EL2 readback (monitor `hwprobe agxstat`, then `hwprobe agxmem`) witnesses them byte-for-byte; nothing is unlinked or
 * unmapped on this path. The cleanup is StopDevice/unload: agx_bringup_teardown clears the probe leaf, unlinks the
 * descriptor with agx_uat_shl2_unlink_all, reads every shared-L2 entry back (all must be zero; a foreign/non-zero entry
 * is logged factually and left as it is) and unmaps the view, so a failed run and an unload both return the page to the
 * byte-identical zero state H1B-MEM2 captured (or stop with the exact foreign entry logged). What it never does: no
 * agx_fwinit_alloc, no firmware data, no agx_rtkit_init / agx_rtkit_boot, no agx_asc_start — no ASC register is written at all and
 * fw_live stays 0. The region-17 / RTKit-buffer gates of the armed ladder are deliberately absent: this sequence answers the init
 * question before the maintainer's HWQ-A18 capture. Every step is logged with its write/read-back witnesses; the held state is
 * logged with the descriptor/leaf values the EL2 walk must read back. Failures record stop/stop_st exactly like the ladder;
 * on a failure that left the shared-L2 view mapped the caller's agx_bringup_teardown releases it (probe leaf, unlink and
 * unmap), so a failed run still returns the page to zero or stops with the exact foreign entry logged. AGX_EINVAL (stop
 * "agx_bringup_init_probe") for NULL / missing inputs; AGX_EPOLICY (stop "fw_live") on a ladder that went live. PASSIVE_LEVEL. */
agx_status agx_bringup_init_probe(struct agx_bringup *b);

/* The "shared-l2" pre-check (plan AU4-4, U-13c) on the params alone: AGX_OK only when p->shl2_pa is nonzero and 16 KiB aligned, p->shl2_size
 * is exactly 0x4000 (A8-SWITCH, AU4-4 review L-2: the size the SPTM requires, design round-4 A.2 [PROVEN], and the size bring-up maps) and
 * p->shl2_write_ok is set (an maintainer decision after HWQ-A25 (2); false by default, set only from the registry value AgxHwqA25Shl2Write);
 * AGX_EUNRESOLVED otherwise; AGX_EINVAL for NULL. Pure. */
agx_status agx_bringup_shl2_precheck(const agx_fwinit_params *p);

/* A8-SWITCH (final-review-4 L-3; design.md "Design note A8-SWITCH" (a)): the two owner switches past AgxArmed. The glue reads each as a
 * REG_DWORD of the device's driver key at StartDevice, right after AgxArmed and before agx_bringup_run, and passes the read status
 * (agx_os_wdm_read_dword: AGX_OK with 0 when absent) and the value here. Neither INF names them, so both are absent, and off, by default. Each
 * is named after the hw-queue entry that must be answered before the maintainer may set it. Pure. */
#define AGX_SWITCH_SHL2_WRITE_NAME      "AgxHwqA25Shl2Write"     /* -> fw.params.shl2_write_ok; HWQ-A25 read (2) with addenda 1 and 2 */
#define AGX_SWITCH_RTKIT_BUF_FLAGS_NAME "AgxHwqA18RtkitBufFlags" /* -> struct agx_bringup.rtkit_buf_flags; HWQ-A18 addendum 6 item 3 (unk-Q3-r4) */
/* true only for read_st == AGX_OK and value == 1 */
_Bool agx_switch_shl2_write_ok(agx_status read_st, uint32_t value);
/* 0x3 only for read_st == AGX_OK and value == 3 (flags 0x3 = AGX_UAT_CLASS_SHARED_RW); 0 (UNRESOLVED) for everything else, 0x1 included: the
 * other candidate of HWQ-A18 addendum 6 item 3 (unk-Q3-r4) has no leaf class in this driver, so that answer needs a code change, not a switch */
uint32_t agx_switch_rtkit_buf_flags(agx_status read_st, uint32_t value);

#endif
