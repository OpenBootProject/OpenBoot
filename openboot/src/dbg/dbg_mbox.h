/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Mailbox layout (spec 5.9) at DBG_REGION_BASE + DBG_MBOX_OFF, WB on both cores. */

#ifndef DBG_MBOX_H
#define DBG_MBOX_H

#include "dbg/dbg_config.h"
#include "types.h"

#define DBG_MBOX_MAGIC   0x31584f424d474244ULL /* "DBGMBOX1" */
#define DBG_RC_TRIG_TYPEC 0 /* a Type-C re-attach (usb_reconnect_core.c usb_reconnect_port); the zeroed default */
#define DBG_RC_TRIG_VDM   1 /* the debug-USB VDM in hpm0 reg 0x4d (usb_reconnect_vdm): no live-session decline */
#define DBG_MBOX_VERSION 3                     /* 2: el2_status, 3: fb_shadow, fbconv (zc_fb, zc_state were appended in 3), input_status appended in 3 */

enum {
    DBG_STAGE_BOOT,
    DBG_STAGE_MAINLOOP,
    DBG_STAGE_LAUNCHING,
    DBG_STAGE_IN_UEFI,
    DBG_STAGE_PARKED,
};
enum { DBG_STATE_NONE, DBG_STATE_STARTED, DBG_STATE_RUNNING, DBG_STATE_RESTARTING, DBG_STATE_HALTED };
/* What the main core asks of the debug core in sl_handover (the handover of the machine to a new image, dbg_core.c): QUIESCE: send what is
 * owed, halt the USB controller and answer DBG_STATE_HALTED; GO: jump to the park routine in the slot (dbg_park.h); ABORT: the handover
 * is off, bring the USB link back and carry on; PROBE (halted only, appended): fetch the probe pair in the slot with the MMU off and come back,
 * answer in park_probe (DBG_PROBE_*), stay halted. */
enum { DBG_HO_NONE, DBG_HO_QUIESCE, DBG_HO_GO, DBG_HO_ABORT, DBG_HO_PROBE };
/* park_probe: NONE: not asked or not answered yet; RAN: the pair ran with the MMU off; FAULT: the fetch faulted (park_probe_esr/far say how), the core is still in its runtime */
enum { DBG_PROBE_NONE, DBG_PROBE_RAN, DBG_PROBE_FAULT };
enum { DBG_CTX_NONE, DBG_CTX_CHECKPOINT, DBG_CTX_FAULT };
/* sl_vstate, the verification of the sideload window by the debug core (dbg_sideload.h struct dbg_sideload_scan): NONE: nothing was asked (no window); ASK: the
 * main core has put a candidate block into sl_base, sl_size and wants every page of it proved writable by the core that will write it; DONE: the debug core
 * has answered, sl_base and sl_size are the longest run of pages that passed (0, 0: none) and sl_vpages, sl_vbad, sl_vfirst and sl_vesr say what it saw. */
enum { DBG_SLV_NONE, DBG_SLV_ASK, DBG_SLV_DONE };
/* Pages the debug core probes per pass of its loop: a 64 MiB block is 4096 pages, so eight passes, a fraction of a millisecond each */
#define DBG_SLV_PAGES_PER_PASS 512

struct dbg_ctx {
    u64 x[31], sp, pc;
    u32 cpsr, kind;
    u64 esr, far, elr, spsr, t;
};

struct dbg_dram_range {
    u64 base, size;
};

struct dbg_cfg {
    u64 drd_base, pipehandler_base, atc_base, dart_base;
    u32 dart_sid, dart_type;
    u64 iova_base;
    u32 dbg_cpu, debug_port;
    u64 dbg_mpidr;
    struct dbg_dram_range dram[4];
    u32 n_dram, chip_id;
    u64 fb_base, fb_stride, fb_width, fb_height, fb_depth;
    u64 image_base, image_size, heap_base, heap_size, lifeline_base, el2diag_base;
    u64 wdt_bank0, wdt_bank2, wdt_bank3;
    u32 wdt_version, wdt_irq;
    char build_id[64];
    u32 boot_args_len;
    u8 boot_args[1024];
    u32 ncpus, boot_cpu;
    u64 cpu_mpidr[32];
    u8 dark; /* hold verdict DARK (hold_decide.h): the debug core never sets RUN_STOP, the port stays dark */
    u8 native_only; /* NATIVE_KIS: the previous image left the port in native KIS mode (sideload record native=1): no PHY, DART or dwc3 set up or touched, the monitor serves the FIFO only */
};

/* Flags above the mode in a uefi prepare/launch request's arg[5] (the mode is the low byte); uefi_launch.h's
 * UEFI_FLAG_* are the same bits. */
#define DBG_UEFI_FLAG_ZC_OFF (1ULL << 8)
#define DBG_UEFI_FLAG_SECBOOT (1ULL << 9) /* the one-shot Secure Boot boot (ob.secureboot=on|1), consumed with the handoff */

#define DOCKCH_TRACE 256
/* MON_DOCKCHANNEL's evidence for the main core's `dockch:` lines (dockch_diag_core.h), written by the debug core: the raw words read from the RX data register with the count register read
 * just before each (a ring of DOCKCH_TRACE, trace_n counts all), and the last packet the stub finished receiving (pkt_seq counts them, pkt_cmd its first 31 bytes). */
struct dockch_shared {
    u32 trace_n, pkt_seq, pkt_len, pkt_ok;
    char pkt_cmd[32];
    u32 trace_raw[DOCKCH_TRACE];
    u16 trace_cnt[DOCKCH_TRACE];
};

struct dbg_mbox {
    u64 magic;
    u32 version, _pad0;
    struct dbg_cfg cfg;
    u64 main_hb;
    u32 main_stage;
    u32 main_ctx_seq;
    struct dbg_ctx main_ctx;
    u32 req_seq, req_cmd;
    u64 req_arg[6];
    char req_text[128];
    u32 rsp_seq;
    s32 rsp_status;
    u64 rsp_ret[2];
    char rsp_text[2048];
    u64 dbg_hb;
    u32 dbg_state, host_sessions;
    u64 el2_status; /* the address of the EL2 layer's struct el2_status, 0 until a guest is launched (main core writes) */
    /* The GOP shadow (fbconv). The main core writes fb_shadow before the UEFI jump (0: no conversion);
     * the debug core converts it into cfg.fb_base and writes the counters: frame times, and the slowest one-pass
     * slice, the converter's cost to the USB poll. */
    u64 fb_shadow;
    u64 fbconv_frames;
    u32 fbconv_last_ms, fbconv_max_ms;
    u32 fbconv_slice_max_us;
    /* The zero-copy GOP (dcp_zc). The main core writes zc_fb, the BGRA buffer the display coprocessor scans, and
     * zc_state 1 before the UEFI jump; 0, 0 when the converter or the iBoot surface draws the GOP. The version
     * stays 3: a reader that does not know these fields never read past fbconv. */
    u64 zc_fb;
    u32 zc_state;
    u64 input_status; /* the address of struct input_status (input_status.h), 0 until the launch settles MTP (main core writes) */
    /* The per-vCPU summary rows of the EL2 layer (el2_vcpu_sum.h): the address of an array of el2_vcpu_count rows in the main image's .bss,
     * 0 until a guest is launched (main core writes, the address first and the count last). The rows are seqlocks, read without a lock. */
    u64 el2_vcpus;
    u32 el2_vcpu_count;
    /* The per-vCPU register blocks of `monitor el2regs` (el2_vcpu_regs.h): el2_vcpu_count blocks, seqlocks, set with el2_vcpus. */
    u64 el2_vregs;
    u64 vinput; /* the address of struct vinput_page (vinput_page.h), 0 until the EL1 launch prepares the virtual xHCI (main core writes) */
    /* The S1 record of the internal disk bring-up (nvme_s1.h struct nvme_status), 0 until the bring-up starts (main core writes before any field). */
    u64 nvme_status;
    /* struct el2_usbpt_stat (el2_usbpt.h) of the USB passthrough, 0 until the table is built (main core writes, USBPT=1 builds only). */
    u64 usbpt_stat;
    /* The executable pool (memory.c mmu_exec_pool): where the host puts code that `call` runs at EL2; 0, 0 when there is none (main core writes them). */
    u64 exec_pool, exec_pool_size;
    /* struct fd_embed_state (fd_embed.h): where the firmware FD of this boot came from, 0 until fd_embed_stage has run (main core writes). */
    u64 fd_state;
    /* 1 once the guest did PSCI SYSTEM_OFF: EL2 parked it on the "Windows has shut down" panel (el2_fail_panel.c, written by the core that took the hvc);
     * `ms` prints it as off=. 0 for a guest that runs, never ran or died by a fatal (that one is `fault`/PARKED). */
    u32 guest_off;
    /* The handover request (DBG_HO_*): the main core writes it, the debug core reads it every pass. Fills the pad after guest_off. */
    u32 sl_handover;
    /* The sideload window (sideload.h): the one block of DRAM the host's TADFU PAWs may write, a main-core heap block taken before the
     * debug core starts. 0, 0: none, every PAW is refused (main core writes both before dbg_prepare starts the core). */
    u64 sl_base, sl_size;
    /* 1 while the main core is idle for the debug loop: its boot-time bring-up (usb-drd2, MTP, the menu decision and first paint) is through and no later bring-up runs
 * (sideload_gate.h). The TADFU target answers its doorbell only then (dbg_sideload.h DBG_TADFU_GATE). Main core writes. */
    u32 sl_ready;
    /* The address of the main image's console verbose mask (log_verbose.h, one u32), 0 until dbg_prepare has set it (main core writes it before the core starts).
     * `log verbose` reads and writes the word there; the main core's drivers read it as a plain global. */
    u64 log_verbose;
    /* The verification of the window (DBG_SLV_*): the main core writes sl_base and sl_size, then sl_vstate = DBG_SLV_ASK; the debug core probes the block and
     * answers in sl_base, sl_size and these, then sl_vstate = DBG_SLV_DONE. sl_vbad pages failed of sl_vpages probed; the first is sl_vfirst, with ESR_EL2 sl_vesr. */
    u32 sl_vstate;
    u32 sl_vpages, sl_vbad;
    u64 sl_vfirst, sl_vesr;
    /* The reconnect after a Type-C re-attach (usb_reconnect_core.c decides, dwc3_reconnect does it on the debug core). The main core writes usb_rc_resets (the debug link's
     * bus-reset count at the attach), then bumps usb_rc_req (release), and only when usb_rc_req == usb_rc_done. The debug core, every pass, runs dwc3_reconnect for a request
     * it has not answered, writes usb_rc_result (DWC3_RECONN_*), then usb_rc_done = usb_rc_req (release). The main core never touches the controller. */
    u32 usb_rc_req, usb_rc_resets, usb_rc_done, usb_rc_result;
    /* Who asked for the reconnect in usb_rc_req (DBG_RC_TRIG_*), written by the main core before it bumps usb_rc_req; appended last so that no offset above moves. */
    u32 usb_rc_trig;
    /* MON_DOCKCHANNEL (dbg_dockch.h), appended last like the fields above it: the dockchannel-uart node's reg[0] base for the debug core's monitor transport (0: none; the main
     * core writes it before the core starts) and the token that keeps the console's writes and the stub's replies apart on its TX FIFO (DOCKCH_LOCK_*). */
    u64 dockch_base;
    u32 dockch_lock;
    /* what the debug core's FIFO transport has done, for the main core's once-a-second `dockch:` line (dockch_diag_core.h): passes of its loop, bytes taken from RX and written to TX,
     * passes that found the lock busy, replies cut by the console, and the last eight RX bytes (the newest in the low byte) */
    u32 dockch_passes, dockch_rx, dockch_tx, dockch_busy, dockch_lost;
    u64 dockch_last;
    struct dockch_shared dockch;
    /* NATIVE_KIS (native_kis_core.h, dbg_native.c), appended last, in every build. The main core posts what it saw on hpm0 reg 0x4d: native_ev (a mask, native_ev_bit of each
     * pending event, OR-ed on post) first, then native_ev_seq bumped once per event (release); the debug core takes the whole mask with an exchange to 0 (acquire). The debug core writes the rest: its enum native_state, the publish and failure
     * counts, the last dbg_rsmdart_* rc and the mapping (phys, len). native_launch_req is the main core's ask for the withdraw before a launch, native_launch_ack the debug core's answer.
     * native_latched mirrors struct native_kis.latched for the main core's usb_link_view.native; native_why (enum native_why) says who withdrew a window, for the console line the main core
     * prints from these fields (native_kis.c). */
    u32 native_ev_seq;
    u32 native_ev;
    u32 native_state;
    u32 native_publishes, native_fails;
    s32 native_rc;
    u64 native_phys, native_len;
    u32 native_launch_req, native_launch_ack;
    u32 native_latched;
    u32 native_why;
    /* the console bytes the main core dropped on a full dockchannel TX FIFO (dockch_tx_admit), for `info` and `native` */
    u32 con_drop;
    /* obhid's debug test input (docs/obhid-debug.md sections 1-2; P:T16). The version stays 3 like the earlier appends. Present in every
     * build so that the layout never depends on a build switch; in a release build nothing writes them and they stay 0.
     * host_attached: 1 while a host session is configured, 0 after it went away (the debug core writes, session_reset in dbg_core.c).
     * obhid_test: the guest physical address of obhid's shared page (struct obhid_dbg_page), 0 when none is registered; written only by
     * el2_obhid_test_hvc (el2_obhid.c) on the guest vCPU of the registration hypercall, with one aligned 8-byte store. The region is
     * zeroed at dbg_prepare, so every boot starts unregistered. */
    u32 host_attached;
    u64 obhid_test;
    /* struct cpuperf_status (cpuperf_status.h) of the CPU performance guard, 0 until the boot core has filled it (main core writes, CPUPERF_GUARD=1
     * builds only). A seqlock, read without a lock by `monitor cpuperf`. */
    u64 cpuperf_status;
    /* G-TS (cpuperf_gts_host.h), appended last. gts_enable is the sweep switch: `cpuperf gts on|off` writes it from the debug core, dbg_prepare starts it at 1 in a CPUPERF_GTS_AUTO
     * image, and the producer reads it on whichever core hosts the sweep. gts_host says who ran the latest round (DBG_GTS_HOST_*), written by the producer after each published round.
     * Both stay 0 in a build without CPUPERF_TSENS. */
    u32 gts_enable;
    u32 gts_host;
    /* the EL2 tick's WDT re-disarms (wdt_tick_check, tick-hosted images), written by any vCPU; reserved keeps the size a multiple of 8 */
    u32 wdt_redisarm_tick;
    u32 reserved_t1;
    /* all-cores plan T5 (appended last, every build): el2_lat (el2_lat.h), the address of EL2_LAT_ROWS rows of tick-work and vtimer latency counters in the main image's .bss, 0 until a
     * guest is launched (main core writes); cpuperf_bias_req / cpuperf_bias_seq: TEST ONLY (CPUPERF_RAISE builds), `cpuperf bias` of the debug core once the main core is the guest
     * (it cannot serve the main-core command): the debug core stores the request, then bumps the sequence (release); the tick host takes it when the sequence moves (acquire). */
    u64 el2_lat;
    s32 cpuperf_bias_req;
    u32 cpuperf_bias_seq;
    /* dbgcore=give (appended last, every build): the debug core publishes its session's recorded SError (VARS->serror_seen, dbg_core.c) here BEFORE it answers
     * DBG_STATE_HALTED for the park; the give reads it (smp_dbg_give_check's serror input) and refuses before the park, because the restarted core unmasks A in
     * exception_initialize and would take a pending SError and reboot. The version stays 3 like the earlier appends: a reader that does not know this field never read past
     * cpuperf_bias_seq. 0 when no monitor recorded one. */
    u32 serror_seen;
    /* Guard test requests (cpuperf_greq.h), appended after serror_seen (last): `cpuperf bias` and `cpuperf unlatch` while the main core serves no command (a running guest). guard_req is written by the
     * debug core, guard_ack by the guard's host (the EL2 service core, or the tick host's step holder); one aligned 64-bit store each. 0 in a build without CPUPERF_RAISE. */
    u64 guard_req;
    u64 guard_ack;
    /* The park probe (DBG_HO_PROBE, appended after guard_ack, last): the main core clears park_probe and asks, the debug core fills esr/far, then park_probe (release). */
    u32 park_probe;
    u32 park_probe_pad;
    u64 park_probe_esr, park_probe_far;
    /* How the probe and the go park the core (main core writes before DBG_HO_PROBE): 1 = the park pad in the image text (DBG_PARK_ABI 2), 0 = the routine in the slot */
    u32 park_pad;
    u32 park_pad_rsvd;
    /* struct el2_prof (el2_prof.h) of the sampling profiler, appended last, every build: 0 in an image without OB_PROF or until uefi_prepare reserved its ring
     * (main core writes). `monitor prof` reads and arms it. */
    u64 el2_prof;
    /* struct wlan_boot_log (wlan_boot.h), appended last: the text and counters of the N1 boot and of the guest's ECAM window, 0 in an image without
     * WLAN_BOOT or until the launch reserved it (main core writes). `monitor wlanpt` reads it. */
    u64 wlan_log;
    /* struct vgic (vgic.h), the EL2 layer's GIC model, appended last, every build: 0 until a guest is launched (main core writes). `monitor vgic` reads it
     * without the vGIC lock: one interrupt's state bytes and the counters, never a pointer. */
    u64 el2_vgic;
    /* KD_VUART (kdvuart.h): the address of struct kdv_page, the guest's debug UART rings; 0 until the EL1 launch prepares it (main core writes, appended last, every build). */
    u64 kd_vuart;
    /* The hold's one-line record (dbg_hold_summary, src/dbg_hold.c), copied by dbg_prepare after the region is cleared and shown by `info` (appended last, every build; 200 bytes, NUL terminated, empty until copied). */
    char hold_line[200];
    /* The hold's cfg and diag lines (dbg_hold_log, newline separated), copied by dbg_prepare next to hold_line: the lifeline ring laps them; OBLink replays them after the [hold] line (appended last, every build). */
    char hold_log[3072];
    /* struct smct_page (smc_telem.h) of the SMC telemetry sampler, appended last, every build: 0 in an image without SMC_TELEM or until the launch prepared it (main core
     * writes). A seqlock, read without a lock by `monitor power`. */
    u64 smc_telem;
    /* struct floor_lease (floor_lease.h) of the GPU clock-floor lease, appended last, every build: 0 without SMC_TELEM (main core writes). `monitor power` reads it. */
    u64 floor_lease;
};

#define DBG_GTS_HOST_NONE 0u /* the sweep has not started */
#define DBG_GTS_HOST_SVC 1u  /* the latest round ran on a core other than the boot core: the EL2 service core (cpuperf_svc_hook), or a vCPU's CNTHP tick (cpuperf_tick_hook) */
#define DBG_GTS_HOST_MAIN 2u /* the latest round ran on the boot core (cpuperf_probe_ui_tick: hold, menu, probe) */
#define DBG_GTS_HOST_TICK 3u /* the latest round ran inside el2_work_tick, a vCPU's CNTHP tick (a tick-host image after the launch; el2_work_gts_host) */

_Static_assert(sizeof(struct dbg_mbox) <= 0x4000, "mailbox page");

/* A host write [addr, addr + len) is refused when it overlaps the executable pool without lying wholly inside it: that is a payload that does not fit
 * (its tail would overwrite the heap data next to the pool) or a write that runs into the pool from below. No pool (size 0): nothing is bounded. */
static inline bool dbg_exec_pool_write_ok(u64 pool, u64 size, u64 addr, u64 len)
{
    u64 end = addr + len, pool_end = pool + size;

    if (!size || !len)
        return true;
    if (end < addr) /* wraps */
        return false;
    if (end <= pool || addr >= pool_end)
        return true;
    return addr >= pool && end <= pool_end;
}

/*
 * One request slot (DC-14). The debug side clears req_seq, writes the args, then req_seq (release);
 * the main side reads req_seq (acquire; 0 means a post is in progress), the args, and req_seq again:
 * a change means the slot was reposted under the copy and the copy is dropped. It then runs the
 * command, writes the rsp_* fields, then rsp_seq (release). Sequence numbers only grow, so a reply
 * for a request that timed out or was cancelled never matches the next one.
 */
enum dbg_cmd {
    DBG_CMD_NONE,
    DBG_CMD_LOG_CLEAR,
    DBG_CMD_LOG_SYNC,
    DBG_CMD_UEFI_PREPARE,
    DBG_CMD_UEFI_LAUNCH,
    DBG_CMD_CALL,
    DBG_CMD_ALLOC,
    DBG_CMD_FREE,
    DBG_CMD_SMP_START,
    DBG_CMD_TEST_HANG,
    DBG_CMD_TEST_FAULT,
    DBG_CMD_USB2_START,
    DBG_CMD_USB2_TICK,
    DBG_CMD_SYSREGS,
    DBG_CMD_EL1PROBE,
    DBG_CMD_EL1PROBE_RESET,
    DBG_CMD_EL1PROBE_HACR,
    DBG_CMD_ICHPROBE,
    DBG_CMD_ICHPROBE_SMP,
    DBG_CMD_CPUSCAN,
    DBG_CMD_CPUSCAN_PROD,
    DBG_CMD_NVRAM,
    DBG_CMD_BOOTVOL,
    DBG_CMD_ALTBOOT,
    DBG_CMD_OBSET,
    DBG_CMD_BOOT_AUTO,
    DBG_CMD_SIDELOAD_FD,    /* arg: addr, len, SL_* flags, expected crc32 (0: none); arg[5]: the UEFI_FLAG_* of the launch */
    DBG_CMD_SIDELOAD_IMAGE, /* arg: addr, len, SL_* flags, expected crc32 (0: none) */
    DBG_CMD_PMU_ERRCOUNT,   /* no args: the PMU boot-error counter as it reads now (read only) */
    DBG_CMD_HPM,            /* no args: hpm0's status, mode, data status and power state and the arm counters (read only) */
    DBG_CMD_HPM_VDM,        /* no args: hpm0's received-VDM registers 0x4f 0x4d 0x4e 0x14 0x03 0x1a, raw and decoded (read only) */
    DBG_CMD_CPUPERF_RAISE,  /* arg: cluster, idx (CPUPERF_RAISE=1 builds): one volatile PSC request behind the thermal guard (cpuperf_raise.h) */
    DBG_CMD_CPUPERF_START,  /* no args (SMC_PROBE_UI=1 builds): release the probe stage's one-time SMC session adoption, key walk and guard host */
    DBG_CMD_CPUPERF_APSC_OFF, /* arg[0]: cluster (CPUPERF_RAISE=1 builds): set PSC bit 23 (APSC off), behind the thermal guard (cpuperf_raise.h) */
    DBG_CMD_CPUPERF_APSC_ON,  /* arg[0]: cluster (CPUPERF_RAISE=1 builds): clear PSC bit 23 (APSC on, the boot state) */
    DBG_CMD_CPUPERF_UNLATCH,  /* no args (CPUPERF_RAISE=1 builds): clear the guard's HARD latch when all three clusters are fresh and t_eff is below PASSIVE */
    DBG_CMD_CPUPERF_FANS_AUTO,  /* no args (CPUPERF_FANS=1 builds): the default mode: the SMC owns the fans (md=0), only the emergency override can take them */
    DBG_CMD_CPUPERF_FANS_CURVE, /* no args (CPUPERF_FANS=1 builds): manual from the first temperature on, temperature curve with slew */
    DBG_CMD_CPUPERF_FANS_MAX,   /* no args (CPUPERF_FANS=1 builds): both fans at Mx */
    DBG_CMD_CPUPERF_SMC_READ,  /* text: <key> (CPUPERF_SMC_POKE=1 builds): read one SMC key through the guard's engine, read-only */
    DBG_CMD_CPUPERF_SMC_WRITE, /* removed 2026-11-14 (the only SMC writer is fanctl); the value stays reserved so no later command moves */
    DBG_CMD_CPUPERF_SMC_FEED,  /* removed 2026-11-14 (the zETM/SMB feed was disproved); the value stays reserved */
    DBG_CMD_CPUPERF_BIAS,   /* arg[0]: a signed offset in milli-C, as an s64 (CPUPERF_RAISE=1 builds): TEST ONLY, added to every guard reading */
    DBG_CMD_CPUPERF_FANS_HYBRID, /* no args (CPUPERF_FANS=1 builds): manual test mode: SMC auto until hot, then the curve (appended after BIAS: no command value moves) */
    DBG_CMD_PMP_M5B_START, /* no args (PMP_M5B=1, non-RELEASE builds): the main-core half of `pmp-m5b` — dart adopt,
                            * rtkit_boot_bounded, witnesses (src/soc/t6050/pmp_m5b_main.c); appended last: no command value moves */
    DBG_CMD_PMP_M5C_START, /* no args (PMP_M5C=1, non-RELEASE builds): the main-core half of `pmp-m5c` — the M5B
                            * preparation, endpoint 0x20 start, the ApplePMPv2 pump and the PTD witnesses
                            * (src/soc/t6050/pmp_m5c.c); appended last: no command value moves */
    DBG_CMD_TSOH2A, /* no args (TSO_GUEST=1 builds): the H2a read-only per-core D0 probe before any guest launch (tso_h2a.h); appended: no command value moves */
    DBG_CMD_ACTLR_TRY, /* no args (TSO_GUEST=1 builds): the transient H2 ACTLR write-and-restore attempt on the serving core's EL2 bank (tso_actlr_try.h); appended: no command value moves */
    DBG_CMD_NVME_S1_KC_START, /* no args (NVME_S1_KC_START=1 builds): the one-shot KC/arex ANS start with the BOOT_STATUS precheck deliberately bypassed, served by the main core only while it is parked in the halting image's wfe loop (nvme_s1.c); appended: no command value moves */
    DBG_CMD_WLAN_UP, DBG_CMD_WLAN_PORT, DBG_CMD_WLAN_CFG, DBG_CMD_WLAN_LOG, DBG_CMD_WLAN_ROM, DBG_CMD_WLAN_BOOT, DBG_CMD_WLAN_STAT, DBG_CMD_WLAN_REENUM, DBG_CMD_WLAN_FN, /* arg[0] optional number, arg[1] = 1 when given (WLAN_UP=1 builds, src/wlan_up.h); appended: no command value moves */
    DBG_CMD_AGXFW_BOOT, /* no args (AGX_FWBOOT=1 builds): the AGX driver core's armed bring-up ladder at EL2, before any guest (agx_fwboot_hw.h); ret[0]/ret[1]: the log text this call added; appended: no command value moves */
    DBG_CMD_AGXFW_POLL, /* arg[0]: ms, 1..10000: poll the outbox and the firmware rings after a ready boot */
    DBG_CMD_AGXFW_STAT, /* no args: the read-only state block (registers, memory witnesses) */
    DBG_CMD_AGXFW_LOG,  /* no args: the whole log again */
    DBG_CMD_AGXFW_DUMP, /* arg[0]: pa, arg[1]: bytes (1..0x1000): 32-bit words of EL2-readable memory, read only (the live firmware image, its crashlog) */
    DBG_CMD_AGXFW_DEVCTL, /* arg[0]: opcode (the core's allowlist decides, 0x1b today): one device-control round trip after a ready boot */
    DBG_CMD_AGXFW_DMRING, /* no args: Stage A, record 0xf through the CL DataMaster ring (WORK-SUBMISSION-RE.md 6) after a ready boot */
    DBG_CMD_AGXFW_NOP,    /* optional arg 0x100|ctx = type-3 CL record behind a skip kick entry, else: Stage B, one KSM NOP job (needs a completed dmring in this boot) */
    DBG_CMD_AGXFW_KICK, /* arg[0]: type (3 or 5), arg[1]: low 16 bits: one extra kick word on ep 0x21 after Stage A */
    DBG_CMD_AGXFW_GPUON, /* arg[0]: perf state 1..15: the GPU power-up the role-1 firmware would do, by MMIO from the host */
    DBG_CMD_AGXFW_KERN,  /* arg[0]: first table kernel, optional arg[1]: count (0 / absent = to the end): the op-semantics kernels, one job each (M3C-23); appended: no command value moves */
    DBG_CMD_AGXFW_RECOVER, /* optional arg[0]: level (0/1 firmware handshake, 2 + KSM hw reconfigure): GPU recovery after a hang without a reboot */
    DBG_CMD_AGXFW_RENDER, /* arg[0]: ctl (bits 3:0 action, 31:8 knob id), optional arg[1]: value: gate 10 render jobs (TA + 3D), see agx_fwboot.h; appended: no command value moves */
    DBG_CMD_AGXFW_PWRSRC,  /* no args: read-only print of the run-time sources the kext's power block reads (fuse leakage words, ADT tunables), gate 9c; appended: no command value moves */
    DBG_CMD_AGXFW_DVFS,    /* arg[0]: 0 read-out, 1 request state arg[1] (clamped to base..13) through the GFX1 power block (agx_dvfs.h); appended: no command value moves */
    DBG_CMD_AGXFW_STOP,    /* optional arg[0]: mode (0 soft, 1 full), arg[1]: 1 = forced: stop both GPU firmware roles and tear our state down (Task E, agx_fwboot_stop); appended: no command value moves */
    DBG_CMD_AGXFW_RESTART, /* arg[0]: the boot word, optional arg[1]: mode: `agxfw stop` (orderly) then `agxfw boot <word>` in one command; appended: no command value moves */
    DBG_CMD_TB, /* text: the words after `tb` (TB_MON=1 builds, src/tbsvc/tbmon.h): `hpm <port> <reg> [len]`, `ps`, and with TB_MON_WRITE=1 `h3|h4a|off <port>`; appended: no command value moves */
};

/* The flags in arg[2] of the sideload commands (sideload.h's SL_* are the same bits) */
#define DBG_SL_FULL  1u /* image: openboot-full.bin, the object with the firmware FD package behind it */
#define DBG_SL_CHECK 2u /* validate and report, change nothing */
#define DBG_SL_CRC   4u /* arg[3] is the CRC-32 (zlib) the staged bytes must have */
#define DBG_SL_KC    8u /* image: a kernel-collection-layout object (openboot-nobx-kc.macho, sideload.h SL_KC) */
#define DBG_SL_NOSLOT 16u /* image: the handover forwards no install slot (sideload.h SL_NOSLOT) */

/* The debug side's view of the slot. */
struct dbg_mbox_client {
    u32 outstanding, last_seq;
    u64 deadline;
};

/* A request as the main side reads it. */
struct dbg_mbox_req {
    u32 seq, cmd;
    u64 arg[6];
    char text[128];
};

/* seq > 0, -16 slot busy, -1 refused: !dbg_cmd_allowed(cmd, m->main_stage). arg may be NULL. */
int dbg_mbox_post(struct dbg_mbox_client *c, volatile struct dbg_mbox *m, u32 cmd, const u64 arg[6],
                  const char *text, u64 now, u64 timeout_ticks);
/* 1 done (status, ret and text filled), 0 pending, -110 timed out: the slot is free again and a later
 * reply for that seq is ignored. */
int dbg_mbox_check(struct dbg_mbox_client *c, volatile struct dbg_mbox *m, u64 now, s32 *status,
                   u64 ret[2], char *text, u32 max);
/* The session closed or the bus reset: the slot is free at once, the reply is dropped. */
void dbg_mbox_cancel(struct dbg_mbox_client *c);

/* Main side: the request with a seq other than *last_served, or false. */
bool dbg_mbox_take(volatile struct dbg_mbox *m, u32 *last_served, struct dbg_mbox_req *out);
void dbg_mbox_answer(volatile struct dbg_mbox *m, u32 seq, s32 status, u64 r0, u64 r1,
                     const char *text);

/* The debug core runs (DBG_STATE_STARTED or _RUNNING); false for a NULL mailbox. */
bool dbg_mbox_core_up(const volatile struct dbg_mbox *m);

/* Every command needs DBG_STAGE_MAINLOOP. */
bool dbg_cmd_allowed(u32 cmd, u32 stage);
/* "BOOT" "MAINLOOP" "LAUNCHING" "IN_UEFI" "PARKED" */
const char *dbg_stage_name(u32 stage);

#endif
