/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "release_gate.h" /* `#ifndef RELEASE` below */
#include "dbg/dbg_mon.h"
#include <stdarg.h>
#include "dbg/dbg_config.h"
#include "dbg/dbg_fbshot.h"
#ifdef ANS_NATIVE
#include "el2_ans_native.h"
#ifdef ANS_GSTAT_SUM
#include "ans_gstat.h"
#endif
#endif
#include "dbg/dbg_guard.h"
#include "dbg/dbg_hw.h"
#ifdef NATIVE_KIS
#include "dbg/dbg_native.h"
#endif
#ifdef RSM_DART_TEST
#include "dbg/dbg_region.h"
#include "dbg/dbg_rsmdart.h"
#endif
#include "dbg/dbg_obhid_inj.h"
#ifdef HWPROBE
#include "dbg/dbg_hwprobe.h"
#include "dbg/dbg_pmp_m5a.h"
#include "soc/t6050/tsens_t6050.h"
#include "adt.h"
#include "memory.h"
#endif
#ifdef AGX_PWRPROBE
#include "dbg/dbg_agxpwr.h"
#endif
#include "dbg/dbg_pmp_m5b.h"
#include "dbg/dbg_pmp_m5c.h"
#ifdef CPUPERF_GUARD
#include "dbg/dbg_cpuperf.h"
#include "cpuperf_greq.h"
#ifdef CPUPERF_TSENS
#include "dbg/dbg_core.h"
#endif
#endif
#include "dbg/dbg_rsp.h"
#include "dbg/dbg_usbpt.h"
#include "dbg/dbg_util.h"
#include <stddef.h>
#include "el2_lat.h"
#include "el2_status.h"
#include "el2_vcpu_regs.h"
#include "el2_vcpu_sum.h"
#include "vgic.h"
#include "el2_prof.h"
#include "dbg/dbg_prof_core.h"
#include "tso_h2a.h"
#include "fd_embed.h"
#include "input_status.h"
#include "log_verbose.h"
#include "nvme_gpt.h"
#include "nvme_s1.h"
#include "vinput_page.h"
#ifdef KD_VUART
#include "kdvuart.h"
#endif
#ifdef OB_DCPX
#include "dcpx/dcpx_el2.h"
#ifdef OB_DCP_FLIP_IRQ
#include "dcp_zc.h"
#endif
#endif
#ifdef TB_SVC_PWR
#include "tbsvc/tbsvc_pwr_el2.h"
#include "tbsvc/tbsvc_rc_el2.h"
#include "tbsvc/tbsvc_irq_el2.h"
#include "tbsvc/tbsvc_hpm_el2.h"
#ifdef OB_DCPX
#include "tbsvc/tbsvc_dpclk_el2.h"
#endif
#endif
#ifdef SMC_TELEM
#include "dbg/dbg_power.h"
#endif
#include "wdt_recipe.h"
#include "xnuboot.h"
#ifdef WLAN_BOOT
#include "wlan_boot.h"
#endif

#define TAIL_BYTES    4096 /* `log` and `dbglog` without a count */
#define ACTION_MS     100  /* `usb reset` and `reboot` act this long after they answer */
#define RESTART_CLAIM_MS 400  /* `reboot` in an SMC_RESTART image: the guard's host takes the request at its next poll (a tick is 10 ms) or there is no host: then the watchdog */
#define RESTART_RUN_MS   3000 /* the host has it: the platform restart is under way (about 1.4 s at most, the host's own fallback is the watchdog); this one is the net under it */
#define EL2DIAG_BYTES 256
#define CRC_CHUNK     0x1000
#define LINE_BYTES      160
#define ARGV_MAX      12

const struct mon_cmd mon_cmds[] = {
    {"help", "list the commands"},
    {"info", "build, chip, debug cpu, main stage and heartbeat age, uptime, usb and kis counters (AGX_LOG_IN_INFO=1 + HWPROBE=1 builds only: then the validated hwprobe agxlog answer, the KMD P-LOG, is appended read-only)"},
    {"ms", "the milestones of a run in one line: main stage, heartbeat age, fault, crashes, serror, el2 resident, guest kernel vectors, secondaries on, virtual keyboard configured, uptime, and last `off=1` when the guest did PSCI SYSTEM_OFF (Windows has shut down); read-only"},
    {"wait", "<mainloop|uefi|kernel|kbd|tadfu> [-n bytes] [-t ms]: answer with the `ms` line the moment that milestone is reached (`wait: reached`), the main core parks or faults (`wait: failed`) or the time is up (`wait: timeout`, 10000 ms by default, 600000 at most); `tadfu` is reached when a push over KIS portal 0x10 has completed since the last `kis tadfu reset` (its complete_dfu came, or no PAW has come for 300 ms: the host's stock download never sends complete_dfu), so a script can hold the reply while the host pushes; `tadfu -n <bytes>` also needs the current push to have written at least that many bytes (the image's length), so a script can wait for the whole file and not for the first pause; read-only"},
    {"log", "[bytes]: tail of the lifeline ring, 4096 bytes by default"},
    {"log verbose", "[<mtp|usb|dockch|all> <on|off>]: the console log of a normal boot is milestones and errors; the per-event, periodic and per-step traces of a subsystem print while it is on (mtp: HID events and counts, RTKit messages, ASC and DART traces; usb: the usb-drd2 bring-up steps and per-step results; dockch: the monitor transport's once-a-second line, every packet line and the rxtrace, which a normal boot prints only when the FIFO loses, is busy or is stuck, a packet only on a bad checksum). No argument: the current state; off at every boot"},
    {"log clear", "clear the lifeline ring (main core)"},
    {"log sync", "[epoch]: write the ring to disk (NO_WRITE builds: refused), a non-zero epoch sets the log clock (main core)"},
    {"dbglog", "tail of the debug core's trace ring"},
    {"fb", "framebuffer geometry and a ready lldb memory read line"},
    {"fbshot", "[shadow|gop] [scale]: a small RGB565 RLE picture of the framebuffer (or the GOP shadow Windows draws into, or the zero-copy GOP the DCP scans) in the DBG region, scale 2..16 (6), prints its address, size and crc32"},
    {"base", "image base and the lldb slide line"},
    {"bootargs", "the boot_args the main core got"},
    {"el2diag", "256 bytes of the EL2 diag record"},
    {"el2", "[vcpu|lat] the EL2 layer's status page (vCPU 0's, or the named vCPU's page) while a guest runs: tick, FIQ, HVC and PMU trap counters, the stage-2 PMU catch counters and the vector table it tracks, the last guest exception, the guest's EL1 exception registers and x0-x3 at the latest tick"},
    {"el2regs", "[vcpu] the G3 register block of each guest vCPU (or one) from the seqlocked blocks EL2 keeps in its image: HCR/VTTBR/VTCR/CNTHCTL/CNTVOFF, VPIDR/VMPIDR and the core's own MIDR/MPIDR, the vGIC shadow, the guest's PC/SPSR/SCTLR/TCR/TTBR1 and virtual timer at the latest tick with the counter delta between blocks, the model's SGI state, the LRs of the latest fill and fold, and the last 8 SGIs sent and folded; read without a lock, read-only"},
    {"el2cpus", "one line per guest vCPU from the summary rows EL2 keeps in its image (state, ticks, exits, WFI waits, SGIs sent and received, stage-2 splits with the IPA and ESR of the latest, PSCI starts, and the G3 diagnostics: SGI LRs loaded and taken, CNTV PPIs, maintenance IRQs, vGIC MMIO writes, GICR_ISENABLER0, guest PC/ELR, WFI wake causes, guest ACTLR value and trapped MRS/MSR counts; TSO_GUEST=1 builds add the H2 fields: AIDR, the selected mask, the EL2-bank intended value and both actual read-backs (actlr_el2_readback through ACTLR_EL1, actlr_el2_explicit_readback through the explicit SYS_ACTLR_EL2 encoding), and actlr_refused 0/1/2/3 = write ran / AIDR capability absent / mask override mismatched / no selected bit stuck — the queue stops before the litmus on any non-zero of a started vCPU); read without a lock, read-only"},
#ifdef TSO_GUEST
    {"tsoh2a", "the H2a D0 probe, read-only and only before any guest launch (refused once EL2 is resident): one `TSO-H2A cpu=N e2h=B midr=0x.. mpidr=0x.. aidr=0x.. actlr_el2=0x.. actlr_el1=0x.. actlr_el12=0x..` line per physical core — HCR_EL2 bit 34 as e2h=, MIDR_EL1, MPIDR_EL1, the full AIDR_EL1 (bits 9/19/23 are judged from the hex), ACTLR_EL2 (the explicit encoding), ACTLR_EL1, ACTLR_EL12. Every read is guarded: a field the core cannot take prints `undef`, never a crash. Bank semantics: actlr_el2 is the EL2 bank on every core; actlr_el1 is the EL2 bank only where e2h=1 (the 17 main cores, all past exception_initialize); the debug core reaches dbg_core_entry before exception_initialize, so its HCR keeps E2H=0, its e2h=0 line shows its native EL1-bank read in actlr_el1 (or undef) and undef in actlr_el12 — never an EL2-bank measurement. The main core runs each row on the core it describes (bounded smp); the debug core's own guarded row prints first, so a faulted field cannot cost the other 17 rows; a core that did not answer prints `absent` (main core, TSO_GUEST=1 builds)"},
    {"actlr-try", "the transient H2 write-and-restore attempt on the serving core's EL2 bank (TSO_GUEST=1 builds), one `ACTLR-TRY aidr=0x.. mask=0x.. baseline=0x.. intended=0x.. readback=0x.. explicit_readback=0x.. el12_readback=0x.. restored=0|1 refused=N` line: a guarded AIDR_EL1 read (S3_1_C0_C0_7) whose fault — or AIDR bits 9/19 clear — is refused=1 with no write; the pure AIDR bit-23 mask selector (0x72 AFP / 0x12 legacy) with the TSO_GUEST_MASK override validated (refused=2, no write); XNU's sequence on the EL2 bank at EL2/E2H=1 (read the baseline through ACTLR_EL1, DSB SY, MSR ACTLR_EL1 = baseline|mask, ISB); the three actual read-backs (ACTLR_EL1, the explicit SYS_ACTLR_EL2 encoding, ACTLR_EL12); no selected bit changed is refused=3 but the baseline restore still runs (DSB/MSR/ISB); restored=1 says the bank is back at the baseline. Served only while the main core is in MAINLOOP (the hold, no guest); nothing persists, never sleeps (main core)"},
#endif
    {"el2brk", "the last four BRK-class guest exceptions (ESR/ELR/FAR, vector, real VBAR, guest SP, x0-x3/x30), newest last; ordinary PMU UNDEFs never fill the ring"},
    {"el2vgic", "the synthetic-GIC MMIO counters and the last eight accesses (offset, returned/guest value, size, read/write, rejected), newest last; read-only"},
    {"vgic", "dump <intid> | stats: the EL2 GIC model: one interrupt's state and the list registers that hold it; the lost/stuck counters, LR occupancy and every live SPI; read-only"},
    {"nvme", "the build-mode line (the same text as the boot banner), then the S1 bring-up of the internal disk from the record EL2 keeps in its image: the read-only handoff probe (BOOT_STATUS, CPU control, CC, CSTS, the SART entries), Identify NS, the GPT check and the S1 state (off, probe, up, dead); read without a lock, read-only; `nvme gpt-hex [block]` prints the 11 raw GPT blocks EL2 copied (gpt-hex: records), from block 0..10 on; `nvme rehearsal` prints the totals of the NVME_REHEARSAL image's write overlay and `nvme rehearsal log <from>` its write log from line number <from> (off in any other image); `nvme start [-t ms]` (NVME_S1_KC_START=1 images only; every other build answers the without-flag build refusal) posts the one-shot KC/arex ANS start to the main core, which serves it only while parked in the halting image's wfe loop (any other stage: `main core stage <stage> cannot serve nvme start`): the parked core re-probes the ANS registers guarded and runs the unchanged nvme_init/Identify NS 1/read-only GPT sequence with the BOOT_STATUS precheck deliberately bypassed, one try per boot (a guarded-read fault, an ADT miss, a HELLO/boot-status timeout or an init failure all stop it for good; the timeout is the ANS firmware not resident); the reply carries the fresh probe line, the init result and the idns/GPT/state lines; never a disk write"},
    {"cpus", "the cpus, the boot cpu and the one reserved for debug"},
    {"input", "[key|touch|trans|keylog|other] [n]: the built-in keyboard/trackpad status page and the last n records of a ring (16 key and 4 touch by default, n <= 64; trans 16/64, keylog 128, other 64), read-only"},
    {"input raw", "key|touch|trans|keylog <index>|-<back> [count] or snap <name>: hex dump of count (1..16) records from an index (-1 = the newest), or of one extreme-frame snapshot"},
    {"input stats", "the capture statistics: per-interface frames, touch ranges and byte ranges, key usages seen"},
    {"input snap", "the six extreme touch frames (min/max x, min/max y, most fingers, highest pressure)"},
    {"input inject", "key <usage|name> [down|up|tap] | chord <k>+<k>.. | text <ascii..> | touch tap|click <x> <y> | touch move <x0> <y0> <x1> <y1> [steps] | touch scroll <x> <y> <dy> [steps]: queue key events for the debug obhid driver's page while it is registered, else for the virtual USB keyboard; touch ops (PTP units, x 0..15380, y 0..9426) for obhid's page only"},
#ifndef RELEASE
    {"obhid", "the debug obhid driver's shared page (docs/obhid-debug.md): start status, claim, tp_loaded, counters, both inject rings, its diag copy and probe block; read-only, sends nothing to any device"},
#endif
    {"vxhci", "the virtual xHCI and its USB keyboard: controller and port registers, slot and HID state, report and inject counters, enumeration milestones, read-only"},
#ifdef KD_VUART
    {"kd", "[stat]: the guest's virtual debug UART (KD_VUART=1 builds, kdvuart.h): ring indices, heartbeat, register and byte counters; `kd poll <max> [<hex>]` moves up to <max> (1..1024) bytes the guest wrote into the reply (`kd: got= sent= pend= free= seq=` then `kd-data: <hex>`) and queues the hex bytes (at most 1024) for the guest's receiver; every poll is the heartbeat that tells the guest a debugger is connected"},
#endif
    {"vxhci mmio", "the same plus the first 32 guest accesses to the register window"},
    {"vxhci trace", "the last 32 commands, EP0 transfers and events of the virtual xHCI with the site of every refusal, and the first refusal"},
    {"usbpt", "[regs|dart]: the USB passthrough counters (forwarded, EOI, foreign, DART touches), the table; regs: read-only xHCI registers of each passed port; dart: both DART instances (TCR/TTBR/enable, fault record) and dwc3 GSTS/GBUSERRADDR"},
#ifdef OB_DCPX
    {"dcpx", "[ring [n] | latch [off|ask|done] | irq [off|on] | panel [off|on]]: panel = the mailbox interrupt of the internal panel's DCP (OB_DCP_FLIP_IRQ images); irq = the mailbox interrupt of the external displays (OB_DCPX_IRQ images); latch = the poll of the external displays' swap queue (OB_DCPX_LATCH images; op 0x13, a question): its counters, and with an argument the switch until the next boot (EL2 memory only: off, ask = count only, done = a flip ends on the DCP's gone once proved). Without it: the dcpext sessions of the OB_DCPX=1 image (dcpx_el2.h), read-only counters: per session the state, the read-only gate, the attach result (rc, step, ms), mailbox messages, syslog lines, DCP port calls (answered / refused), the deferred transmit slot, crashed / dead, the U5 counters of the inferred I2A line (samples, line high with a message, line low with a message, line high with an empty mailbox) and the pool, and the DPX link (bound port, dpin, stage, connectTo word, the rc of validate / connectTo / displayRequest, the displayRequest -> first call time, the order of the first calls, the forward queue counters, defer_busy, then the W2b tail: fwd on, the round trip of the last / slowest forwarded call (push to REPLY, push to the answer sent), dropped, rate, lanes, up, the training verdict); then, for a bound session or a machine that ran, the W2c mode line (the mode machine of OB_DCPX_AUTOMODE: stage, wanted w h hz, the picked list index, the GET_HPD value, the entries of the kept timing and colour lists, posts, rc / why / failed stage, and the times since the bind in ms: t_link_ms the link reached LINKED, t_mode_ms SET_MODE answered rc 0, t_rate0_ms the last SetLinkRate 0 answered rc 0; 0 = has not happened; sdp_err = the per-frame `Invalid SDP base channel index` DCP syslog lines since the bind); then the W3 xflip line (the display's flip core open, home mapped, map / unmap jobs and failures, swaps ok / failed / recovered, flip ops answered busy, the swap latency submit to commit max / mean in us, win = the slot IOVA window was free in both DARTs); then dpx_busy and the raises and acks of the DP event line of ports 2 and 3 and the tick scheduler (visits, idle, skipped busy, the visit time max / mean in ns), the allow-table refusals and the longest flip_lock hold in ns; ring: the last 64 kept log lines of each session (or of session n; a line equal to the one before it is shown once with ` (x<n>)`)"},
#endif
#ifdef TB_SVC_PWR
    {"tbsvc", "[trace | table | rc | irq]: irq: the forwarded Thunderbolt lines (rows, events, wanted, storm flags) and the live HPM path counters; the EL2 TB power service (TB_PWR, TB_SVC_PWR=1): per port available or refused (why), state, edge raw values and ticks, LSTX, and per device the PS address, was-on, request, sub-state, last word, settle ticks and writes; per-op max ticks; trace: the last 32 calls (op, status, ticks, raw values); rc: the TB root's MSI lines turned into guest SPIs (armed, forwarded, late, per SPI); a seqlocked copy, read-only; table: both port tables built now from the ADT and the PS words (read-only, nothing registered), for a probe before init; refused once init has run"},
#endif
#ifdef WLAN_BOOT
    {"wlanpt", "[k | poll [k]]: the N1 module's boot at the launch and at the firmware hand-over (chunk k of its text) and the guest's ECAM counters of the passed Bluetooth function; `poll`: the diagnostics poll's latest values, DART table state and change log; read-only (WLAN_BOOT=1 builds)"},
#endif
    {"fd", "where the firmware FD of this boot came from (embedded, staged or none) with the package check result, its CRC and tag, and the base it runs at; read-only"},
    {"execpool", "the memory EL2 can run host-loaded code from: base and size of the pool, and the REGION_RX_EL1 address of its first byte (`call` takes either)"},
#ifdef HWPROBE
    {"hwprobe", "the fixed read-only table of the cluster PSC words, the cpm words and the PTD words, one guarded read per word, stops at the first fault (HWPROBE=1 builds)"},
    {"hwprobe pmp", "the M5A read-only resolver of the preloaded PMP image: CPU_STATUS, the first image header bytes and the CRC32 of the whole PMP SRAM region, the candidate bootargs span and its tags, and the dart-pmp0 register witnesses; no DART init, no PMP start, no write of any kind, stops at the first fault (HWPROBE=1 builds)"},
#endif
#if defined(PMP_M5C) && !defined(RELEASE)
    {"pmp-m5c", "the one-attempt ApplePMPv2 hold-state run (PMP_M5C=1, non-RELEASE builds only): validates the M5A layout, stores at most the six macOS-parity bootargs tags DIDB=0x0000000c, DIVD=1, _CMP=1, VCMP=1, BCMP=1, MCMP=1000000 when different (all other tags untouched), then asks the main core to adopt dart-pmp0 with no register writes, run rtkit_boot_bounded (10 s) as the sole RUN, start endpoint 0x20 and serve the v2 protocol (MEM_INIT 0x10->0x11|0, REGISTRY_INIT 0x30->0x31, Advertise 0x32->0x33 size 0 for unknown properties, 0x34->0x35, 0x36->0x37 count 0, MEM_ALLOC 0x12->0x13|DVA, MEM_FREE 0x14->0x15 retaining the mapping, one ping 0x20->0x21), with the PMP-STATUS 0x10/0x100 and DVFS-STATE value/meta witnesses twice 2 s apart; no v1 messages, no 0x46 host registry set, no CLPC vote; a second invocation, any precheck fault or a changed layout refuses; no retry, no stop, no chainload (main core)"},
#endif
#if defined(PMP_M5B) && !defined(RELEASE)
    {"pmp-m5b", "the one-attempt hold-state start of the iBoot-preloaded T6050 PMP (PMP_M5B=1, non-RELEASE builds only): validates the M5A layout, stores at most the two bootargs tags DIDB=0x0000000c and DIVD=0x00000001 when different (all other tags untouched), then asks the main core to adopt the already-configured dart-pmp0 with no register writes and run rtkit_boot_bounded (10 s) as the sole RUN, with the CPU_CONTROL and PTD witnesses twice 2 s apart; a second invocation, any precheck fault or a changed layout refuses; no retry, no stop, no chainload (main core)"},
#endif
#ifdef HWPROBE
    {"hwprobe ptd", "the second fixed read-only table: PMGR PTD DB ranges 16 and 27 and the AON PTD peek slots, with decoded TR caps and power budgets; same fault rules (HWPROBE=1 builds)"},
    {"hwprobe tsens site", "<cluster> <sub> <idx>: one guarded 32-bit read of one cluster temperature site (cluster 0..2 = MACC0, MACC1, PACC), for the 54 sites no run has read; the last line sent names the site if the bus hangs (HWPROBE=1 builds)"},
    {"hwprobe tsens", "the third fixed read-only table: nine cluster temperature-sensor sample words and three alarm flag words (32-bit loads), with decoded samples and alarm bits; same fault rules (HWPROBE=1 builds)"},
    {"hwprobe agxmem", "the GPU memory answer (T-MEM, HWQ-A25/Q-A3): read-only 64-bit walk of the four iBoot-owned pages the live ADT /arm-io/sgx publishes (gpu-region, gfx-shared-l2-region, gfx-shared-region, gfx-handoff; region ids 8/217/52/56), PAs from the ADT never constants: the TTBAT ctx0..3 qwords, the non-zero qwords of the 16 KiB shared-L2 page (`shl2: all zero` when so), the non-zero of the first 64 at gfx-shared-region, the handoff qwords 0x00..0x78 and 0x600..0x640; no load before the page is EL2-readable, a fault/SError stops with no later reads, the reply stops factually before overflow (HWPROBE=1 builds)"},

    {"hwprobe agxstat", "the GPU status answer (S1-H2-INIT): ONE guarded read of ps_gfx 0x2300e80110, then, only when bits 7:4 are 0xf (GFX on), ASC CPU_CONTROL 0x2302600044, UAT enable 0x2300d08000 and RVBAR 0x2302050000; GFX-off/fault/SError is a factual stop, no GPU window read after it, no retry and no power action — this probe never writes and never switches a domain (HWPROBE=1 builds)"},
    {"hwprobe gpu", "[crash <pa> [bytes]] [ring <hdr_pa> <data_pa> <slots> [n]] [rec <e730_pa>]: the read-only GPU / ASC dump for a hung guest (the hazard list 13): ps_gfx, then ASC CPU_CONTROL / CPU_STATUS / IDLE_STATUS, the GPU MMU first-fault words (no select written), UAT enable, RVBAR; with `crash` the firmware's RTKit crash log buffer decoded, with `ring` the newest entries of the firmware event ring, with `rec` the recovery handshake words; the KMD report line `GPUDIAG monitor: hwprobe gpu ...` has the addresses; guarded reads only, a fault/SError stops with no later reads (HWPROBE=1 builds; alias `gpu`)"},
    {"gpu", "same as `hwprobe gpu` (HWPROBE=1 builds)"},
    {"hwprobe agxlog", "the KMD guest-RAM log-mirror answer (H2-INIT6 P-LOG): reads the log-page PA the driver published at gfx-handoff+0x10 (PA from the live ADT, never a constant), then the 16 KiB page — 24-byte header (magic, next_seq, count) plus up to 80 fixed 192-byte records, one line per record, control bytes as '?'; validation/fault/SError is a factual stop with no later reads, no load before the page is EL2-readable, the reply stops factually before overflow; read-only (HWPROBE=1 builds)"},
#endif
#ifdef AGX_PWRPROBE
    {"agxpwr", "the GFX power step (AGX_PWRPROBE=1 builds), no arguments: powers the GPU's AFR, GPX and GFX PMGR domains on in that order with the 8 ms PS waits, then reads the probe table (22 rows: CHIP_INFO 0xd04000..0xd0401c, UAT, gfx-asc status, RVBAR, fault words) only if ps_gfx reads on, stops at the first fault or SError; writes only the three PS words, never powers anything off, never starts the GPU firmware (MAINLOOP only)"},
#endif
#ifdef AGX_FWBOOT
    {"agxfw", "boot [mode: +1 fw1_absent, +2 ksm r6, +4 gfx1 too, +8 fw pwrctl] | poll <ms> | stat | log | dump <pa> <bytes> | devctl <opcode> | dmring | nop | kern <first> [<count>] | recover [level] | stop [mode: 0 soft, 1 full] [force] | restart <boot word> [mode] | render <ctl> [<val>] (gate 10 TA+3D render jobs: ctl = action | knob id << 8: 0 status, 1 set knob, 2 reset, 3 setup, 4 stage A, 5 stage B, 6 stage C, 7 dump, 8 list knobs, 9 replay, 10 built clear, 11 <id> load replay container <id> from the carrier stick /agxreplay/<name>.rpl+.crc, 0 drops it) (AGX_FWBOOT=1 builds): the AGX driver core's bring-up ladder at EL2 before any guest: `agxfw boot` powers the GPU, builds the firmware's tables and init data, starts the gfx-ASC and runs the RTKit handshake to the ready word, once per boot; poll/stat/log read on. Volatile writes only; `uefi launch` is refused afterwards; use -t 30000 (main core; docs/debug-channel.md)"},
#endif
#ifdef SMC_TELEM
    {"power", "one line from the SMC telemetry page EL2 keeps: external power, charging, battery percent, current, voltage and temperature, system and DC-in power, the hottest GPU and CPU sensor, fans, the thermal guard's temperature, the GPU clock-floor lease (none, idle, held, cleared and why), and the age of the values; '?' = no valid reading; cached values, read-only, sends nothing to the SMC (SMC_TELEM=1 builds)"},
#endif
#ifdef CPUPERF_GUARD
    {"cpuperf", "the CPU performance status page EL2 keeps (SMC state and counters, thermal guard mode and sensors, per-cluster cap, target, PSC word and write counters, convention check, launch result, dead-man, service heartbeat); a seqlock copy, read-only (CPUPERF_GUARD=1 builds)"},
    {"cpuperf cppc", "the guest's ACPI CPPC registers as EL2 recorded them: the trap counters, GUARANTEED per cluster, one row per guest CPU (en, desired, min, max in MHz, perf-limited) and per cluster the request as an idx and the idx the DVFS status shows; a seqlock copy of the cpuperf page, read-only (CPUPERF_CPPC=1 builds)"},
#endif
#ifdef WLAN_UP
    {"wlan up", "[n]: apcie0 port 0 (the Apple N1 Wi-Fi/BT module) bring-up stages 0..n, 3 by default: gP13 read, PMGR, controller and PHY rows, module power through the SMC key gP13; once per boot; use -t 15000 (WLAN_UP=1 builds) (main core)"},
    {"wlan port", "[link-ms]: after `wlan up 3`: the macOS port order (reset rows, tunables, port enable, root port PERST, READY, bridge config tunables, refclk buffer, endpoint PERST# pin, LTSSM) and the link wait, 500 ms by default; once per boot (main core)"},
    {"wlan cfg", "root port bus numbers, then IDs, class, BARs and capabilities of 01:00.x (main core)"},
    {"wlan rom", "[steps 1..4, 1 by default]: after `wlan cfg`: 1 a memory window on the root port, 2 + BAR0/BAR4 and memory decode on the endpoint, 3 + one read of exec_stage, 4 + every ROM-stage register; long form: a memory window on the root port, BAR0 of 01:00.0, memory decode on, then the read-only ACIPC ROM-stage registers (exec_stage, chip_info, ecid, boot nonce and hash, boot mode, image response) (main core)"},
    {"wlan boot", "<len>: after `wlan rom 2`: sends the firmware blob (ftab with its manifest, <len> bytes, pushed into the sideload window) to the module's boot ROM: identity DART table on stream 1 of dart-apcie0, RID2SID, bus master, boot flags 0, host platform id, image table, doorbell; then polls image_response (1 = accepted) and exec_stage; once per boot; use -t 16000 (main core)"},
    {"wlan stat", "<off> [len]: host RAM only: the sideload window at <off>, its non-zero words and 0x40 bytes at the start and at the first non-zero word (main core)"},
    {"wlan reenum", "[link-ms]: at exec stage 4 (preboot): port down (LTSSM off, endpoint PERST# low, 5 ms) and the port sequence again; then `wlan cfg`, `wlan rom 2`, `wlan boot` (main core)"},
    {"wlan fn", "<n> [1 | 2 | 3 | +0x100 | 0x10000+plen<<24+opcode params | 0x20000+ms | 0x30000 from]: function n of the booted module (2 = Bluetooth): BAR0, its DART stream, bus master, MSI, exec_stage and ipc_status; 1 the ACIPC main-stage start, 2 every Bluetooth ring (3: hci only), +0x100 no memswap hand-over; an HCI command with plen parameter bytes; an hci-rx watch counting advertising reports; the ring tails, config words and debug-rx elements (main core; see wlan_up.h)"},
    {"wlan log", "[k]: chunk k of the text of the wlan commands of this boot (main core)"},
#endif
    {"rd8", "<addr>: guarded 8-bit read, any address, can SError"},
    {"rd16", "<addr>: guarded 16-bit read"},
    {"rd32", "<addr>: guarded 32-bit read"},
    {"rd64", "<addr>: guarded 64-bit read"},
    {"wr8", "<addr> <val>: guarded 8-bit write"},
    {"wr16", "<addr> <val>: guarded 16-bit write"},
    {"wr32", "<addr> <val>: guarded 32-bit write"},
    {"wr64", "<addr> <val>: guarded 64-bit write"},
    {"crc32", "<addr> <len>: CRC-32 (zlib) of a DRAM range; the address `win` is the base of the sideload window (`kis tadfu`)"},
#ifdef NATIVE_KIS
    {"native", "[publish|withdraw]: the native KIS service (NATIVE_KIS=1 builds): state, whether the port is latched native, the dart-rsm map of the sideload window and the TADFU header block, the dart-rsm sid 0 TCR and TTBR; publish maps the window and lists the TADFU target by hand, withdraw restores TCR/TTBR as iBoot left them and clears the header. Volatile, MMIO and RAM only"},
#endif
#ifdef RSM_DART_TEST
    {"rsmdart", "diag | buf [fill32] | map <iova> <phys|buf|win> <len> [sid|all] | publish <iova> <capacity> <transfer> | bypass <sid> | off | inval <addr|buf|win> <len> | rd <off> | crc [<off> <len>]: the dart-rsm test path (RSM_DART_TEST=1 builds): diag reads PARAMS3/4, PROTECT, DIAG_LOCK, ERROR, ERROR_DISABLE, ERROR_ADDR, the other error-handler registers, the enable word, TCR and TTBR of sid 0..15; buf prints the static 64 KiB EL2 target buffer's physical address and fills it (0xA5A5A5A5 by default) with a clean+invalidate; map builds a 4-level T8110 table (16 KiB pages, up to 64 MiB: L0, L1 and up to three L2 pages, 80 KiB in the DBG region) for iova -> phys (`win` is the sideload window of `kis tadfu`, `map ... win <len>` refuses a len past its size), programs TTBR, TCR (translate, four-level), the enable bit and the TLB flush of sid 0 (or sid, or with `all` every sid whose TCR has translate set) and reads TCR/TTBR back; publish writes the native TADFU header block (0x288825000): 0x800=1, 0x404=0x10001, 0x408=capacity, 0x40c=transfer, 0x410/0x414=iova, 0x400=aDFU last, then the 0x800=3 doorbell, so the host lists the device with that window; bypass sets TCR bypass on the sid and leaves TTBR; off writes the saved TCR/TTBR of every programmed sid back; inval is DC CIVAC over DRAM (up to 64 MiB) or the target buffer (`buf` stands for its address in map and inval, `win` for the sideload window; the DBG region is outside the DRAM ranges, so the other monitor commands refuse it); rd reads one word and crc takes the CRC-32 (default 0..0x4000) of the buffer after a clean+invalidate of the range. Volatile, MMIO and RAM only"},
#endif
    {"sideload window", "the sideload window the host pushes into (OBLink push-image) and whether the main loop has finished its boot-time bring-up: one line `sideload: window=0x<base>+0x<size> ready=<0|1>` (hw-run parses it; the old `kis tadfu` line is the same fact in images built before 2026-12-03)"},
    {"kis tadfu", "[reset|rate <observation/s>]: the TADFU download target on KIS portal 0x10: a PAW wholly inside the sideload window is written there, any other is refused and counted. Prints `tadfu:` lines (paws bytes crc ms rate addr complete bad maxlen; the register traffic; window written refused; push state span) and `limit=`; `reset` clears the counters; `rate <observation/s>` (5000 by default, 0 = unlimited) holds each PAW's echo until its slot (docs/debug-channel.md)"},
    {"usb", "driver counters, link recoveries (`recoveries=`, the latest cause) and link-state events"},
    {"usb reset", "restart the USB core, the host enumerates again"},
    {"usb outmode", "[simple|chain]: the bulk OUT mode of an OBLink image built with DWC3_OUT_CHAIN=1: simple (one 16 KiB TRB, re-armed per transfer) or chain (128 chained 1 KiB TRBs with CSP); it applies at the next OUT re-arm, so a `usb reset` makes it immediate. With no argument, print the mode and the OUT byte counters (`ep2:` obytes zero xci)"},
    {"prof", "[stat|start [hz] [vcpu-mask] [insn] [all] [ttbr=<base>]|stop|dump [from] [count]|page <ttbr0> <va>|rec=<index> [npages] [tcr=<tcr>]]: the EL2 sampling profiler of guest PCs (OB_PROF=1 images, el2_prof.h, tools/prof/prof.py). stat (the default): armed, rate, mask, ring use, overruns and one row per sampling vCPU; start arms it (hz 100..10000, 1000 by default, every vCPU by default; EL0 samples only unless `all`; `insn` adds the 8 words at pc-8..pc+20; ttbr= keeps one process), the listed vCPUs' tick runs at hz with +-6 % jitter and the 10 ms work keeps its cadence; stop disarms and waits for the samplers to leave; dump prints the kept records of a stopped run from index from on, as many as fit in 12 KiB of text (259 records, 135 with insn), base64 `P <index>` lines and an end line with the next index and the CRC-32 of the bytes; page walks the guest stage 1 of ttbr0 (4 KiB granule, TCR from a vCPU row or tcr=) and prints up to 2 pages from va (rec=<index>: the TTBR0 and PC of that kept record) as base64 `G <offset>` lines with the page's CRC-32. Read-only towards the guest; the ring is reserved at uefi prepare"},
    {"wdt", "SoC watchdog state and the re-disarm count"},
    {"reboot", "restart: SMC restart via the guard host first (SMC_RESTART images), WDT expiry as the net; `reboot wdt`: WDT only; works with the main core hung"},
    {"uefi prepare", "[fd fdsz entry fv fvsz] [zc=0] [ob.secureboot=on|1] [target=auto|internal|removable [esp=<guid>] [loader=<path>]]: build the UEFI handoff; zc=0 keeps the zero-copy GOP off, it must come with the first prepare of the boot; ob.secureboot=on (or =1) asks for the one-shot Secure Boot boot, the same request as the boot command line's ob.secureboot=1|on and only valid on uefi prepare/launch (any other value is refused); target= gives the firmware a boot-policy record (which volumes it may boot; removable = the stick only, esp= names the volume by its GPT partition GUID, loader= the file to start, a backslash path ending in .efi, needs esp=), without it the handoff has no record; a command without target= leaves no policy behind (main core)"},
    {"uefi launch", "[fd fdsz entry fv fvsz [mode]] [zc=0] [ob.secureboot=on|1] [target=auto|internal|removable [esp=<guid>] [loader=<path>]]: acknowledge, then start UEFI, mode 1 at EL1 under the EL2 layer (the default), 2 the legacy EL2 jump; zc=0 keeps the zero-copy GOP off; ob.secureboot=on (or =1) asks for the one-shot Secure Boot boot, the same request as the boot command line's ob.secureboot=1|on and only valid on uefi prepare/launch (any other value is refused); target= esp= loader= as for uefi prepare: the boot-policy record of this launch only (a malformed or unknown value is refused and nothing launches); dbgcore=give (test images, a debug hold with the debug core up, not in RELEASE builds): after the reply the debug core parks in its slot and its cpu starts as a guest core (18 vCPUs); refused in a DARK boot and when the core does not park; the monitor on this link ends there (main core)"},
    {"payload run", "<addr> [a0..a3] [-t ms]: call addr on the main core, prints x0"},
    {"call", "<addr> [a0..a4] [-t ms]: call addr on the main core, prints x0"},
    {"alloc", "<size> [align]: main-core heap allocation"},
    {"free", "<addr>: free a main-core allocation"},
    {"smp start", "start the other secondary cores (main core)"},
    {"usb2 start", "[-t ms]: bring up usb-drd2 by hand, step by step, each step logged before it runs; refused while the automatic bring-up runs (main core)"},
    {"usb2 tick", "[-t ms]: one manager tick on usb-drd2, the next stage; refused while the automatic bring-up runs (main core)"},
    {"sysregs", "ID, hypervisor and IMPDEF registers read at EL2 on the main core, UNDEF where the read faults, nothing is written (main core)"},
    {"el1probe", "enter EL1 under the EL2 layer and come back, one row per check (main core)"},
    {"el1probe hacr", "which HACR_EL2 bits take a write (host and guest HCR_EL2) and whether a bit in 40..63 or MDCR_EL2.TPM/TPMCR traps the PMU to EL2, no other row runs (main core)"},
    {"el1probe reset", "the same, then the last row resets the machine by PSCI from EL1 and never answers (main core)"},
    {"ichprobe", "the M5 Pro P0 hardware gate of the virtual GIC: HCR, LR/IAR, EOI maintenance, PMR/VMCR, a self SGI1R, the TALL1 trap and the CNTP FIQ, one bounded EL1 guest per row (main core)"},
    {"ichprobe smp", "[cpu]: the two-core fast-IPI doorbell: a WFI guest on cpu (default the first alive free secondary; the main, debug and input service cores are refused) bounds out with no IPI, then resumes on one real doorbell, raw IPI/MISR/class evidence per row, ending with the stage-2 splits and retries of the target (main core)"},
#ifdef CPUPERF_GUARD
    {"cpuperf gts", "on|off: start or stop the G-TS temperature sweep, which runs on the EL2 service core and not on the debug core (CPUPERF_TSENS=1 builds: off at boot unless CPUPERF_GTS_AUTO=1); it reads only the nine sites that hardware runs read without a fault"},
#endif
#ifdef SMC_PROBE_UI
    {"cpuperf start", "start the probe stage's SMC session adoption, key walk and the guard host once (SMC_PROBE_UI=1 builds; automatic only with SMC_PROBE_UI_AUTO=1) (main core)"},
#endif
#ifdef CPUPERF_RAISE
    {"cpuperf raise", "<cluster 0|1|2> <idx>: ask for DVFS table index <idx> on one cluster with one volatile PSC store (the cluster's PSC word only, nothing else is written), behind the thermal guard: refused, with no store, above the table top, with the guard not armed, not NORMAL, without fresh sensor data or in a hardware-trip state; the guard keeps lowering it in CTRL and EMERG; the boot index (cluster 0: 4, clusters 1 and 2: 0) is the revert (main core; CPUPERF_RAISE=1 builds)"},
    {"cpuperf apsc off", "<cluster 0|1|2>: set PSC bit 23 of that cluster (the APSC-disable bit, as macOS enableAPSC(false)), one store, nothing else changes; refused with no store unless the thermal guard is armed and NORMAL on fresh data with no trip state (the raise rules); prints the word before and after (main core; CPUPERF_RAISE=1 builds)"},
    {"cpuperf apsc on", "<cluster 0|1|2>: clear PSC bit 23 again (APSC on, the boot state); never refused for guard reasons (main core; CPUPERF_RAISE=1 builds)"},
    {"cpuperf unlatch", "clear the thermal guard's latch (latched=1 after 3 EMERG entries, which keeps the guard out of NORMAL until reboot) when the last round was fresh G-TS data on all three clusters, the G-TS reader is alive and t_eff is below the control target; otherwise it says why it refused and changes nothing (main core, or under a running guest posted to the guard host through a mailbox word; CPUPERF_RAISE=1 builds)"},
#ifdef CPUPERF_SMC_POKE
    {"cpuperf smc read", "<key>: diagnostic, read one SMC key (any four characters) through the guard's engine and print its length, type, flags and the hex value; read-only (main core; CPUPERF_SMC_POKE=1 builds)"},
#endif
#ifdef CPUPERF_FANS
    {"cpuperf fans auto", "the default: the SMC owns the fans (F0md=F1md=0, never written); the early override takes them at once at t_eff >= 88 C (F0 linear min->Mx by 100 C at 800 RPM/s, F1 = 1.08 x F0) and gives them back after 60 s below 80 C (main core; CPUPERF_FANS=1 builds)"},
    {"cpuperf fans curve", "manual test mode: the EL2 fan controller drives the fans from the guard's t_eff as soon as there is one: F0 1350 RPM up to 90 C, 2200 at 95, 3455 at 100, 5349 at 105, F1 = 1.08 x F0, slew +60/-30 RPM/s; Mx at once at 105 C or when the guard is EMERG (main core; CPUPERF_FANS=1 builds)"},
    {"cpuperf fans hybrid", "manual test mode: the fans stay in SMC auto until t_eff is above 90 C for 30 s (or reaches 100 C), then the controller takes over with the curve of `fans curve`; back to auto below 80 C for 60 s (main core; CPUPERF_FANS=1 builds)"},
    {"cpuperf fans max", "manual test mode: the EL2 fan controller holds both fans at Mx (main core; CPUPERF_FANS=1 builds)"},
#endif
    {"cpuperf bias", "<milli-C>: TEST ONLY, add a signed offset to every guard temperature reading so the CTRL and EMERG trips can be exercised at idle; 0 clears it; -100000..100000, gone at every boot and hand-over (main core; CPUPERF_RAISE=1 builds; under a running guest, where the main core serves no command, it is posted to the guard host through a mailbox word and applied at its next evaluation)"},
#endif
    {"cpuscan prod", "<cpu>: the stage-2 shapes of the production map's context on one core, each in a bare and a guest HCR_EL2: neighbour groups of 2 MiB blocks, the full map built by the main core and by the target, an MMIO block; read-only, same refusals as cpuscan (main core)"},
    {"cpuscan", "<cpu>: one core's ID registers, a timed loop and the stage-2 shapes its walker takes (AT S12E1R/W on a scratch map), read-only; refuses the debug core, the input service core and dead cores (main core)"},
    {"nvram", "NOR NVRAM: node, banks, active bank, boot variables, CRC errors (main core, read only)"},
    {"bootvol", "APFS volumes, volume groups and the macOS boot-volume value (main core, read only)"},
    {"sideload fd", "<addr> <len> [check] [crc=<hex>] [zc=0]: the firmware FD the host pushed into the sideload window (see `kis tadfu` for the window): validate it (a bare FD of 0x800000 bytes, or an OBFDPKG1 package of 0x844000 bytes (layout 2: 0x804000) whose header and FD CRCs hold; the shape the launch checks), copy the FD to its address (UEFI_FD_BASE_DEFAULT) and launch UEFI from it with the machinery of `uefi launch` (EL1 under the EL2 layer, the entry the FD names). `check` only validates and reports (no copy, no launch); crc=<hex> refuses unless the CRC-32 (zlib) of the pushed bytes is that value; zc=0 as in `uefi launch` (main core)"},
    {"sideload image", "<addr> <len> [full|kc] [check] [crc=<hex>]: the OpenBoot image the host pushed into the sideload window: openboot.bin (0x2000000 bytes), or with `full` openboot-full.bin (0x2844000 bytes, layout 3; layout 2's 0x2804000 is accepted for one release; the FD package behind the image checked too), or with `kc` openboot-nobx-kc.macho (the kernel-collection layout a KC install needs: MH_FILESET, 0x3000000 bytes, __TEXT_EXEC of 0x400000 at +0x800000, entered at +0x800800; no FD, `sideload fd` before a launch). Refused unless the header checks hold (the version tag main.c embeds, code at the vector table and the entry, the package), it fits the running object, and no secondary core runs and no UEFI prepare has run. Then the debug core drains and halts the USB link and parks (MMU off, waiting in a slot of the DBG region: it is never started again, the next image takes the next lower core), and the main core shuts the display and the MMU down and jumps through the chainload relocation stub (the one chainload_image uses) that copies the image over the running one and enters it at +0x800 with the boot args, as m1n1's chainload does; the new image detects the host and holds again, the host must reconnect. `check` only validates and reports; crc= as for `sideload fd` (main core)"},
    {"boot auto", "end the debug hold of a boot that found a host (hold: verdict=debug) and let the stored settings policy boot after the usual delay, as with no host (main core)"},
    {"obset", "[<name> <value|-d> [token]]: OpenBoot's NVRAM settings (GUID FD403708-..., ob-* variables) as iBoot's ADT copy holds them: store, generation, one line per variable (read only). With a name and a value (-d deletes) the writer: plan and print the token, with the plan's token write it; only in a build with OB_SETTINGS_WRITE=1 (main core)"},
    {"pmu errcount", "iBoot's boot-error counter in the primary PMU's scratchpad as it reads now (SPMI), and whether this boot has reset it; read only. The boot resets it once at a stable point (the debug hold up, or the guest kernel running): docs/debug-channel.md (main core)"},
    {"hpm vdm", "hpm0's received-VDM registers, read only, one line each, raw bytes as the SPMI register read returns them plus the decode: 0x4f (1-byte and 9-byte read; seq=byte0[7:5] sop=[4:3] n=[2:0], words little endian), 0x4d (rx count, header), 0x4e, 0x14 (11-byte event block), 0x03 mode, 0x1a status; a failed read prints its rc and the next register is read; never writes (main core)"},
    {"hpm", "hpm0, the USB-C port controller the debug link runs through: status, data status (USB2/USB3/DP/Thunderbolt, data role), mode, power state and the mailbox claim as they read now with `cc_only` (a plug and no USB connection: the M1 sees profile B / UFP and no device), the debug-mux arm counters (attempts, ok, failed, the last failure with its code, re-arms, port changes, polls), the arming sequence and the boot's `reset:` lines (iBoot's PMU scratchpad bytes and breadcrumbs); read-only, reads only registers 0x1a, 0x5f, 0x03, 0x20 and 0x08 (main core)"},
#ifdef TB_MON
    {"tb hpm", "<port 2|3> <reg> [len]: Thunderbolt bring-up, read only: one register of the port controller (hpm1 = port 2, hpm2 = port 3) over SPMI, `tb hpm: port=N reg=0xRR len=L data=<hex bytes>` or `... error=<why>`; reg from the fixed list 0x03 0x14 0x1a 0x24 0x28 0x48 0x49 0x59 0x5e 0x5f, len 1..64 (default per register); port 1 (the debug link) is refused before any access; the only bus writes are the select-register write of every HPM register read and one SPMI wake-up of the chip on the first read of a port (not persistent), no HPM write command exists (main core; TB_MON=1 builds)"},
    {"tb ps", "PMGR power words of the ATC1/ATC2 domains and the CIO reconfig register, one line each `tb ps: <name> <addr>=<word>`, read only (main core; TB_MON=1 builds)"},
#ifdef TB_USB_MON
    {"tb usb", "<port 2|3>: direct-USB state of a Type-C port, read only: HPM words (0x03 mode, 0x1a, 0x5f decoded, 0x48, 0x5e, 0x14), PMGR PS words of atc-phyN / usb-drdN / dart-usbN (N = port - 1), and, when they are all ON, the atc-phy USB2 block, pipe handler, dwc3 and xHCI PORTSC words; port 1 (the debug link) is refused (main core; TB_USB_MON=1 builds)"},
#endif
#endif
#ifdef TB_MON_WRITE
    {"tb h3", "<port 2|3>: gate H3, the ATC PHY CIO power-up: PMGR PS words of the port's ATC COMMON / USB_AON / PHYMXWRAP domains on, then the PHY power-up reset steps A1..A8 on the PHY config block with their bounded polls, one line per step (register, written, read back, us), then reads of the top and MXWRAP rows and the PHY teardown; stops at the first poll timeout or fault; ends with `TBV H3 PASS ...` or `TBV H3 FAIL step=<id> ...`. Volatile register writes only; port 1 refused (main core; TB_MON_WRITE=1 builds)"},
    {"tb h4a", "<port 2|3>: gate H4a, ACIO power in the macOS order (CIO, CIO_PCIE, CIO_USB, CIO_AUSS gates of the port's acio node; power only: no reconfig write, no M3 start), then the reconfig register and the first words of the ACIO firmware windows; ends with `TBV H4a PASS ps=... reconfig=... fw_present=<0|1> txt0=0x...` or `TBV H4a FAIL ...`; port 1 refused (main core; TB_MON_WRITE=1 builds)"},
    {"tb off", "<port 2|3>: the way back of `tb h3` / `tb h4a`: the PHY teardown if `tb h3` left it started, then the PMGR domains those commands turned on, released in reverse order (a domain that was already on before is left on); `TBV OFF PASS ...` or `TBV OFF FAIL ...` (main core; TB_MON_WRITE=1 builds)"},
#endif
    {"altboot", "[token]: plan the one-shot macOS boot (alt-boot-volume) and print its token; with the token, write it (main core)"},
    {"test hang-main", "hang the main core (hardware checklist)"},
    {"test fault-main", "fault the main core (hardware checklist)"},
    {NULL, NULL},
};

static const struct mbox_cmd {
    const char *name; /* the words that select it */
    u32 cmd, min_args, max_args;
    bool hw_test; /* needs a lifeline, so DBG_INLINE refuses it */
} mbox_cmds[] = {
    {.name = "log clear", .cmd = DBG_CMD_LOG_CLEAR},
    {.name = "log sync", .cmd = DBG_CMD_LOG_SYNC, .max_args = 1},
    {.name = "uefi prepare", .cmd = DBG_CMD_UEFI_PREPARE, .max_args = 5},
    {.name = "uefi launch", .cmd = DBG_CMD_UEFI_LAUNCH, .max_args = 6},
    {.name = "payload run", .cmd = DBG_CMD_CALL, .min_args = 1, .max_args = 5},
    {.name = "call", .cmd = DBG_CMD_CALL, .min_args = 1, .max_args = 6},
    {.name = "alloc", .cmd = DBG_CMD_ALLOC, .min_args = 1, .max_args = 2},
    {.name = "free", .cmd = DBG_CMD_FREE, .min_args = 1, .max_args = 1},
    {.name = "smp start", .cmd = DBG_CMD_SMP_START},
    {.name = "usb2 start", .cmd = DBG_CMD_USB2_START},
    {.name = "usb2 tick", .cmd = DBG_CMD_USB2_TICK},
    {.name = "sysregs", .cmd = DBG_CMD_SYSREGS},
    {.name = "el1probe hacr", .cmd = DBG_CMD_EL1PROBE_HACR}, /* before "el1probe", like reset */
    {.name = "el1probe reset", .cmd = DBG_CMD_EL1PROBE_RESET}, /* before "el1probe": it would take the word as an argument */
    {.name = "el1probe", .cmd = DBG_CMD_EL1PROBE},
    {.name = "ichprobe smp", .cmd = DBG_CMD_ICHPROBE_SMP, .max_args = 1}, /* before "ichprobe", like hacr/reset */
    {.name = "ichprobe", .cmd = DBG_CMD_ICHPROBE},
#ifdef SMC_PROBE_UI
    {.name = "cpuperf start", .cmd = DBG_CMD_CPUPERF_START},
#endif
#ifdef CPUPERF_RAISE
    {.name = "cpuperf raise", .cmd = DBG_CMD_CPUPERF_RAISE, .min_args = 2, .max_args = 2}, /* before the debug core's own `cpuperf` */
    {.name = "cpuperf apsc off", .cmd = DBG_CMD_CPUPERF_APSC_OFF, .min_args = 1, .max_args = 1},
    {.name = "cpuperf apsc on", .cmd = DBG_CMD_CPUPERF_APSC_ON, .min_args = 1, .max_args = 1},
    {.name = "cpuperf unlatch", .cmd = DBG_CMD_CPUPERF_UNLATCH},
    {.name = "cpuperf bias", .cmd = DBG_CMD_CPUPERF_BIAS, .min_args = 1, .max_args = 1},
#endif
#ifdef CPUPERF_SMC_POKE
    {.name = "cpuperf smc read", .cmd = DBG_CMD_CPUPERF_SMC_READ, .min_args = 1, .max_args = 1},
#endif
#ifdef CPUPERF_FANS
    {.name = "cpuperf fans auto", .cmd = DBG_CMD_CPUPERF_FANS_AUTO},
    {.name = "cpuperf fans curve", .cmd = DBG_CMD_CPUPERF_FANS_CURVE},
    {.name = "cpuperf fans max", .cmd = DBG_CMD_CPUPERF_FANS_MAX},
    {.name = "cpuperf fans hybrid", .cmd = DBG_CMD_CPUPERF_FANS_HYBRID},
#endif
    {.name = "cpuscan prod", .cmd = DBG_CMD_CPUSCAN_PROD, .min_args = 1, .max_args = 1}, /* before "cpuscan", like "ichprobe smp" */
    {.name = "cpuscan", .cmd = DBG_CMD_CPUSCAN, .min_args = 1, .max_args = 1},
#ifdef AGX_FWBOOT
    {.name = "agxfw boot", .cmd = DBG_CMD_AGXFW_BOOT, .max_args = 1},
    {.name = "agxfw poll", .cmd = DBG_CMD_AGXFW_POLL, .min_args = 1, .max_args = 1},
    {.name = "agxfw stat", .cmd = DBG_CMD_AGXFW_STAT},
    {.name = "agxfw log", .cmd = DBG_CMD_AGXFW_LOG},
    {.name = "agxfw dump", .cmd = DBG_CMD_AGXFW_DUMP, .min_args = 2, .max_args = 2},
    {.name = "agxfw devctl", .cmd = DBG_CMD_AGXFW_DEVCTL, .min_args = 1, .max_args = 1},
    {.name = "agxfw dmring", .cmd = DBG_CMD_AGXFW_DMRING, .min_args = 1, .max_args = 1},
    {.name = "agxfw nop", .cmd = DBG_CMD_AGXFW_NOP, .max_args = 1},
    {.name = "agxfw kick", .cmd = DBG_CMD_AGXFW_KICK, .min_args = 2, .max_args = 2},
    {.name = "agxfw gpuon", .cmd = DBG_CMD_AGXFW_GPUON, .min_args = 1, .max_args = 1},
    {.name = "agxfw kern", .cmd = DBG_CMD_AGXFW_KERN, .min_args = 1, .max_args = 2},
    {.name = "agxfw recover", .cmd = DBG_CMD_AGXFW_RECOVER, .min_args = 0, .max_args = 2},
    {.name = "agxfw render", .cmd = DBG_CMD_AGXFW_RENDER, .min_args = 1, .max_args = 2},
    {.name = "agxfw pwrsrc", .cmd = DBG_CMD_AGXFW_PWRSRC, .min_args = 0, .max_args = 0},
    {.name = "agxfw dvfs", .cmd = DBG_CMD_AGXFW_DVFS, .min_args = 1, .max_args = 2},
    {.name = "agxfw stop", .cmd = DBG_CMD_AGXFW_STOP, .min_args = 0, .max_args = 2},
    {.name = "agxfw restart", .cmd = DBG_CMD_AGXFW_RESTART, .min_args = 1, .max_args = 2},
#endif
#ifdef TSO_GUEST
    {.name = "tsoh2a", .cmd = DBG_CMD_TSOH2A},
    {.name = "actlr-try", .cmd = DBG_CMD_ACTLR_TRY}, /* after "tsoh2a", like it: TSO_GUEST=1 builds only */
#endif
#ifdef WLAN_UP
    {.name = "wlan up", .cmd = DBG_CMD_WLAN_UP, .max_args = 1},
    {.name = "wlan port", .cmd = DBG_CMD_WLAN_PORT, .max_args = 1},
    {.name = "wlan cfg", .cmd = DBG_CMD_WLAN_CFG},
    {.name = "wlan log", .cmd = DBG_CMD_WLAN_LOG, .max_args = 1},
    {.name = "wlan rom", .cmd = DBG_CMD_WLAN_ROM, .max_args = 1},
    {.name = "wlan boot", .cmd = DBG_CMD_WLAN_BOOT, .min_args = 1, .max_args = 2},
    {.name = "wlan stat", .cmd = DBG_CMD_WLAN_STAT, .min_args = 1, .max_args = 2},
    {.name = "wlan reenum", .cmd = DBG_CMD_WLAN_REENUM, .max_args = 1},
    {.name = "wlan fn", .cmd = DBG_CMD_WLAN_FN, .min_args = 1, .max_args = 3},
#endif
    {.name = "nvram", .cmd = DBG_CMD_NVRAM},
    {.name = "bootvol", .cmd = DBG_CMD_BOOTVOL},
    {.name = "pmu errcount", .cmd = DBG_CMD_PMU_ERRCOUNT},
    {.name = "hpm vdm", .cmd = DBG_CMD_HPM_VDM}, /* before "hpm": the first name that matches wins */
    {.name = "hpm", .cmd = DBG_CMD_HPM},
#ifdef TB_MON
    {.name = "tb", .cmd = DBG_CMD_TB, .min_args = 1, .max_args = 4},
#endif
    {.name = "altboot", .cmd = DBG_CMD_ALTBOOT, .max_args = 1},
    {.name = "obset", .cmd = DBG_CMD_OBSET, .max_args = 3},
    {.name = "boot auto", .cmd = DBG_CMD_BOOT_AUTO},
    {.name = "sideload fd", .cmd = DBG_CMD_SIDELOAD_FD, .min_args = 2, .max_args = 2},
    {.name = "sideload image", .cmd = DBG_CMD_SIDELOAD_IMAGE, .min_args = 2, .max_args = 2},
    {.name = "test hang-main", .cmd = DBG_CMD_TEST_HANG, .hw_test = true},
    {.name = "test fault-main", .cmd = DBG_CMD_TEST_FAULT, .hw_test = true},
};

static void __attribute__((format(printf, 2, 3))) put(struct dbg_mon_out *o, const char *fmt, ...)
{
    u32 left = o->max - o->len;
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = dbg_vsnprintf(o->buf + o->len, left, fmt, ap);
    va_end(ap);
    o->len += (u32)n < left ? (u32)n : (left ? left - 1 : 0);
}

#ifdef AGX_FWBOOT
static void agxfw_print_log(struct dbg_mon_out *out, u64 addr, u64 len)
{
    u32 room = out->max > out->len + 64 ? out->max - out->len - 64 : 0;
    u32 n = len < room ? (u32)len : room;

    if (n == 0 || dbg_mem_read(addr, out->buf + out->len, n)) {
        put(out, "agxfw: log at 0x%lx (+%lu) not printed\n", (unsigned long)addr, (unsigned long)len);
        return;
    }
    out->len += n;
    if (n < len)
        put(out, "\nagxfw: log cut, %lu of %lu bytes (use `agxfw log`)\n", (unsigned long)n, (unsigned long)len);
}
#endif

#ifdef TSO_GUEST
/* One H2a D0 line; a field whose guarded read faulted prints "undef" so a missing encoding is explicit.
 * The hcr field is the bank-semantics label: the line prints its bit 34 as e2h= (see the tsoh2a help text). */
static void put_tso_h2a_row(struct dbg_mon_out *out, u32 cpu, const struct tso_h2a_row *r)
{
    put(out, "TSO-H2A cpu=%u", cpu);
    for (u32 i = 0; i < TSO_H2A_NREGS; i++) {
        if (i == TSO_H2A_R_HCR) {
            if (r->valid & BIT(i))
                put(out, " e2h=%lu", (r->val[i] >> 34) & 1);
            else
                put(out, " e2h=undef");
            continue;
        }
        if (r->valid & BIT(i))
            put(out, " %s=0x%lx", tso_h2a_reg_name(i), r->val[i]);
        else
            put(out, " %s=undef", tso_h2a_reg_name(i));
    }
    put(out, "\n");
}
/*
 * The H2a answer's second half: the rows the main core filled (tso_h2a.c), one stable line per valid core in cpu
 * order, read without a lock — the mbox answer's acquire orders them after the main core's writes. The reserved
 * debug core is not in the table: its line went out first, from its own MRS (mbox_exec's TSOH2A pre-step).
 */
static void tsoh2a_print_rows(struct dbg_mon *m, struct dbg_mon_out *out, u64 rows_addr)
{
    for (u32 cpu = 0; cpu < MAX_CPUS; cpu++) {
        struct tso_h2a_row r;

        if (cpu == m->env.mbox->cfg.dbg_cpu)
            continue; /* the own row printed before the post */
        if (dbg_mem_read(rows_addr + (u64)cpu * sizeof r, &r, sizeof r))
            continue;
        if (r.state == TSO_H2A_UNUSED)
            continue;
        if (r.state != TSO_H2A_DONE) {
            put(out, "TSO-H2A cpu=%u absent\n", cpu);
            continue;
        }
        put_tso_h2a_row(out, cpu, &r);
    }
}
#endif

static int bad_args(struct dbg_mon_out *out)
{
    put(out, "bad arguments (monitor help)\n");
    return MON_ERR;
}

static int fault(struct dbg_mon_out *out)
{
    put(out, "fault ESR 0x%lx\n", dbg_guard_last_esr());
    return MON_ERR;
}

static bool is(const char *a, const char *b)
{
    return !dbg_strcmp(a, b);
}

/* Decimal, or hex with 0x. */
static bool num(const char *s, u64 *v)
{
    u32 base = 10;
    u64 x = 0;

    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        s += 2;
    }
    if (!*s)
        return false;
    for (; *s; s++) {
        int d = dbg_hex_val(*s);

        if (d < 0 || (u32)d >= base)
            return false;
        x = x * base + d;
    }
    *v = x;
    return true;
}

/* An address argument: a number, or `win` for the base of the sideload window (it differs from boot to boot; false when this boot has none) */
static bool addr_arg(const struct dbg_mon *m, const char *s, u64 *v)
{
    const struct dbg_sideload_win *w = &m->env.link->tadfu.win;

    if (!is(s, "win"))
        return num(s, v);
    if (!w->size)
        return false;
    *v = w->base;
    return true;
}

static bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* Splits s in place at white space. The count, or -1 for more than ARGV_MAX words. */
static int tokenize(char *s, char *argv[])
{
    int argc = 0;

    while (*s) {
        while (is_space(*s))
            *s++ = 0;
        if (!*s)
            break;
        if (argc == ARGV_MAX)
            return -1;
        argv[argc++] = s;
        while (*s && !is_space(*s))
            s++;
    }
    return argc;
}

/* How many words of argv are the space-separated words of name, or 0 if they differ. */
/* A signed decimal or 0x number (cpuperf bias): an optional '-' and then what num takes, at most 31 bits of magnitude. */
static bool snum(const char *s, u64 *v)
{
    bool neg = s[0] == '-';
    u64 x;

    if (!num(s + (neg ? 1 : 0), &x) || x > 0x7fffffffu)
        return false;
    *v = neg ? (u64)(-(s64)x) : x;
    return true;
}

static int words(const char *name, int argc, char **argv)
{
    int n = 0;

    while (*name) {
        u32 len = 0;

        while (name[len] && name[len] != ' ')
            len++;
        if (n >= argc || dbg_strncmp(argv[n], name, len) || argv[n][len])
            return 0;
        n++;
        name += len + (name[len] ? 1 : 0);
    }
    return n;
}

static u32 age_ms(u64 now, u64 then)
{
    return (now - then) / dbg_ticks_per_ms();
}

static void note_ctx(struct dbg_mon *m, u64 now)
{
    u32 seq = __atomic_load_n(&m->env.mbox->main_ctx_seq, __ATOMIC_ACQUIRE);

    if (seq != m->ctx_seq) {
        m->ctx_seq = seq;
        m->ctx_at = now;
    }
}

static struct wdt_banks wdt_banks(const struct dbg_mon *m)
{
    const volatile struct dbg_cfg *c = &m->env.mbox->cfg;

    return (struct wdt_banks){c->wdt_bank0, c->wdt_bank2, c->wdt_bank3};
}

static void after_ms(struct dbg_mon *m, u32 action, u64 now, u32 ms)
{
    m->action = action;
    m->action_at = now + (u64)ms * dbg_ticks_per_ms();
}

static void run_action(struct dbg_mon *m, u64 now)
{
    u32 action = m->action;

    if (!action || (s64)(now - m->action_at) < 0)
        return;
    m->action = MON_ACT_NONE;
    if (action == MON_ACT_USB_RESTART) {
#if DBG_GADGET
        int ret = dwc3_restart(m->env.usb, now);

        if (ret) /* the link is down; dwc3_watchdog goes on trying */
            dbg_trace("mon: usb reset failed, %d", ret);
#endif
        return;
    }
#if defined(SMC_RESTART) && defined(CPUPERF_RAISE)
    if (action == MON_ACT_REBOOT_ASK) { /* the platform restart (smc_restart.h) is run by the guard's host: ask it through the guard request word (cpuperf_greq.h) */
        u32 seq;

        if (!cpuperf_greq_post((u64 *)&m->env.mbox->guard_req, CPUPERF_GREQ_RESTART, 0, &seq)) {
            m->restart_seq = seq;
            after_ms(m, MON_ACT_REBOOT_CLAIM, now, RESTART_CLAIM_MS);
            return;
        }
    } else if (action == MON_ACT_REBOOT_CLAIM) {
        u64 ack = __atomic_load_n(&m->env.mbox->guard_ack, __ATOMIC_ACQUIRE);

        if (cpuperf_greq_seq(ack) == m->restart_seq && cpuperf_greq_val(ack) == CPUPERF_GREQ_RC_RESTARTING) { /* taken: the host restarts the platform, the watchdog is the net */
            after_ms(m, MON_ACT_REBOOT, now, RESTART_RUN_MS);
            return;
        }
    }
#endif
    { /* MON_ACT_REBOOT, or the SMC restart was not taken in time: the watchdog, from this core, whatever the main core is doing */
        struct wdt_banks b = wdt_banks(m);

        wdt_reboot_seq(&b, dbg_wr32);
    }
}

static void after(struct dbg_mon *m, u32 action, u64 now)
{
    after_ms(m, action, now, ACTION_MS);
}

static int cmd_help(struct dbg_mon_out *out)
{
    for (const struct mon_cmd *c = mon_cmds; c->name; c++)
        put(out, "%s  %s\n", c->name, c->help);
    return MON_OK;
}

static const char *ctx_kind(u32 kind)
{
    return kind == DBG_CTX_FAULT ? "fault" : kind == DBG_CTX_CHECKPOINT ? "checkpoint" : "none";
}

#if defined(HWPROBE) && defined(AGX_LOG_IN_INFO)
/* defined with the HWPROBE helpers below (they sit later in this file than cmd_info) */
static void info_append_agxlog(struct dbg_mon_out *out);
#endif

static int cmd_info(struct dbg_mon *m, struct dbg_mon_out *out, u64 now)
{
    const volatile struct dbg_mbox *mb = m->env.mbox;
    const volatile struct dbg_cfg *c = &mb->cfg;
#if DBG_GADGET
    const struct dbg_dwc3_stats *u = &m->env.usb->stats;
    const struct dbg_link_stats *k = &m->env.link->st;
#endif

    note_ctx(m, now);
    put(out, "build: %s\n", (const char *)c->build_id);
    put(out, "chip: 0x%x\n", c->chip_id);
    put(out, "debug cpu: %u mpidr 0x%lx\n", c->dbg_cpu, c->dbg_mpidr);
    put(out, "main: %s hb age %u ms\n", dbg_stage_name(mb->main_stage),
        age_ms(now, m->env.stall->hb_changed_at));
    if (mb->hold_line[0]) { /* the hold's record, copied by dbg_prepare: the verdict and why, readable after the fact */
        char hl[sizeof mb->hold_line];
        u32 hn = 0;

        for (; hn < sizeof hl - 1 && mb->hold_line[hn]; hn++)
            hl[hn] = mb->hold_line[hn];
        hl[hn] = 0;
        put(out, "%s\n", hl);
    }
    if (mb->hold_log[0]) { /* the hold's cfg and diag lines, which the lifeline ring may have lapped by now */
        const volatile char *t = mb->hold_log;

        for (u32 i = 0; i < sizeof mb->hold_log && t[i] && out->len + 1 < out->max; i++)
            out->buf[out->len++] = t[i];
    }
    put(out, "ctx: %s age %u ms\n", ctx_kind(mb->main_ctx.kind), age_ms(now, m->ctx_at));
    put(out, "uptime: %u s\n", (u32)(now / (dbg_ticks_per_ms() * 1000)));
#if DBG_GADGET
    put(out, "usb: configured=%u resets=%u restarts=%u cmd_timeouts=%u unhandled=%u\n",
        dwc3_configured(m->env.usb), u->resets, u->restarts, u->cmd_timeouts, u->unhandled);
    (void)k;
    put(out, "kis:");
#else
    put(out, "usb: no gadget in this image (DBG_GADGET=0)\n");
    put(out, "kis:");
#endif
#ifdef NATIVE_KIS
    put(out, " native=%s", native_state_name((enum native_state)mb->native_state));
#endif
    put(out, "\n");
    put(out, "console: con_drop=%u\n", mb->con_drop);
    put(out, "crashes: %u\n", *m->env.crashes);
    put(out, "serror: %s\n", dbg_serror_pending() ? "pending" : "clear");
#if defined(HWPROBE) && defined(AGX_LOG_IN_INFO)
    /* H2-INIT6 info-at-stop: append the validated KMD P-LOG answer, the same read-only reader (and the same
     * rd/gate callbacks and validation/fault stops) as `hwprobe agxlog`, so a failure capture that runs
     * `info` (info-at-stop.txt) sees the agxkmd log without any launcher or health-extra. Compiled in only
     * with AGX_LOG_IN_INFO=1 (and HWPROBE=1); every other build's reply ends at the serror line. */
    info_append_agxlog(out);
#endif
    return MON_OK;
}

/* The last bytes of the lifeline ring, which the writer may be lapping: what is read is what is there. */
static int cmd_log(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    const volatile lifeline_log_t *ring = m->env.ring;
    u64 want = TAIL_BYTES, end = ring->write_off, n, pos;

    if (argc > 2 || (argc == 2 && !num(argv[1], &want)))
        return bad_args(out);
    n = want < end ? want : end;
    if (n > LIFELINE_LOG_DATA)
        n = LIFELINE_LOG_DATA;
    if (n > out->max - out->len)
        n = out->max - out->len;
    dbg_dc_civac((const void *)ring->data, LIFELINE_LOG_DATA);
    for (pos = end - n; pos < end; pos++)
        out->buf[out->len++] = ring->data[pos % LIFELINE_LOG_DATA];
    return MON_OK;
}

/* `log verbose [<subsystem> <on|off>]`: the mask word of the main image (log_verbose.h), where mbox->log_verbose says it is. */
static int cmd_log_verbose(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    u64 addr = m->env.mbox->log_verbose;
    u32 mask, bits = 0;

    if (argc != 2 && argc != 4)
        return bad_args(out);
    if (argc == 4) {
        bits = lv_bits(argv[2]);
        if (!bits || (!is(argv[3], "on") && !is(argv[3], "off")))
            return bad_args(out);
    }
    if (!addr) {
        put(out, "log: no verbose mask (the main core has not published it)\n");
        return MON_ERR;
    }
    if (dbg_mem_read(addr, &mask, sizeof mask))
        return fault(out);
    if (bits) {
        mask = is(argv[3], "on") ? mask | bits : mask & ~bits;
        if (dbg_mem_write(addr, &mask, sizeof mask))
            return fault(out);
    }
    put(out, "log: verbose mtp=%s usb=%s dockch=%s\n", mask & LV_MTP ? "on" : "off", mask & LV_USB ? "on" : "off", mask & LV_DOCKCH ? "on" : "off");
    return MON_OK;
}

static int cmd_dbglog(struct dbg_mon_out *out)
{
    const struct dbg_ring *t = dbg_trace_ring();
    u64 cursor = t->write_off > TAIL_BYTES ? t->write_off - TAIL_BYTES : 0;

    out->len += dbg_ring_read(t, &cursor, out->buf + out->len, out->max - out->len);
    return MON_OK;
}

static int cmd_fb(struct dbg_mon *m, struct dbg_mon_out *out)
{
    const volatile struct dbg_cfg *c = &m->env.mbox->cfg;
    u64 base = c->fb_base, bytes = c->fb_stride * c->fb_height;

    put(out, "fb: base=0x%lx stride=%lu width=%lu height=%lu depth=0x%lx bytes=0x%lx\n", base,
        c->fb_stride, c->fb_width, c->fb_height, c->fb_depth, bytes);
    put(out, "fbconv: shadow=0x%lx frames=%lu last_ms=%u max_ms=%u slice_max_us=%u\n", m->env.mbox->fb_shadow,
        m->env.mbox->fbconv_frames, m->env.mbox->fbconv_last_ms, m->env.mbox->fbconv_max_ms,
        m->env.mbox->fbconv_slice_max_us);
    put(out, "zc=%u fb=0x%lx\n", m->env.mbox->zc_state, m->env.mbox->zc_fb);
    put(out, "lldb: memory read --binary --force -o fb.bin -c 0x%lx 0x%lx\n", bytes, base);
    return MON_OK;
}

/* The fbshot source: the framebuffer in DRAM, read where the other cores may have written it. */
struct fb_rd {
    u64 base, stride;
};

static int fb_row(void *ctx, u32 y, u32 x0, u32 step, u32 n, u32 *dst)
{
    const struct fb_rd *f = ctx;
    u64 first = f->base + (u64)y * f->stride + (u64)x0 * 4, last = first + (u64)(n - 1) * step * 4, v;

    /* A cache op on a bad line faults outside the guard, so a guarded read probes both ends first. DC CIVAC
     * (clean and invalidate, never invalidate alone) then drops the lines of the span, so none of the reads
     * below can return a line the debug core cached earlier. */
    if (dbg_mmio_read(first, 4, &v) || dbg_mmio_read(last, 4, &v))
        return DBG_EFAULT;
    u64 line = first & ~63ULL; /* from the start of the first line, so the last one is covered too */
    dbg_dc_civac((const void *)line, last + 4 - line);
    for (u32 i = 0; i < n; i++) {
        if (dbg_mmio_read(first + (u64)i * step * 4, 4, &v))
            return DBG_EFAULT;
        dst[i] = v;
    }
    /* And again after the reads: the zero-copy GOP is mapped non-cacheable by the guest, and the clean lines the reads
     * just filled would be a mismatched-attribute alias of it (the same stale-line hazard, in this core's cache). */
    dbg_dc_civac((const void *)line, last + 4 - line);
    return DBG_OK;
}

/* One pass in the monitor call: a few hundred thousand 4-byte reads, tens of ms. The time goes to the trace. */
static int cmd_fbshot(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    const volatile struct dbg_cfg *c = &m->env.mbox->cfg;
    u64 scale = FBSHOT_SCALE_DEFAULT, base, src, stride, width, height, depth, t0 = dbg_now();
    bool shadow = argc > 1 && is(argv[1], "shadow"), gop = argc > 1 && is(argv[1], "gop");
    int sc = shadow || gop ? 2 : 1; /* the scale's argv index */
    struct fbshot_out res;
    struct fb_rd rd;
    int rc;

    if (argc > sc + 1 ||
        (argc == sc + 1 && (!num(argv[sc], &scale) || scale < FBSHOT_SCALE_MIN || scale > FBSHOT_SCALE_MAX)))
        return bad_args(out);
    if (shadow && !m->env.mbox->fb_shadow) {
        put(out, "fbshot: no shadow framebuffer\n");
        return MON_ERR;
    }
    if (gop && !m->env.mbox->zc_fb) {
        put(out, "fbshot: no zero-copy GOP\n");
        return MON_ERR;
    }
    /* dbg_republish_fb zeroes fb_base while it changes the geometry: one consistent snapshot, or none */
    base = c->fb_base;
    dbg_dmb();
    stride = c->fb_stride, width = c->fb_width, height = c->fb_height, depth = c->fb_depth & 0xff;
    dbg_dmb();
    if (!base || c->fb_base != base || !width || !height) {
        put(out, "fbshot: no framebuffer (not set, or its geometry is changing)\n");
        return MON_ERR;
    }
    src = base;
    if (shadow || gop) { /* x8r8g8b8 (the zero-copy GOP is BGRA, the same bytes), a row of width * 4 bytes: the scanout's depth and stride do not describe it */
        src = shadow ? m->env.mbox->fb_shadow : m->env.mbox->zc_fb;
        stride = width * 4;
        depth = 32;
    }
    if (depth != 30 && depth != 32) {
        put(out, "fbshot: depth 0x%lx is not 30 or 32\n", depth);
        return MON_ERR;
    }
    /* The geometry is OpenBoot's own (the boot framebuffer, an iBoot carveout above the DRAM ranges the clamp knows),
     * and every read below is guarded, so only the stride is checked here. */
    if (stride < width * 4) {
        put(out, "fbshot: framebuffer 0x%lx stride is short\n", base);
        return MON_ERR;
    }
    rd = (struct fb_rd){src, stride};
    rc = fbshot_encode(&(struct fbshot_src){fb_row, &rd, width, height, depth == 30}, scale, m->env.shot,
                       m->env.shot_size, &res);
    if (rc == FBSHOT_ERR_READ)
        return fault(out);
    if (rc == FBSHOT_ERR_GEOM) {
        put(out, "fbshot: scale %lu gives a %ux%u picture, which is empty or over %u pixels wide\n", scale,
            res.w, res.h, FBSHOT_MAX_W);
        return MON_ERR;
    }
    if (rc == FBSHOT_ERR_SIZE) {
        put(out, "fbshot: the %ux%u picture does not fit %u bytes, use a larger scale\n", res.w, res.h,
            m->env.shot_size);
        return MON_ERR;
    }
    if (c->fb_base != base) {
        put(out, "fbshot: the framebuffer changed while it was read, try again\n");
        return MON_ERR;
    }
    put(out, "fbshot: w=%u h=%u fmt=rgb565-rle scale=%lu bytes=%u addr=0x%lx crc32=0x%08x\n", res.w, res.h,
        scale, res.bytes, m->env.shot_addr, dbg_crc32(0, m->env.shot, res.bytes));
    dbg_trace("fbshot: %ux%u scale %lu, %u bytes, %u ms", res.w, res.h, scale, res.bytes,
              (u32)((dbg_now() - t0) / dbg_ticks_per_ms()));
    return MON_OK;
}

static int cmd_base(struct dbg_mon *m, struct dbg_mon_out *out)
{
    u64 base = m->env.mbox->cfg.image_base;

    put(out, "base: 0x%lx\n", base);
    put(out, "lldb: target modules load --file openboot.elf --slide 0x%lx\n", base);
    return MON_OK;
}

static int cmd_bootargs(struct dbg_mon *m, struct dbg_mon_out *out)
{
    const volatile struct dbg_cfg *c = &m->env.mbox->cfg;
    struct boot_args ba = {0};
    u32 len = c->boot_args_len, cmd_len, flags_at;

    if (len > sizeof ba)
        len = sizeof ba;
    for (u32 i = 0; i < len; i++)
        ((u8 *)&ba)[i] = c->boot_args[i];
    put(out, "revision: %u\nversion: %u\n", ba.revision, ba.version);
    put(out, "virt_base: 0x%lx\nphys_base: 0x%lx\nmem_size: 0x%lx\ntop_of_kdata: 0x%lx\n", ba.virt_base,
        ba.phys_base, ba.mem_size, ba.top_of_kernel_data);
    put(out, "video: base=0x%lx display=0x%lx stride=0x%lx width=%lu height=%lu depth=0x%lx\n",
        ba.video.base, ba.video.display, ba.video.stride, ba.video.width, ba.video.height,
        ba.video.depth);
    put(out, "machine_type: %u\ndevtree: 0x%lx\ndevtree_size: 0x%x\n", ba.machine_type,
        (u64)ba.devtree, ba.devtree_size);
    cmd_len = ba.revision == 1 ? CMDLINE_LENGTH_RV1
              : ba.revision == 2 ? CMDLINE_LENGTH_RV2
                                 : CMDLINE_LENGTH_RV3;
    put(out, "cmdline: %.*s\n", (int)cmd_len, ba.rv3.cmdline);
    /* the copy in the config page is 1024 bytes, so a revision 3 boot_flags is not in it */
    flags_at = __builtin_offsetof(struct boot_args, rv1) + cmd_len;
    if (len >= flags_at + 16) {
        const u64 *f = (const u64 *)((const u8 *)&ba + flags_at);

        put(out, "boot_flags: 0x%lx\nmem_size_act: 0x%lx\n", f[0], f[1]);
    }
    return MON_OK;
}

static int cmd_el2diag(struct dbg_mon *m, struct dbg_mon_out *out)
{
    u64 base = m->env.mbox->cfg.el2diag_base;
    u8 b[EL2DIAG_BYTES];

    if (dbg_mem_read(base, b, sizeof b))
        return fault(out);
    for (u32 off = 0; off < sizeof b; off += 16) {
        put(out, "%016lx:", base + off);
        for (u32 i = 0; i < 16; i++)
            put(out, " %02x", b[off + i]);
        put(out, "\n");
    }
    return MON_OK;
}

#ifdef EL2_STATUS_HAS_VGIC_RUNTIME
static const char *const exit_class_name[EL2_EXIT_CLASSES] = {
    [EL2_EXIT_SYNC] = "sync", [EL2_EXIT_IRQ] = "irq", [EL2_EXIT_FIQ] = "fiq", [EL2_EXIT_SERR] = "serr"};
#endif

/* `el2 lat` (all-cores plan T5): the tick work and vtimer latency counters of el2_lat.h, one line per CPU that ran, then the launch helper's. Each row is copied once. */
static int cmd_el2lat(struct dbg_mon *m, struct dbg_mon_out *out)
{
    u64 base = m->env.mbox->el2_lat;

    if (!base) {
        put(out, "el2 lat: not resident\n");
        return MON_OK;
    }
    for (u32 i = 0; i < EL2_LAT_ROWS; i++) {
        struct el2_lat_row r;

        if (dbg_mem_read(base + (u64)i * sizeof r, &r, sizeof r))
            return fault(out);
        if (i == EL2_LAT_HELPER_ROW) {
            if (r.work.n)
                put(out, "lat helper work n=%lu max=%lu mean=%lu\n", r.work.n, r.work.max_us, el2_lat_mean(&r.work));
            continue;
        }
        if (!r.work.n && !r.vt.n)
            continue;
        put(out, "lat cpu%u work n=%lu max=%lu mean=%lu hist=%u/%u/%u/%u/%u vt n=%lu max=%lu hist=%u/%u/%u/%u/%u\n", i, r.work.n, r.work.max_us, el2_lat_mean(&r.work),
            r.work.hist[0], r.work.hist[1], r.work.hist[2], r.work.hist[3], r.work.hist[4], r.vt.n, r.vt.max_us, r.vt.hist[0], r.vt.hist[1], r.vt.hist[2], r.vt.hist[3], r.vt.hist[4]);
    }
    return MON_OK;
}

static int cmd_el2(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    u64 base = m->env.mbox->el2_status;
    struct el2_status s;
    u64 n = 0;

    if (argc == 2 && is(argv[1], "lat"))
        return cmd_el2lat(m, out);
    if (argc > 2 || (argc > 1 && (!num(argv[1], &n) || n >= EL2_STATUS_VCPUS)))
        return bad_args(out);
    if (!base) {
        put(out, "el2: not resident\n");
        return MON_OK;
    }
    if (dbg_mem_read(base, &s, sizeof s))
        return fault(out);
    if (n) {
        /* vCPU 0's page lists the others': the same page, read from that address */
        base = s.vcpu_status[n];
        if (!base) {
            put(out, "el2: vcpu%lu has no status page\n", n);
            return MON_ERR;
        }
        if (dbg_mem_read(base, &s, sizeof s))
            return fault(out);
    }
    if (s.magic != EL2_STATUS_MAGIC) {
        put(out, "el2: bad magic 0x%lx\n", s.magic);
        return MON_ERR;
    }
    put(out, "el2: magic ok, version %u, policy 0x%x\n", s.version, s.policy);
#define COUNTER(name) put(out, #name ": %lu\n", s.name)
    COUNTER(ticks);
    COUNTER(fiq_inject);
    COUNTER(fiq_done);
    COUNTER(fiq_spurious);
    COUNTER(fiq_cntv);
    COUNTER(fiq_other);
    COUNTER(hvc_psci);
    COUNTER(hvc_denied);
    COUNTER(hvc_unknown);
    COUNTER(pmu_traps);
    COUNTER(irq_ignored);
    COUNTER(pmu_emulated);
    COUNTER(pmu_fast);
    COUNTER(sync_fast);
    COUNTER(fast_forced);
    COUNTER(eret_fast);
    COUNTER(s2_passthrough);
    COUNTER(s2_other);
#undef COUNTER
    put(out, "vbar_tracked: 0x%lx\n", s.vbar_tracked);
    for (u32 i = 0; i < 8; i++) {
        u32 e = s.pmu_enc[i];

        if (s.pmu_cnt[i])
            put(out, "pmu s%u_%u_c%u_c%u_%u: %u\n", (e >> 16) & 0xf, (e >> 12) & 0xf, (e >> 8) & 0xf,
                (e >> 4) & 0xf, e & 0xf, s.pmu_cnt[i]);
    }
    put(out, "last_esr: 0x%lx\nlast_elr: 0x%lx\nlast_far: 0x%lx\npcs_addr: 0x%lx\n", s.last_esr, s.last_elr,
        s.last_far, s.pcs_addr);
    put(out, "s2_entry: 0x%lx\ns2_at_par: 0x%lx\ns2_hcr: 0x%lx\ns2_vtcr: 0x%lx\n"
             "s2_vttbr: 0x%lx\ns2_l1_desc: 0x%lx\nlast_hpfar: 0x%lx\n",
        s.s2_entry, s.s2_at_par, s.s2_hcr, s.s2_vtcr, s.s2_vttbr, s.s2_l1_desc, s.last_hpfar);
    put(out, "s2_undef_calls: %lu\ns2_undef_reject: %lu\ns2_undef_insn: 0x%lx\n", s.s2_undef_calls,
        s.s2_undef_reject, s.s2_undef_insn);
    put(out, "s2_eret: %lu\n", s.s2_eret);
    put(out, "s2_rearm: %lu\n", s.s2_rearm);
#ifdef EL2_STATUS_HAS_PROXY_STEP
    put(out, "proxy_displaced: %lu\nproxy_restore_fallback: %lu\n", s.proxy_displaced, s.proxy_restore_fallback);
#endif
#ifdef EL2_STATUS_HAS_S2_SPLIT
    put(out, "s2_splits: %lu\ns2_split_retry: %lu\ns2_pool_tables: %lu\ns2_pool_used: %lu\n", s.s2_splits,
        s.s2_split_retry, s.s2_pool_tables, s.s2_pool_used);
    put(out, "s2_fatal_kind: %lu\ns2_fatal_ipa: 0x%lx\n", s.s2_fatal_kind, s.s2_fatal_ipa);
#endif
#ifdef EL2_STATUS_HAS_VCPU
    /* One row per vCPU, from its own status page (vCPU0's lists them): the splits it took and the IPA and ESR of the latest. */
    u64 pmu_all = 0, pmu_fast_all = 0, sync_fast_all = 0, forced_all = 0, eret_fast_all = 0;
    bool pmu_seen = false;

    for (u32 i = 0; i < EL2_STATUS_VCPUS; i++) {
        struct {
            u64 idx, vsplits, split_ipa, split_esr;
        } vs;
        u64 pmu, pmu_fast, sync_fast, forced, eret_fast;

        if (!s.vcpu_status[i])
            continue;
        if (dbg_mem_read(s.vcpu_status[i] + offsetof(struct el2_status, vcpu_idx), &vs, sizeof vs)) {
            put(out, "vcpu%u: unreadable\n", i);
            continue;
        }
        put(out, "vcpu%u: splits=%lu ipa=0x%lx esr=0x%lx\n", i, vs.vsplits, vs.split_ipa, vs.split_esr);
        if (!dbg_mem_read(s.vcpu_status[i] + offsetof(struct el2_status, pmu_emulated), &pmu, sizeof pmu) &&
            !dbg_mem_read(s.vcpu_status[i] + offsetof(struct el2_status, pmu_fast), &pmu_fast, sizeof pmu_fast) &&
            !dbg_mem_read(s.vcpu_status[i] + offsetof(struct el2_status, sync_fast), &sync_fast, sizeof sync_fast) &&
            !dbg_mem_read(s.vcpu_status[i] + offsetof(struct el2_status, fast_forced), &forced, sizeof forced) &&
            !dbg_mem_read(s.vcpu_status[i] + offsetof(struct el2_status, eret_fast), &eret_fast, sizeof eret_fast)) {
            pmu_all += pmu;
            pmu_fast_all += pmu_fast;
            sync_fast_all += sync_fast;
            forced_all += forced;
            eret_fast_all += eret_fast;
            pmu_seen = true;
        }
    }
    if (pmu_seen) {
        put(out, "pmu_all: emulated=%lu fast=%lu\n", pmu_all, pmu_fast_all);
        put(out, "sync_all: fast=%lu forced=%lu eret=%lu\n", sync_fast_all, forced_all, eret_fast_all);
    }
#endif
    put(out, "s2_open_vbar: 0x%lx\ns2_open_el1_elr: 0x%lx\n", s.s2_open_vbar, s.s2_open_el1_elr);
    put(out, "s2_vbar_history_pos: %lu\n", s.s2_vbar_history_pos);
    for (u32 i = 0; i < 8 && i < s.s2_vbar_history_pos; i++)
        put(out, "s2_vbar_history[%u]: 0x%lx\n", i, s.s2_vbar_history[i]);
    put(out, "vgic_mmio_read: %lu\nvgic_mmio_write: %lu\nvgic_mmio_reject: %lu\n"
             "vgic_mmio_last: 0x%lx\nvgic_icc_trap: %lu\n",
        s.vgic_mmio_read, s.vgic_mmio_write, s.vgic_mmio_reject, s.vgic_mmio_last, s.vgic_icc_trap);
#ifdef EL2_STATUS_HAS_VGIC_ICC_FIRST
    put(out, "vgic_icc_first: %lu\nvgic_icc_first_esr: 0x%lx\n",
        s.vgic_icc_first, s.vgic_icc_first_esr);
#endif
#ifdef EL2_STATUS_HAS_VGIC_MAINT
    put(out, "vgic_maint_eoi: %lu\nvgic_maint_eoicount: %lu\nvgic_maint_npie: %lu\n"
             "vgic_maint_lrenpie: %lu\nvgic_maint_uie: %lu\nvgic_maint_unknown: %lu\n"
             "vgic_maint_unknown_misr: 0x%lx\nirq_unknown_streak_max: %lu\nvgic_icc_unexp_esr: 0x%lx\n",
        s.vgic_maint_eoi, s.vgic_maint_eoicount, s.vgic_maint_npie, s.vgic_maint_lrenpie, s.vgic_maint_uie,
        s.vgic_maint_unknown, s.vgic_maint_unknown_misr, s.irq_unknown_streak_max, s.vgic_icc_unexp_esr);
#endif
#ifdef EL2_STATUS_HAS_VGIC_TIMER
    put(out, "fiq_cntp: %lu\nvgic_ppi_inject_cntp: %lu\nvgic_ppi_inject_cntv: %lu\nvgic_isenabler0: 0x%lx\n",
        s.fiq_cntp, s.vgic_ppi_inject_cntp, s.vgic_ppi_inject_cntv, s.vgic_isenabler0);
#endif
#ifdef EL2_STATUS_HAS_VGIC_SGI_WFI
    put(out, "vgic_sgi_trap: %lu\nvgic_sgi_self: %lu\nvgic_sgi_remote_reject: %lu\nwfi_traps: %lu\n"
             "wfi_waiting_now: %lu\n",
        s.vgic_sgi_trap, s.vgic_sgi_self, s.vgic_sgi_remote_reject, s.wfi_traps, s.wfi_waiting_now);
#endif
#ifdef EL2_STATUS_HAS_VGIC_LR
    put(out, "vgic_lr_fill: %lu\nvgic_lr_fold: %lu\nvgic_lr_refill: %lu\nvgic_vmcr: 0x%lx\n",
        s.vgic_lr_fill, s.vgic_lr_fold, s.vgic_lr_refill, s.vgic_vmcr);
#endif
#ifdef EL2_STATUS_HAS_VGIC_RUNTIME
    put(out, "cntfrq: %lu\n", s.cntfrq);
    for (u32 c = 0; c < EL2_EXIT_CLASSES; c++)
        put(out, "exit_%s: %lu\n", exit_class_name[c], s.exit_count[c]);
    for (u32 ec = 0; ec < 64; ec++)
        if (s.exit_ec[ec])
            put(out, "exit_ec_0x%x: %u\n", ec, s.exit_ec[ec]);
    for (u32 c = 0; c < EL2_EXIT_CLASSES; c++)
        put(out, "exit_ticks_%s: %lu\n", exit_class_name[c], s.exit_ticks[c]);
    for (u32 c = 0; c < EL2_EXIT_CLASSES; c++)
        put(out, "exit_ticks_max_%s: %lu\n", exit_class_name[c], s.exit_ticks_max[c]);
    put(out, "wfi_ticks: %lu\n", s.wfi_ticks);
#endif
    put(out, "guest_seq: %lu\n", s.gexc.seq);
#define GUEST_REG(name) put(out, "guest_" #name "_el12: 0x%lx\n", s.gexc.name)
    GUEST_REG(esr);
    GUEST_REG(elr);
    GUEST_REG(far);
    GUEST_REG(spsr);
    GUEST_REG(vbar);
    GUEST_REG(sctlr);
    GUEST_REG(tcr);
    GUEST_REG(ttbr0);
    GUEST_REG(ttbr1);
#undef GUEST_REG
    for (u32 i = 0; i < 4; i++)
        put(out, "guest_x%u: 0x%lx\n", i, s.gexc.x[i]);
    put(out, "guest_insn: 0x%lx\nguest_insn_m4: 0x%lx\nguest_last_insn: 0x%lx\n",
        s.gexc.insn, s.gexc.insn_m4, s.gexc.last_insn);
    put(out, "guest_pc: 0x%lx\nguest_pc_insn: 0x%lx\nguest_pc_insn_m4: 0x%lx\n",
        s.gexc.pc, s.gexc.pc_insn, s.gexc.pc_insn_m4);
    return MON_OK;
}

/* A row is read the way el2_vcpu_sum.h says: seq, barrier, copy, barrier, seq; a row that stays unstable is "busy". */
#define EL2CPUS_RETRY 4

static int cmd_el2cpus(struct dbg_mon *m, struct dbg_mon_out *out)
{
    u64 base = m->env.mbox->el2_vcpus;
    u32 n = m->env.mbox->el2_vcpu_count;

    if (!base || !n) {
        put(out, "el2cpus: not resident\n");
        return MON_OK;
    }
    if (n > EL2_STATUS_VCPUS)
        n = EL2_STATUS_VCPUS;
    for (u32 i = 0; i < n; i++) {
        u64 addr = base + (u64)i * sizeof(struct el2_vcpu_sum);
        struct el2_vcpu_sum s;
        bool ok = false, fault = false;

        for (u32 t = 0; t < EL2CPUS_RETRY && !ok && !fault; t++) {
            u32 before = 0, after = 0;

            fault = dbg_mem_read(addr + offsetof(struct el2_vcpu_sum, seq), &before, sizeof before) != 0;
            dbg_dmb();
            fault = fault || dbg_mem_read(addr, &s, sizeof s) != 0;
            dbg_dmb();
            fault = fault || dbg_mem_read(addr + offsetof(struct el2_vcpu_sum, seq), &after, sizeof after) != 0;
            ok = !fault && el2_vcpu_sum_stable(before, after) && s.seq == before;
        }
        if (fault) {
            put(out, "vcpu%u: unreadable\n", i);
            continue;
        }
        if (!ok) {
            put(out, "vcpu%u: busy\n", i);
            continue;
        }
        put(out, "vcpu%u cpu=%u mpidr=0x%06lx state=%s ticks=%lu exits=%lu wfi=%lu sgi_tx=%lu sgi_rx=%lu splits=%lu psci_on=%lu "
                 "last_esr=0x%lx split_ipa=0x%lx split_esr=0x%lx sgi_lr=%lu sgi_taken=%lu ppi_cntv=%lu maint=%lu mmio_w=%lu "
                 "isenabler0=0x%lx gpc=0x%lx gelr=0x%lx hint_wakes=%lu pend_wakes=%lu actlr=0x%lx actlr_readback=0x%lx "
                 "actlr_last_write=0x%lx actlr_reads=%lu actlr_writes=%lu aidr=0x%lx actlr_mask=0x%lx actlr_el2=0x%lx "
                 "actlr_el2_readback=0x%lx actlr_el2_explicit_readback=0x%lx actlr_refused=%lu\n",
            i, s.cpu, s.mpidr, el2_vcpu_sum_state_name(s.state), s.ticks, s.exits, s.wfi, s.sgi_tx, s.sgi_rx, s.splits,
            s.psci_on, s.last_esr, s.split_ipa, s.split_esr, s.sgi_lr, s.sgi_taken, s.ppi_cntv, s.maint, s.mmio_w, s.isenabler0,
            s.gpc, s.gelr, s.hint_wakes, s.pend_wakes, s.actlr, s.actlr_readback, s.actlr_last_write, s.actlr_reads,
            s.actlr_writes, s.aidr, s.actlr_mask, s.actlr_el2, s.actlr_el2_readback, s.actlr_el2_explicit_readback,
            s.actlr_refused);
    }
    return MON_OK;
}

/* The S1 record, read the way nvme_s1.h says: seq, barrier, copy, barrier, seq; a record that stays unstable is "busy". The copy is static,
 * the debug core's stack is small. */
/* The mediator's record (nvme_med_snap) inside the S1 record at base, read between two reads of its seq. 0 read; 1 unreadable; 2 still changing. */
static int nvme_med_snap_read(u64 base, struct nvme_med_snap *s)
{
    u64 at = base + offsetof(struct nvme_status, med);

    for (u32 t = 0; t < EL2CPUS_RETRY; t++) {
        u32 before = 0, after = 0;

        if (dbg_mem_read(at, &before, sizeof before))
            return 1;
        dbg_dmb();
        if (dbg_mem_read(at, s, sizeof *s))
            return 1;
        dbg_dmb();
        if (dbg_mem_read(at, &after, sizeof after))
            return 1;
        if (!(before & 1) && before == after && s->seq == before)
            return 0;
    }
    return 2;
}

/* nothing when the mediator never ran */
static void nvme_med_lines(u64 base, struct dbg_mon_out *out)
{
    static struct nvme_med_snap s;
    int rc = nvme_med_snap_read(base, &s);

    if (rc == 1)
        return;
    if (rc) {
        put(out, "nvme-med: busy\n");
        return;
    }
    if (!s.on)
        return;
    put(out, NVME_MED_STATS_FMT, s.rd, s.bytes, s.wr, s.refused, s.adm, s.bad_dma, s.bad_op, s.bad_tag, s.resets, s.late, s.ignored,
        s.real_ans_touch, s.maxlat_us, s.bounce);
    put(out, NVME_MED_DXE_FMT, s.dxe_wref);
    put(out, NVME_MED_PAUSE_FMT, s.pause, s.resume);
    put(out, NVME_MED_IRQ_FMT, s.irq_up, s.irq_down, s.cqes, s.inflight_max, s.head_low, s.wdog);
    put(out, NVME_MED_QD_FMT, s.db_n, s.db_n ? s.db_inflight_sum * 100 / s.db_n : 0, s.db_hist[0], s.db_hist[1], s.db_hist[2], s.db_hist[3], s.db_hist[4], s.db_hist[5]);
    put(out, NVME_MED_GAP_FMT, s.db_gap_min_us, s.db_gap_n ? s.db_gap_sum_us / s.db_gap_n : 0, s.lat_n ? s.lat_sum_us / s.lat_n : 0, s.lat_n);
    put(out, NVME_MED_MMIO_FMT, s.mmio_rd, s.mmio_wr, s.info_rd, s.last_rd_off, s.last_rd_val);
    put(out, NVME_HW_REFUSED_FMT, s.hw_refused);
#ifndef NVME_NO_WRITE /* a NO_WRITE image has neither the lines nor their text */
    if (s.writes != NVME_MED_WRITES_NONE) {
        if (s.writes == NVME_MED_WRITES_OFF) {
            s.wdis[sizeof s.wdis - 1] = 0;
            put(out, NVME_MED_WDIS_FMT, s.wdis);
        }
        put(out, NVME_MED_FLUSH_FMT, s.flush_dropped);
    }
#endif
    if (s.serr) /* only after a guest SError that followed a hardware access: the coprocessor is off for the rest of the boot */
        put(out, NVME_MED_SERR_FMT, s.serr, s.serr_hw);
    if (s.serr_rec.valid)
        put(out, NVME_MED_SERRREC_FMT, NVME_MED_SERRREC_ARGS(s.serr_rec));
    s.qline[sizeof s.qline - 1] = 0;
    if (s.qline[0])
        put(out, "%s\n", s.qline);
}

/* `nvme trace`: the mediator's state words and its event ring (nvme_med_ev.h), oldest record first. The ring stops 96 records after the first anomaly. */
static int cmd_nvme_trace(struct dbg_mon *m, struct dbg_mon_out *out)
{
    static struct nvme_med_snap s;
    u64 base = m->env.mbox->nvme_status;
    int rc;
    u32 n, first;

    if (!base)
        return bad_args(out);
    rc = nvme_med_snap_read(base, &s);
    if (rc || !s.on) {
        put(out, "nvme-trace: %s\n", rc ? "snapshot unreadable" : "mediator off");
        return MON_OK;
    }
    put(out, "nvme-trace: flags=0x%x (1 dead-prep 2 crashed 4 hw-off 8 shut 16 med-dead) dead_why=%u csts=0x%x inflight=0x%x orphan=0x%x done=0x%x deferred=0x%x cq tail=%u head=%u cq-hw=%u held=%u\n",
        s.flags, s.dead_why, s.csts, s.inflight, s.orphan, s.done, s.deferred, s.iocq_tail, s.iocq_head, s.cq_hw, s.held_n);
    put(out, "nvme-trace: late-why range=%u pool=%u orphan=%u not-inflight=%u events=%u stop=%u\n", s.late_why[1], s.late_why[2], s.late_why[3], s.late_why[4], s.ev_i, s.ev_stop);
    n = s.ev_i < MED_EV_N ? s.ev_i : MED_EV_N;
    first = s.ev_i - n;
    for (u32 i = 0; i < n; i++) {
        struct med_ev ev;
        const struct med_ev *e = &ev;

        if (!s.ev_ptr || dbg_mem_read(s.ev_ptr + (u64)((first + i) % MED_EV_N) * sizeof ev, &ev, sizeof ev))
            break;
        put(out, "ev %u us=%u k=%u t=%u hw=%u n=%u a=0x%x b=0x%x c=%u/%u\n", first + i, e->us, e->kind, e->t, e->hw, e->n, e->a, e->b, e->c & 0xFF, e->c >> 8);
    }
    return MON_OK;
}

/* One block of reply text: 128 records of at most 107 characters and a newline. */
#define GPT_HEX_BLOCK_ROOM (128 * 108)

/* `nvme gpt-hex [first]`: the raw GPT blocks of the S1 copy from block first (0..10, default 0) on, as gpt_hex_line records tagged
 * "gpt-hex: <block>". The reply text holds about 64 KiB, 11 blocks need 128 KiB: a block that does not fit is not started, the last line says
 * where to continue. Read-only, from the copy EL2 made before the launch. */
static int cmd_nvme_gpt_hex(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    u64 base = m->env.mbox->nvme_status, raw = 0, first = 0, bak[2];

    if (argc > 1 || (argc == 1 && (!num(argv[0], &first) || first >= GPT_RAW_LBAS)))
        return bad_args(out);
    if (!base || dbg_mem_read(base + offsetof(struct nvme_status, gpt_raw), &raw, sizeof raw) || !raw) {
        put(out, "gpt-hex: no S1 copy\n");
        return MON_OK;
    }
    if (dbg_mem_read(raw, bak, sizeof bak)) {
        put(out, "gpt-hex: s1 copy unreadable\n");
        return MON_OK;
    }
    for (u32 i = (u32)first; i < GPT_RAW_LBAS; i++) {
        char tag[16], line[128];

        if (out->max - out->len < GPT_HEX_BLOCK_ROOM) {
            put(out, "gpt-hex: stopped before block %u, reply full; continue with: nvme gpt-hex %u\n", i, i);
            return MON_OK;
        }
        dbg_snprintf(tag, sizeof tag, "gpt-hex: %u", i);
        for (u32 off = 0; off < 4096; off += 32) {
            u8 p[32];

            if (dbg_mem_read(raw + offsetof(struct gpt_raw, blk[i]) + off, p, sizeof p)) {
                put(out, "gpt-hex: s1 copy unreadable at block %u offset 0x%x\n", i, off);
                return MON_OK;
            }
            gpt_hex_line(line, sizeof line, tag, gpt_raw_lba(bak[0], bak[1], i), off, p);
            put(out, "%s\n", line);
        }
    }
    return MON_OK;
}

/* One ring line is at most 159 characters; a reply line needs this much room. */
#define REH_LOG_ROOM 200

/* `nvme rehearsal`: the totals line. `nvme rehearsal log <from>`: the ring's lines from line number from (0-based), read-only; a full reply ends with the
 * line to continue from. The ring (4 MiB of text, never wrapped) is read in 64-byte pieces up to the offset EL2 had published. */
static int cmd_nvme_rehearsal(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    static struct nvme_med_snap s;
    static const char *const cls[NVME_REH_CLASSES] = NVME_REH_CLASS_NAMES;
    u64 base = m->env.mbox->nvme_status, from = 0, line_no = 0;
    char buf[REH_LOG_ROOM];
    u32 len = 0, rc;
    bool log = argc == 2 && is(argv[0], "log");

    if (argc != 0 && !(log && num(argv[1], &from)))
        return bad_args(out);
    rc = base ? (u32)nvme_med_snap_read(base, &s) : 1;
    if (rc == 2) {
        put(out, "nvme-reh: busy\n");
        return MON_OK;
    }
    if (rc || !s.on || !s.reh.armed) {
        put(out, "nvme-reh: off\n");
        return MON_OK;
    }
    if (!log) {
        put(out, "nvme-reh: totals");
        for (u32 i = 0; i < NVME_REH_CLASSES; i++)
            put(out, " %s=%lu/%u", cls[i], s.reh.blocks[i], s.reh.writes[i]);
        put(out, " " NVME_REH_TAIL_FMT, s.reh.flushes, s.reh.used_pages, s.reh.cap_pages, s.reh.full, s.reh.dropped, s.reh.lines);
        return MON_OK;
    }
    for (u64 pos = 0; pos < s.reh.ring_used; pos += 64) {
        u8 p[64];
        u32 n = s.reh.ring_used - pos < sizeof p ? (u32)(s.reh.ring_used - pos) : (u32)sizeof p;

        if (dbg_mem_read(s.reh.ring + pos, p, n)) {
            put(out, "nvme-reh: ring unreadable at offset 0x%lx\n", pos);
            return MON_OK;
        }
        for (u32 i = 0; i < n; i++) {
            if (p[i] != '\n') {
                if (len < sizeof buf - 1)
                    buf[len++] = (char)p[i];
                continue;
            }
            buf[len] = 0;
            len = 0;
            if (line_no++ < from)
                continue;
            if (out->max - out->len < REH_LOG_ROOM + 80) {
                put(out, "nvme-reh: log stopped before line %lu, reply full; continue with: nvme rehearsal log %lu\n", line_no - 1, line_no - 1);
                return MON_OK;
            }
            put(out, "%s\n", buf);
        }
    }
    put(out, "nvme-reh: log end lines=%lu\n", line_no);
    return MON_OK;
}

#ifdef NVME_MED_FAULT
/* `nvme drop N [ms]`: the mediator hides the next N real completions from itself, forever or for ms milliseconds (el2_nvme_med.c). Test images only. */
static int cmd_nvme_drop(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    u64 base = m->env.mbox->nvme_status, n, ms = 0;
    u32 w[2];

    if (!base || argc < 1 || argc > 2 || !num(argv[0], &n) || n > 1000 || (argc == 2 && (!num(argv[1], &ms) || ms > 600000)))
        return bad_args(out);
    w[0] = (u32)n, w[1] = (u32)ms; /* fault_drop and fault_ms are adjacent */
    if (dbg_mem_write(base + offsetof(struct nvme_status, med) + offsetof(struct nvme_med_snap, fault_drop), w, sizeof w))
        return fault(out);
    put(out, "nvme: the next %u real completions will be hidden %s\n", w[0], ms ? "and given back after the delay" : "for good");
    return MON_OK;
}
#endif

/* `nvme start`: the KC/arex one-shot ANS start. In an NVME_S1_KC_START=1 image this posts DBG_CMD_NVME_S1_KC_START to
 * the main core, which serves it only while parked in the halting image's wfe loop (the debug boundary: the debug core
 * posts, never runs EL2 code). Every other build answers the refusal. */
static int mbox_exec(struct dbg_mon *m, const struct mbox_cmd *e, int argc, char **argv, struct dbg_mon_out *out, u64 now);

static int cmd_nvme_start(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
#ifndef NVME_S1_KC_START
    (void)m;
    (void)argv;
    if (argc)
        return bad_args(out);
    put(out, NVME_S1_KC_REFUSED_BUILD);
    return MON_ERR;
#else
    static const struct mbox_cmd e = {.name = "nvme start", .cmd = DBG_CMD_NVME_S1_KC_START};

    return mbox_exec(m, &e, argc, argv, out, dbg_now());
#endif
}

static int cmd_nvme(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    static struct nvme_status st;
    u64 base = m->env.mbox->nvme_status;
    bool ok = false, fault = false;

    if (argc > 1 && is(argv[1], "gpt-hex"))
        return cmd_nvme_gpt_hex(m, argc - 2, argv + 2, out);
    if (argc > 1 && is(argv[1], "rehearsal"))
        return cmd_nvme_rehearsal(m, argc - 2, argv + 2, out);
    if (argc > 1 && is(argv[1], "trace"))
        return cmd_nvme_trace(m, out);
#ifdef NVME_MED_FAULT
    if (argc >= 3 && is(argv[1], "drop"))
        return cmd_nvme_drop(m, argc - 2, argv + 2, out);
#endif
    if (argc > 1 && is(argv[1], "start"))
        return cmd_nvme_start(m, argc - 2, argv + 2, out);
    if (argc > 1)
        return bad_args(out);
    put(out, "%s\n", NVME_BUILD_TEXT);
#ifdef ANS_NATIVE
    {
        char line[160];

        el2_ans_native_status(line, sizeof line); /* statics of the main core, read without a lock: counters only */
        put(out, "%s", line);
    }
#ifdef ANS_GSTAT_SUM
    {
        static char line[ANS_GSTAT_LINE];

        ans_gstat_now(dbg_now(), dbg_ticks_per_ms() * 1000, line, sizeof line);
        put(out, "%s", line);
    }
#endif
#endif
    if (!base) {
        put(out, NVME_S1_STATE_FMT, nvme_s1_state_name(NVME_S1_OFF));
        return MON_OK;
    }
    for (u32 t = 0; t < EL2CPUS_RETRY && !ok && !fault; t++) {
        u32 before = 0, after = 0;

        fault = dbg_mem_read(base + offsetof(struct nvme_status, seq), &before, sizeof before) != 0;
        dbg_dmb();
        fault = fault || dbg_mem_read(base, &st, sizeof st) != 0;
        dbg_dmb();
        fault = fault || dbg_mem_read(base + offsetof(struct nvme_status, seq), &after, sizeof after) != 0;
        ok = !fault && !(before & 1) && before == after && st.seq == before;
    }
    if (fault) {
        put(out, "nvme: s1 unreadable\n");
        return MON_OK;
    }
    if (!ok) {
        put(out, "nvme: s1 busy\n");
        return MON_OK;
    }
    if (st.probe_ok) {
        put(out, NVME_S1_PROBE_FMT, st.probe.boot9, st.probe.boot3, st.probe.cpuctl, st.probe.cc, st.probe.csts,
            st.probe.lsq, st.probe.r13c8);
        for (u32 i = 0; i < 16; i++)
            put(out, NVME_S1_SART_FMT, i, st.probe.sart[i][0], st.probe.sart[i][1]);
    }
    if (st.idns_ok)
        put(out, NVME_S1_IDNS_FMT, st.nsze, st.ncap, st.lbads, st.nlbaf, st.flbas, nvme_s1_be64(st.nguid),
            nvme_s1_be64(st.nguid + 8), nvme_s1_be64(st.eui64), st.noiob);
    if (st.gpt_ok) {
        u32 n = st.gpt_lines < NVME_S1_GPT_LINES ? st.gpt_lines : NVME_S1_GPT_LINES;

        for (u32 i = 0; i < n; i++) {
            st.gpt[i][NVME_S1_GPT_LINE - 1] = 0;
            put(out, "%s\n", st.gpt[i]);
        }
        if (st.gpt_total > n)
            put(out, "gpt: %u more lines not shown\n", st.gpt_total - n);
    }
    if (st.state == NVME_S1_DEAD)
        put(out, NVME_S1_DEAD_FMT, nvme_s1_dead_name(st.dead));
    put(out, NVME_S1_STATE_FMT, nvme_s1_state_name(st.state));
    nvme_med_lines(base, out);
    return MON_OK;
}

/* One register block, read the way el2_vcpu_regs.h says (seq, copy, seq; four tries). 0 stable, 1 busy, -1 unreadable. */
static int el2regs_read(struct dbg_mon *m, u32 i, struct el2_vcpu_regs *r)
{
    u64 addr = m->env.mbox->el2_vregs + (u64)i * sizeof(struct el2_vcpu_regs);

    for (u32 t = 0; t < EL2CPUS_RETRY; t++) {
        u32 before = 0, after = 0;

        if (dbg_mem_read(addr + offsetof(struct el2_vcpu_regs, seq), &before, sizeof before))
            return -1;
        dbg_dmb();
        if (dbg_mem_read(addr, r, sizeof *r))
            return -1;
        dbg_dmb();
        if (dbg_mem_read(addr + offsetof(struct el2_vcpu_regs, seq), &after, sizeof after))
            return -1;
        if (el2_vcpu_regs_stable(before, after) && r->seq == before)
            return 0;
    }
    return 1;
}

/* The ring entries, newest first: tx meta = INTID | IRM << 8 | target list << 16; fold meta = INTID | LR state << 8 (1 active, 2 pending, 3 both)
 * | loaded-as-pending << 16 | model-pending << 17 (vgic.h vgic_sgi_tx_meta / vgic_sgi_fold_meta); times are CNTPCT ticks. */
static void el2regs_rings(struct dbg_mon_out *out, u32 i, const struct el2_vcpu_regs *r)
{
    for (u32 k = 0; k < EL2_REGS_RING && k < r->tx_n; k++) {
        u32 e = (u32)((r->tx_n - 1 - k) % EL2_REGS_RING);
        u64 meta = r->tx[e][0];

        put(out, "vcpu%u sgi_tx[-%u]: intid=%lu irm=%lu list=0x%lx t=%lu\n", i, k, meta & 0xf, (meta >> 8) & 1, (meta >> 16) & 0xffff,
            r->tx[e][1]);
    }
    for (u32 k = 0; k < EL2_REGS_RING && k < r->fold_n; k++) {
        u32 e = (u32)((r->fold_n - 1 - k) % EL2_REGS_RING);
        u64 meta = r->fold[e][0];

        put(out, "vcpu%u sgi_fold[-%u]: intid=%lu lr_state=%lu loaded_pending=%lu model_pending=%lu t=%lu\n", i, k, meta & 0xf,
            (meta >> 8) & 3, (meta >> 16) & 1, (meta >> 17) & 1, r->fold[e][1]);
    }
}

/* `el2regs [vcpu]`: the G3 register blocks, every vCPU or one. The cntvct delta is against the first block printed; each block is sampled at its
 * own vCPU's tick (up to one tick apart), so only a gross counter skew shows in it. */
static int cmd_el2regs(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    u64 base = m->env.mbox->el2_vregs;
    u32 count = m->env.mbox->el2_vcpu_count;
    u64 want = 0, first_cntvct = 0;
    bool one = false, have_first = false;

    if (argc > 2 || (argc > 1 && (!num(argv[1], &want) || want >= EL2_STATUS_VCPUS)))
        return bad_args(out);
    one = argc > 1;
    if (!base || !count) {
        put(out, "el2regs: not resident\n");
        return MON_OK;
    }
    if (count > EL2_STATUS_VCPUS)
        count = EL2_STATUS_VCPUS;
    for (u32 i = 0; i < count; i++) {
        struct el2_vcpu_regs r;
        int st;

        if (one && i != want)
            continue;
        st = el2regs_read(m, i, &r);
        if (st) {
            put(out, "vcpu%u: %s\n", i, st < 0 ? "unreadable" : "busy");
            continue;
        }
        if (!r.seq) {
            put(out, "vcpu%u: not sampled yet\n", i);
            continue;
        }
        if (!have_first) {
            first_cntvct = r.cntvct;
            have_first = true;
        }
        put(out, "vcpu%u regs: seq=%u hcr=0x%lx vttbr=0x%lx vtcr=0x%lx cnthctl=0x%lx cntvoff=0x%lx vm_tmr=0x%lx vpidr=0x%lx vmpidr=0x%lx "
                 "midr=0x%lx mpidr=0x%lx ich_hcr=0x%lx ich_vmcr=0x%lx\n",
            i, r.seq, r.hcr, r.vttbr, r.vtcr, r.cnthctl, r.cntvoff, r.vm_tmr_fiq_ena, r.vpidr, r.vmpidr, r.midr, r.mpidr, r.ich_hcr,
            r.ich_vmcr);
        put(out, "vcpu%u guest: pc=0x%lx spsr=0x%lx sctlr=0x%lx tcr=0x%lx ttbr1=0x%lx cntv_ctl=0x%lx cntv_cval=0x%lx cntkctl=0x%lx "
                 "cntvct=%lu cntvct_delta=%ld\n",
            i, r.gpc, r.gspsr, r.gsctlr, r.gtcr, r.gttbr1, r.cntv_ctl, r.cntv_cval, r.cntkctl, r.cntvct,
            (long)(r.cntvct - first_cntvct));
        put(out, "vcpu%u model: sgi_pending=0x%lx sgi_active=0x%lx sgi_loaded=0x%lx sgi_repend=0x%lx sgi_lr=%lu sgi_taken=%lu sgi_kept=%lu\n",
            i, r.sgi_pending, r.sgi_active, r.sgi_loaded, r.sgi_repend, r.sgi_lr, r.sgi_taken, r.sgi_kept);
        for (u32 n = 0; n < EL2_REGS_LRS; n++)
            if (r.fill_lr[n] || r.fold_lr[n])
                put(out, "vcpu%u lr%u: fill=0x%lx fold=0x%lx\n", i, n, r.fill_lr[n], r.fold_lr[n]);
        el2regs_rings(out, i, &r);
    }
    return MON_OK;
}

/* The list registers of the regs blocks (each vCPU's latest fill and fold, sampled at its tick) that hold INTID `want`; want < 0: one occupancy line per vCPU. */
static void vgic_lrs(struct dbg_mon *m, long want, struct dbg_mon_out *out)
{
    u32 count = m->env.mbox->el2_vcpu_count;

    if (!m->env.mbox->el2_vregs)
        return;
    if (count > EL2_STATUS_VCPUS)
        count = EL2_STATUS_VCPUS;
    for (u32 i = 0; i < count; i++) {
        struct el2_vcpu_regs r;
        u32 used = 0, act = 0, pend = 0;

        if (el2regs_read(m, i, &r) || !r.seq)
            continue;
        for (u32 n = 0; n < EL2_REGS_LRS; n++) {
            u64 f = r.fill_lr[n];

            if (f) {
                used++;
                act += (f >> 63) & 1;
                pend += (f >> 62) & 1;
            }
            if (want >= 0 && ((f && (u32)f == (u32)want) || (r.fold_lr[n] && (u32)r.fold_lr[n] == (u32)want)))
                put(out, "vgic: vcpu%u lr%u fill=0x%lx fold=0x%lx\n", i, n, f, r.fold_lr[n]);
        }
        if (want < 0 && used)
            put(out, "vgic: vcpu%u lrs %u of %u (active %u pending %u)\n", i, used, (u32)EL2_REGS_LRS, act, pend);
    }
}

static void vgic_spi_line(u32 intid, const struct vgic_spi_state *s, u32 loaded, struct dbg_mon_out *out)
{
    put(out, "vgic: spi %u en=%u %s prio=0x%x group=%u line=%u latched=%u sw_pending=%u repend=%u active=%u active_cpu=%u target=%u irouter=0x%x "
             "raise=%u taken=%u loaded_cpus=0x%x\n",
        intid, s->enabled, s->edge ? "edge" : "level", s->priority, s->group, s->line, s->latched, s->sw_pending, s->repend, s->active, s->active_cpu,
        s->target, s->route_aff, s->n_raise, s->n_taken, loaded);
}

/* Which vCPUs' latest fill loaded the INTID pending: the model's `loaded` bit of each (vgic_loaded_cpus, read from the image). */
static int vgic_loaded_read(u64 base, u32 cpus, u32 intid, u32 *mask)
{
    *mask = 0;
    for (u32 c = 0; c < cpus && c < VGIC_MAX_CPUS; c++) {
        u32 w;

        if (dbg_mem_read(base + offsetof(struct vgic, cpu) + (u64)c * sizeof(struct vgic_cpu_state) + offsetof(struct vgic_cpu_state, loaded) +
                         4 * (intid / 32), &w, sizeof w))
            return -1;
        if (w & (1u << (intid % 32)))
            *mask |= 1u << c;
    }
    return 0;
}

/* `vgic dump <intid>` / `vgic stats` (the 2026-11-17 lost-interrupt hunt): the model's memory is read as it is, without the vGIC lock; every field
 * printed is one byte or one word, so a line is at worst a mix of two neighbouring states. */
static int cmd_vgic(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    u64 base = m->env.mbox->el2_vgic, intid = 0;
    struct vgic_config cfg;
    struct vgic_spi_state sp;
    u32 loaded;
    bool dump = argc == 3 && is(argv[1], "dump") && num(argv[2], &intid);

    if (!dump && !(argc == 2 && is(argv[1], "stats")))
        return bad_args(out);
    if (!base) {
        put(out, "vgic: not resident\n");
        return MON_OK;
    }
    if (dbg_mem_read(base + offsetof(struct vgic, cfg), &cfg, sizeof cfg))
        return fault(out);
    if (cfg.num_cpus == 0 || cfg.num_cpus > VGIC_MAX_CPUS || cfg.spi_count < 32 || cfg.spi_count > 1024) {
        put(out, "vgic: no model (cpus %u intids %u)\n", cfg.num_cpus, cfg.spi_count);
        return MON_OK;
    }
    if (dump) {
        if (intid >= cfg.spi_count)
            return bad_args(out);
        if (intid < VGIC_INTID_SPI_BASE) {
            /* a private INTID: its bits in every vCPU's bank */
            for (u32 c = 0; c < cfg.num_cpus; c++) {
                struct vgic_cpu_state cs;
                u32 b = intid < VGIC_NR_SGI ? 1u << intid : 1u << (intid - VGIC_NR_SGI);

                if (dbg_mem_read(base + offsetof(struct vgic, cpu) + (u64)c * sizeof cs, &cs, sizeof cs))
                    return fault(out);
                if (intid < VGIC_NR_SGI)
                    put(out, "vgic: vcpu%u sgi %lu prio=0x%x pending=%u active=%u repend=%u loaded=%u\n", c, intid, cs.sgi_priority[intid],
                        !!(cs.sgi_pending & b), !!(cs.sgi_active & b), !!(cs.sgi_repend & b), !!(cs.loaded[0] & (1u << intid)));
                else
                    put(out, "vgic: vcpu%u ppi %lu en=%u %s prio=0x%x line=%u latched=%u sw_pending=%u active=%u loaded=%u\n", c, intid,
                        !!(cs.ppi_enabled & b), cs.ppi_edge & b ? "edge" : "level", cs.ppi_priority[intid - VGIC_NR_SGI], !!(cs.ppi_line & b),
                        !!(cs.ppi_latched & b), !!(cs.ppi_sw_pending & b), !!(cs.ppi_active & b), !!(cs.loaded[0] & (1u << intid)));
            }
        } else {
            if (dbg_mem_read(base + offsetof(struct vgic, spi) + (intid - VGIC_INTID_SPI_BASE) * sizeof sp, &sp, sizeof sp) ||
                vgic_loaded_read(base, cfg.num_cpus, (u32)intid, &loaded))
                return fault(out);
            vgic_spi_line((u32)intid, &sp, loaded, out);
        }
        vgic_lrs(m, (long)intid, out);
        return MON_OK;
    }
    {
        struct vgic_spi_diag d;
        u32 ctlr, shown = 0;

        if (dbg_mem_read(base + offsetof(struct vgic, diag), &d, sizeof d) || dbg_mem_read(base + offsetof(struct vgic, gicd_ctlr), &ctlr, sizeof ctlr))
            return fault(out);
        put(out, "vgic: cpus %u intids %u gicd_ctlr 0x%x\n", cfg.num_cpus, cfg.spi_count, ctlr);
        put(out, "vgic: edges %lu merged %lu repend %lu kept %lu level_pulse %lu unrouted %lu\n", d.edges, d.merged, d.repend, d.kept, d.level_pulse,
            d.unrouted);
        put(out, "vgic: retarget_busy %lu fold_foreign %lu active_foreign %lu eoicount_miss %lu lr_overflow %lu\n", d.retarget_busy, d.fold_foreign,
            d.active_foreign, d.eoicount_miss, d.lr_overflow);
        vgic_lrs(m, -1, out);
        for (u32 n = VGIC_INTID_SPI_BASE; n < cfg.spi_count; n++) {
            if (dbg_mem_read(base + offsetof(struct vgic, spi) + (u64)(n - VGIC_INTID_SPI_BASE) * sizeof sp, &sp, sizeof sp))
                return fault(out);
            if (!(sp.line || sp.latched || sp.sw_pending || sp.active || sp.repend || sp.n_raise))
                continue;
            if (shown++ == 24) {
                put(out, "vgic: more SPIs not shown\n");
                break;
            }
            if (vgic_loaded_read(base, cfg.num_cpus, n, &loaded))
                return fault(out);
            vgic_spi_line(n, &sp, loaded, out);
        }
    }
    return MON_OK;
}

static int cmd_el2brk(struct dbg_mon *m, struct dbg_mon_out *out)
{
    u64 base = m->env.mbox->el2_status;
    struct el2_status s;
    u64 n, oldest;

    if (!base) {
        put(out, "el2brk: not resident\n");
        return MON_OK;
    }
    if (dbg_mem_read(base, &s, sizeof s))
        return fault(out);
    if (s.magic != EL2_STATUS_MAGIC) {
        put(out, "el2brk: bad magic 0x%lx\n", s.magic);
        return MON_ERR;
    }
    n = s.brk_total < 4 ? s.brk_total : 4;
    put(out, "el2brk: %lu total, %lu recorded\n", s.brk_total, n);
    oldest = s.brk_total - n;
    for (u64 k = 0; k < n; k++) {
        const struct el2_brk_rec *b = &s.brk[(oldest + k) & 3];

        put(out, "[%lu] esr=0x%lx elr=0x%lx far=0x%lx vec=%lu vbar=0x%lx sp=0x%lx\n",
            oldest + k, b->esr, b->elr, b->far, b->vec, b->vbar, b->sp);
        put(out, "    x0=0x%lx x1=0x%lx x2=0x%lx x3=0x%lx x30=0x%lx\n",
            b->x0, b->x1, b->x2, b->x3, b->x30);
    }
    return MON_OK;
}

static int cmd_el2vgic(struct dbg_mon *m, struct dbg_mon_out *out)
{
    u64 base = m->env.mbox->el2_status;
    struct el2_status s;
    u64 n, oldest;

    if (!base) {
        put(out, "el2vgic: not resident\n");
        return MON_OK;
    }
    if (dbg_mem_read(base, &s, sizeof s))
        return fault(out);
    if (s.magic != EL2_STATUS_MAGIC) {
        put(out, "el2vgic: bad magic 0x%lx\n", s.magic);
        return MON_ERR;
    }
    put(out, "el2vgic: read=%lu write=%lu reject=%lu icc_trap=%lu recorded=%lu\n",
        s.vgic_mmio_read, s.vgic_mmio_write, s.vgic_mmio_reject, s.vgic_icc_trap,
        s.vgic_mmio_total);
#if defined(AGX_EXT) && defined(USBPT)
    /* per GPU forwarder row: taken at EL2, SPI raised, guest EOI seen, MaskClr after the EOI, guest SPI enable / disable (el2_usbpt.h agx_*) */
    {
        static struct el2_usbpt_stat ast;
        const u64 ub = m->env.mbox->usbpt_stat;

        if (!ub)
            put(out, "el2vgic: agx rows: no counters (usbpt table not built)\n");
        else if (dbg_mem_read(ub, &ast, sizeof ast))
            return fault(out);
        else
            for (u32 i = 0; i < 4; i++)
                put(out, "el2vgic: agx row %u: taken=%u injected=%u eoi=%u unmasked=%u guest_enable=%u guest_disable=%u\n", i, ast.agx_take[i], ast.agx_inj[i], ast.agx_eoi[i], ast.agx_unmask[i],
                    ast.agx_en[i], ast.agx_dis[i]);
    }
#endif
    /* the exit-time ICH_VMCR_EL2 as the guest left it: VEOIM (bit 9) is Windows' EOImode */
    put(out, "vmcr: 0x%lx veoim=%u\n", s.vgic_vmcr, (u32)((s.vgic_vmcr >> 9) & 1));
#ifdef EL2_STATUS_HAS_VGIC_RUNTIME
    put(out, "cntfrq: %lu\n", s.cntfrq);
#endif
    n = s.vgic_mmio_total < 8 ? s.vgic_mmio_total : 8;
    oldest = s.vgic_mmio_total - n;
    for (u64 k = 0; k < n; k++) {
        const struct el2_vgic_mmio_rec *r = &s.vgic_mmio_ring[(oldest + k) & 7];

        put(out, "[%lu] off=0x%lx val=0x%lx size=%u %s%s elr=0x%lx\n", oldest + k, r->off, r->val,
            r->size, r->read ? "read" : "write", r->rejected ? " rejected" : "", r->elr);
    }
#ifdef EL2_STATUS_HAS_VGIC_RUNTIME
    put(out, "exits recorded: %lu\n", s.exit_ring_total);
    n = s.exit_ring_total < EL2_EXIT_RING ? s.exit_ring_total : EL2_EXIT_RING;
    oldest = s.exit_ring_total - n;
    for (u64 k = 0; k < n; k++) {
        const struct el2_exit_rec *r = &s.exit_ring[(oldest + k) & (EL2_EXIT_RING - 1)];

        put(out, "exit[%lu] t=%lu %s ec=0x%lx esr=0x%lx elr=0x%lx\n", oldest + k, r->t,
            r->cls < EL2_EXIT_CLASSES ? exit_class_name[r->cls] : "?", (r->esr >> 26) & 0x3f, r->esr, r->elr);
    }
    put(out, "seconds recorded: %lu\n", s.sec_total);
    n = s.sec_total < EL2_SEC_RING ? s.sec_total : EL2_SEC_RING;
    oldest = s.sec_total - n;
    for (u64 k = 0; k < n; k++) {
        const struct el2_sec_rec *r = &s.sec[(oldest + k) & (EL2_SEC_RING - 1)];

        put(out, "sec[%lu] t=%lu dt=%lu fiq=%lu inject=%lu maint=%lu fill=%lu refill=%lu ignored=%lu icc=%lu "
                 "exits=%lu ticks=%lu\n",
            oldest + k, r->t, r->dt, r->fiq_timer, r->ppi_inject, r->maint, r->lr_fill, r->lr_refill,
            r->irq_ignored, r->icc_trap, r->exits, r->handler_ticks);
    }
#endif
    return MON_OK;
}

static int cmd_cpus(struct dbg_mon *m, struct dbg_mon_out *out)
{
    const volatile struct dbg_cfg *c = &m->env.mbox->cfg;
    u32 n = c->ncpus < 32 ? c->ncpus : 32;

    for (u32 i = 0; i < n; i++)
        put(out, "cpu%u mpidr 0x%lx%s\n", i, c->cpu_mpidr[i],
            i == c->boot_cpu ? " boot" : i == c->dbg_cpu ? " reserved (debug)" : "");
    return MON_OK;
}

/* "rd32" with the prefix "rd" is 4 bytes; 0 if cmd is not prefix + 8, 16, 32 or 64. */
static u32 width_of(const char *cmd, const char *prefix)
{
    u32 n = dbg_strlen(prefix);

    if (dbg_strncmp(cmd, prefix, n))
        return 0;
    cmd += n;
    return is(cmd, "8") ? 1 : is(cmd, "16") ? 2 : is(cmd, "32") ? 4 : is(cmd, "64") ? 8 : 0;
}

static int cmd_rd(u32 width, int argc, char **argv, struct dbg_mon_out *out)
{
    static const char *const fmt[] = {[1] = "0x%02lx\n", [2] = "0x%04lx\n", [4] = "0x%08lx\n",
                                      [8] = "0x%016lx\n"};
    u64 addr, v;

    if (argc != 2 || !num(argv[1], &addr))
        return bad_args(out);
    if (dbg_mmio_read(addr, width, &v))
        return fault(out);
    put(out, fmt[width], v);
    return MON_OK;
}

static int cmd_execpool(struct dbg_mon *m, struct dbg_mon_out *out)
{
    const volatile struct dbg_mbox *mb = m->env.mbox;

    if (!mb->exec_pool_size) {
        put(out, "execpool: none (XN is off, or the REGION_RX_EL1 view covers all of normal RAM)\n");
        return MON_OK;
    }
    put(out, "execpool: base 0x%lx size 0x%lx view 0x%lx\n", mb->exec_pool, mb->exec_pool_size, (u64)(mb->exec_pool | 0xc0000000000ULL));
    return MON_OK;
}

static int cmd_wr(struct dbg_mon *m, u32 width, int argc, char **argv, struct dbg_mon_out *out)
{
    const volatile struct dbg_mbox *mb = m->env.mbox;
    u64 addr, v;

    if (argc != 3 || !num(argv[1], &addr) || !num(argv[2], &v))
        return bad_args(out);
    if (!dbg_exec_pool_write_ok(mb->exec_pool, mb->exec_pool_size, addr, width)) {
        put(out, "write does not fit inside the exec pool (see execpool)\n");
        return MON_ERR;
    }
    if (dbg_mmio_write(addr, width, v))
        return fault(out);
    put(out, "OK\n");
    return MON_OK;
}

static int cmd_crc32(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    const struct dbg_cfg *cfg = (const struct dbg_cfg *)&m->env.mbox->cfg;
    u64 addr, len, ok;
    u32 crc = 0;
    u8 buf[CRC_CHUNK];

    if (argc != 3 || !addr_arg(m, argv[1], &addr) || !num(argv[2], &len) || !len)
        return bad_args(out);
    if (!dbg_dram_clamp(cfg, addr, len, &ok) || ok != len) {
        put(out, "range is not DRAM\n");
        return MON_ERR;
    }
    for (u64 off = 0; off < len; off += CRC_CHUNK) {
        u32 n = len - off < CRC_CHUNK ? len - off : CRC_CHUNK;

        if (dbg_mem_read_coherent(addr + off, buf, n))
            return fault(out);
        crc = dbg_crc32(crc, buf, n);
    }
    put(out, "crc32 0x%08x len 0x%lx\n", crc, len);
    return MON_OK;
}

#if DBG_GADGET
/* The channel the RSP stub (this monitor) runs on, dbg_core.c: its packets are any length, so it keeps the one
 * write space that loses nothing. */
#define MON_CHAN 1

/* kis tadfu [reset]: the portal 0x10 target's counters (dbg_sideload.h). The rate is the data bytes over the time from the
 * first PAW's arrival to the end of the last, so the first PAW's own transfer time is not in it. */
static int cmd_kis_tadfu(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out, u64 now)
{
    struct dbg_sideload *t = &m->env.link->tadfu;
    const struct dbg_sideload_stats *s = &t->s;
    const struct dbg_sideload_push *p = &t->push;
    u64 dt, pdt, tps = dbg_ticks_per_ms() * 1000;

    u64 rate;

    if (argc == 4 && is(argv[2], "rate")) {
        if (!num(argv[3], &rate) || rate > 1000000)
            return bad_args(out);
        dbg_sideload_set_rate(t, rate, now);
    } else if (argc != 2 && (argc != 3 || !is(argv[2], "reset"))) {
        return bad_args(out);
    }
    if (argc == 3)
        dbg_sideload_stats_reset(t);
    dt = s->paws ? s->last - s->first : 0;
    pdt = p->paws ? p->last - p->first : 0;
    put(out, "tadfu: paws=%u bytes=%lu crc=0x%08x ms=%lu rate=%lu addr=0x%lx..0x%lx complete=%u bad=%u maxlen=%u\n", s->paws,
        s->bytes, s->crc, dt / dbg_ticks_per_ms(), dt ? s->bytes * tps / dt : 0, s->addr_min, s->addr_max, s->complete,
        s->bad, s->maxlen);
    put(out, "tadfu: pcr=%u par=%u pcw=%u pcw_reg=0x%x pcw_val=0x%x good=%u open=%u\n", s->pcr, s->par, s->pcw, s->pcw_reg,
        s->pcw_val, s->good, t->p.open);
    put(out, "tadfu: window=0x%lx+0x%lx written=%lu refused=%u refused_bytes=%lu werr=%u err=0x%lx ready=%u limit=%u\n", t->win.base, t->win.size, s->written,
        s->refused, s->refused_bytes, s->write_err, s->err_addr, dbg_sideload_ready(t), t->rate_kbs);
    if (t->scan.state != DBG_SIDELOAD_V_NONE || s->write_err) /* the window's verification (dbg_sideload.h) and the first faulting store, when there is any */
        put(out, "tadfu: probe=%s cand=0x%lx+0x%lx pages=%u bad_pages=%u first=0x%lx esr=0x%lx store_esr=0x%lx\n",
            t->scan.state == DBG_SIDELOAD_V_SCANNING ? "scanning" : t->scan.state == DBG_SIDELOAD_V_DONE ? "done" : "none", t->scan.base, t->scan.end - t->scan.base,
            t->scan.pages, t->scan.bad_pages, t->scan.bad_first, t->scan.bad_esr, s->err_esr);
    put(out, "tadfu: echoq=%u max=%u dropped=%u deferred=%u drop_busy=%u send_err=%u bad_len=%u skipped=%u\n", t->echo_n, t->echo_max, t->echo_drop,
        m->env.link->st.deferred, m->env.link->st.drop_busy, m->env.link->st.send_err, m->env.link->st.bad_len, m->env.link->st.skipped);
    put(out, "tadfu: push=%u state=%s paws=%u bytes=%lu written=%lu refused=%u crc=0x%08x ms=%lu rate=%lu span=0x%lx..0x%lx\n", p->id,
        !p->id ? "none" : p->done ? "done" : p->aborted ? "aborted" : dbg_sideload_push_idle(t, now, dbg_ticks_per_ms()) ? "idle" : "open", p->paws, p->bytes, p->written, p->refused, p->crc, pdt / dbg_ticks_per_ms(),
        pdt ? p->bytes * tps / pdt : 0, p->lo, p->hi);
    return MON_OK;
}

#endif

static int cmd_sideload_window(struct dbg_mon *m, int argc, struct dbg_mon_out *out)
{
#if !DBG_GADGET
    (void)m, (void)argc;
    put(out, "sideload: no gadget in this image (DBG_GADGET=0)\n");
#else
    const struct dbg_sideload *t = &m->env.link->tadfu;

    if (argc != 2)
        return bad_args(out);
    put(out, "sideload: window=0x%lx+0x%lx ready=%u\n", t->win.base, t->win.size, dbg_sideload_ready(t));
#endif
    return MON_OK;
}

static int cmd_kis(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out, u64 now)
{
#if !DBG_GADGET
    (void)m, (void)argc, (void)argv, (void)now;
    put(out, "kis: no gadget in this image (DBG_GADGET=0)\n");
    return MON_OK;
#else
    if (argc >= 2 && is(argv[1], "tadfu"))
        return cmd_kis_tadfu(m, argc, argv, out, now);
    return bad_args(out);
#endif
}

static int cmd_usb(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out, u64 now)
{
#if !DBG_GADGET
    (void)m, (void)argc, (void)argv, (void)now;
    put(out, "usb: no gadget in this image (DBG_GADGET=0)\n");
    return MON_OK;
#else
    static const u32 bulk[] = {2, 3, 5}; /* OUT, IN, push IN */
    const struct dbg_dwc3 *d = m->env.usb;
    const struct dbg_dwc3_stats *u = &d->stats;

    if (argc == 2 && is(argv[1], "reset")) {
        put(out, "usb: restarting\n");
        after(m, MON_ACT_USB_RESTART, now);
        return MON_OK;
    }
    if (argc >= 2 && is(argv[1], "outmode")) {
        if (argc == 3 && (is(argv[2], "simple") || is(argv[2], "chain"))) {
            if (!dwc3_set_out_mode(m->env.usb, is(argv[2], "chain"))) {
                put(out, "usb outmode: this image has one OUT path only\n");
                return MON_OK;
            }
        } else if (argc != 2) {
            return bad_args(out);
        }
        put(out, "usb outmode: %s (applies at the next OUT re-arm; usb reset for now) obytes=%u zero=%u xci=%u cmpl=%u\n", dwc3_out_mode(d) ? "chain" : "simple",
            d->ep[2].n_bytes, d->ep[2].n_zero, d->ep[2].n_xcidle, d->ep[2].n_complete);
        return MON_OK;
    }
    if (argc != 1)
        return bad_args(out);
    put(out,
        "usb: configured=%u events=%u unhandled=%u evt_overflow=%u cmd_timeouts=%u resets=%u "
        "disconnects=%u restarts=%u in_ebusy=%u recoveries=%u ulst=%u erratic=%u link=%u reenum=%u cmd_fail=%u\n",
        dwc3_configured(d), u->events, u->unhandled, u->evt_overflow, u->cmd_timeouts, u->resets,
        u->disconnects, u->restarts, u->in_ebusy, u->recoveries, u->ulst, u->erratic, d->link_state, d->reenum_tries, d->cmd_fail);
    if (u->recoveries) { /* the latest cause, as the console line prints it */
        u32 n = u->recoveries;

        put(out, "usb: last recovery #%u from %s\n", n, dwc3_cause_name(d->rec_cause[(n - 1) % DWC3_REC_LOG]));
    }
    for (u32 i = 0; i < sizeof bulk / sizeof bulk[0]; i++) {
        const struct dbg_dwc3_ep *e = &d->ep[bulk[i]];

        put(out, "ep%u: complete=%u notready=%u short=%u stall=%u recover=%u\n", bulk[i], e->n_complete,
            e->n_notready, e->n_short, e->n_stall, e->n_recover);
    }
    return MON_OK;
#endif
}

#define INPUT_RETRY     4  /* three-read attempts at one slot before it is called overwritten */
#define INPUT_HDR_BYTES 128
#define INPUT_EXT_BYTES 512 /* the counters and heads of struct input_ext, read in one copy */
#define INPUT_RAW_LINE  32
#define INPUT_RAW_COUNT 16 /* `input raw` prints at most this many records */
#define INPUT_HEX_BYTES 16
#define TOUCH_ID        0x75
#define TOUCH_HDR       INPUT_TOUCH_HDR /* the finger records start here, 30 bytes each */
#define TOUCH_FINGER    INPUT_TOUCH_FINGER
#define TOUCH_MAX_F     5
#define MON_RING_OTHER  (INPUT_RING_KEYLOG + 1) /* the log of frames no ring stores: not a report ring, no raw dump */

union input_slot {
    struct input_key_rec key;
    struct input_touch_rec touch;
    struct input_other_rec other;
};

#define EXT_OFF offsetof(struct input_status, ext)

/* Where a ring lives on the page and how much of it `input` prints: n defaults to def and is capped at cap. */
struct input_ring_desc {
    const char *name;
    u64 off, slots;
    u32 size, def, cap;
    bool ext; /* in struct input_ext: needs page version 2 */
};

/* Written with designators: check_docs.sh takes every brace followed by a quoted word in this file for a monitor command. */
static const struct input_ring_desc input_rings[] = {
    [INPUT_RING_KEY] = {.name = "key", .off = offsetof(struct input_status, key), .slots = INPUT_KEY_SLOTS,
                        .size = sizeof(struct input_key_rec), .def = 16, .cap = 64},
    [INPUT_RING_TOUCH] = {.name = "touch", .off = offsetof(struct input_status, touch), .slots = INPUT_TOUCH_SLOTS,
                          .size = sizeof(struct input_touch_rec), .def = 4, .cap = 64},
    [INPUT_RING_TRANS] = {.name = "trans", .off = EXT_OFF + offsetof(struct input_ext, trans), .slots = INPUT_TRANS_SLOTS,
                          .size = sizeof(struct input_touch_rec), .def = 16, .cap = 64, .ext = true},
    [INPUT_RING_KEYLOG] = {.name = "keylog", .off = EXT_OFF + offsetof(struct input_ext, keylog), .slots = INPUT_KEYLOG_SLOTS,
                           .size = sizeof(struct input_key_rec), .def = 128, .cap = 128, .ext = true},
    [MON_RING_OTHER] = {.name = "other", .off = EXT_OFF + offsetof(struct input_ext, other), .slots = INPUT_OTHER_SLOTS,
                        .size = sizeof(struct input_other_rec), .def = 64, .cap = 64, .ext = true},
};

static u32 input_ring_of(const char *s)
{
    for (u32 r = INPUT_RING_KEY; r <= MON_RING_OTHER; r++)
        if (is(s, input_rings[r].name))
            return r;
    return INPUT_RING_NONE;
}

static bool input_key_ring(u32 ring)
{
    return ring == INPUT_RING_KEY || ring == INPUT_RING_KEYLOG;
}

static u16 le16(const u8 *p)
{
    return p[0] | p[1] << 8;
}

#define INPUT_WAIT_POLLS 1000 /* and about 100 us: how long one pause between two attempts lasts at most */

/* After an unstable attempt: poll the seq word at addr until the writer is done with it (non-zero for a record or
 * snapshot, even for the stats block), at most INPUT_WAIT_POLLS reads or about 100 us. A capture takes a few us, so one
 * pause outlasts it; a writer that is gone costs the bound, not a hang. */
static void input_wait(u64 addr, bool even)
{
    u64 end = dbg_now() + dbg_ticks_per_ms() / 10;

    for (u32 i = 0; i < INPUT_WAIT_POLLS; i++) {
        u32 v;

        if (dbg_mem_read(addr, &v, sizeof v) || (even ? !(v & 1) : v != 0) || (s64)(dbg_now() - end) >= 0)
            return;
    }
}

/* One slot, read the way input_status.h says: seq, barrier, copy, barrier, seq. A slot that stays unstable
 * for INPUT_RETRY attempts, or never holds record idx, is overwritten. 0 whole copy, 1 overwritten, -1 fault.
 * dmb sy orders the loads at least as strongly as the dmb ishld of the contract. */
static int input_read_slot(u64 base, u32 ring, u64 idx, union input_slot *rec)
{
    const struct input_ring_desc *rd = &input_rings[ring];
    u64 addr = base + rd->off + idx % rd->slots * rd->size;

    for (u32 t = 0; t < INPUT_RETRY; t++) {
        u32 before, after;

        if (dbg_mem_read(addr, &before, sizeof before))
            return -1;
        dbg_dmb();
        if (dbg_mem_read(addr, rec, rd->size))
            return -1;
        dbg_dmb();
        if (dbg_mem_read(addr, &after, sizeof after))
            return -1;
        if (input_rec_stable(before, after, idx))
            return 0;
        if (t + 1 < INPUT_RETRY)
            input_wait(addr, false);
    }
    return 1;
}

/* One extreme-frame snapshot: stable when its generation is non-zero and unchanged around the copy. 0 whole copy,
 * 1 overwritten (or generation 0 on every attempt, which input_snap_unwritten tells apart), -1 fault. */
static int input_read_snap(u64 base, u32 k, struct input_touch_rec *rec)
{
    u64 addr = base + EXT_OFF + offsetof(struct input_ext, snap) + (u64)k * sizeof *rec;

    for (u32 t = 0; t < INPUT_RETRY; t++) {
        u32 before, after;

        if (dbg_mem_read(addr, &before, sizeof before))
            return -1;
        if (before) {
            dbg_dmb();
            if (dbg_mem_read(addr, rec, sizeof *rec))
                return -1;
            dbg_dmb();
            if (dbg_mem_read(addr, &after, sizeof after))
                return -1;
            if (input_snap_stable(before, after))
                return 0;
        }
        if (t + 1 < INPUT_RETRY)
            input_wait(addr, false);
    }
    return 1;
}

/* The counters and heads of the extension (first INPUT_EXT_BYTES of struct input_ext), accepted when stats_seq was even and
 * unchanged around the copy. 0 whole copy, 1 the writer kept changing it, 2 the seq was the same odd value on every attempt
 * (the writer stopped inside an update: eh holds the last copy, which may be inconsistent), -1 fault. */
static int input_read_ext(u64 base, u8 *eh)
{
    u64 ext = base + EXT_OFF, sq = ext + offsetof(struct input_ext, stats_seq);
    bool stuck = true;
    u32 first = 0;

    for (u32 t = 0; t < INPUT_RETRY; t++) {
        u32 before, after;

        if (dbg_mem_read(sq, &before, sizeof before))
            return -1;
        dbg_dmb();
        if (dbg_mem_read(ext, eh, INPUT_EXT_BYTES))
            return -1;
        dbg_dmb();
        if (dbg_mem_read(sq, &after, sizeof after))
            return -1;
        if (input_stats_stable(before, after))
            return 0;
        if (!t)
            first = before;
        if (!(before & 1) || after != before || before != first)
            stuck = false;
        if (t + 1 < INPUT_RETRY)
            input_wait(sq, true);
    }
    return stuck ? 2 : 1;
}

/* A field of the extension header copied out of the bytes read. */
#define EF(dst, field) dbg_memmove(&(dst), eh + offsetof(struct input_ext, field), sizeof(dst))

static int input_busy(struct dbg_mon_out *out)
{
    put(out, "input: stats busy (page changing)\n");
    return MON_ERR;
}

/* A snapshot that read as generation 0 on every attempt is empty only if the counters also say no frame set that extreme;
 * otherwise the writer was rewriting it. 1 empty, 0 not empty (called overwritten), -1 fault. */
static int input_snap_unwritten(u64 base, u32 k)
{
    u8 eh[INPUT_EXT_BYTES];
    struct input_touch_stats ts;
    int rc = input_read_ext(base, eh);

    if (rc < 0)
        return -1;
    if (rc == 1)
        return 0;
    EF(ts, touch);
    switch (k) {
        case INPUT_SNAP_XMIN:
        case INPUT_SNAP_XMAX:
            return ts.x_min > ts.x_max;
        case INPUT_SNAP_YMIN:
        case INPUT_SNAP_YMAX:
            return ts.y_min > ts.y_max;
        case INPUT_SNAP_NMAX:
            return !ts.n_max;
        default:
            return !ts.p_max;
    }
}

static const u8 *input_data(const union input_slot *r, u32 ring, u32 *len)
{
    bool key = input_key_ring(ring);
    u32 cap = key ? INPUT_KEY_DATA : INPUT_TOUCH_DATA;

    *len = r->key.h.len < cap ? r->key.h.len : cap;
    return key ? r->key.data : r->touch.data;
}

/* A record whose report was longer than the slot holds: the stored bytes are only the start of it. */
static void input_trunc(struct dbg_mon_out *out, const union input_slot *r)
{
    if (r->key.h.flags & INPUT_REC_TRUNC)
        put(out, " trunc %u", r->key.h.report_len);
}

static void input_key_line(struct dbg_mon_out *out, const char *name, u64 idx, const union input_slot *r)
{
    u32 len;
    const u8 *d = input_data(r, INPUT_RING_KEY, &len);

    put(out, "%s[%lu] t=%u if%u len %u:", name, idx, r->key.h.t_ms, r->key.h.iface, len);
    for (u32 i = 0; i < len && i < INPUT_HEX_BYTES; i++)
        put(out, " %02x", d[i]);
    if (len > INPUT_HEX_BYTES)
        put(out, " ...");
    if (r->key.h.iface == 2 && len >= 9 && d[0] == 1) {
        put(out, " | mods %02x keys %02x %02x %02x %02x %02x %02x", d[1], d[3], d[4], d[5], d[6], d[7], d[8]);
        if (len >= 10)
            put(out, " vendor %02x", d[9]);
    }
    input_trunc(out, r);
    put(out, "\n");
}

/* The leading fingers of a 0x75 report: x,y, major, pressure. */
static void input_fingers(struct dbg_mon_out *out, const u8 *d, u32 len)
{
    u32 nf = d[22] < TOUCH_MAX_F ? d[22] : TOUCH_MAX_F;

    for (u32 i = 0; i < nf && TOUCH_HDR + TOUCH_FINGER * (i + 1) <= len; i++) {
        const u8 *f = d + TOUCH_HDR + TOUCH_FINGER * i;

        put(out, " f%u %d,%d m%u p%u", i, (s16)le16(f + 4), (s16)le16(f + 6), le16(f + 18), le16(f + 26));
    }
}

static void input_touch_line(struct dbg_mon_out *out, const char *name, u64 idx, const union input_slot *r)
{
    u32 len;
    const u8 *d = input_data(r, INPUT_RING_TOUCH, &len);

    if (d[0] == TOUCH_ID && len >= TOUCH_HDR) {
        put(out, "%s[%lu] t=%u len %u id 75 n %u b23 %02x", name, idx, r->touch.h.t_ms, len, d[22], d[23]);
        input_fingers(out, d, len);
    } else {
        put(out, "%s[%lu] t=%u len %u:", name, idx, r->touch.h.t_ms, len);
        for (u32 i = 0; i < len && i < INPUT_HEX_BYTES; i++)
            put(out, " %02x", d[i]);
    }
    input_trunc(out, r);
    put(out, "\n");
}

static void input_other_line(struct dbg_mon_out *out, u64 idx, const union input_slot *r)
{
    const struct input_other_rec *o = &r->other;
    u32 n = o->size < INPUT_OTHER_DATA ? o->size : INPUT_OTHER_DATA;

    put(out, "other[%lu] if%u flags %04x len %u size %u count %u t=%u..%u:", idx, o->iface, o->flags, o->len, o->size,
        o->count, o->t_first, o->t_last);
    for (u32 i = 0; i < n; i++)
        put(out, " %02x", o->data[i]);
    put(out, "\n");
}

/* The last n records of one ring, oldest first. */
static int input_records(struct dbg_mon_out *out, u64 base, u32 ring, u64 head, u64 n)
{
    const char *name = input_rings[ring].name;
    union input_slot rec;

    for (u64 idx = head > n ? head - n : 0; idx < head; idx++) {
        int rc = input_read_slot(base, ring, idx, &rec);

        if (rc < 0)
            return fault(out);
        if (rc)
            put(out, "%s[%lu] overwritten\n", name, idx);
        else if (ring == MON_RING_OTHER)
            input_other_line(out, idx, &rec);
        else if (input_key_ring(ring))
            input_key_line(out, name, idx, &rec);
        else
            input_touch_line(out, name, idx, &rec);
    }
    return MON_OK;
}

static void input_hexdump(struct dbg_mon_out *out, const u8 *d, u32 len)
{
    for (u32 i = 0; i < len; i++) {
        if (i % INPUT_RAW_LINE == 0)
            put(out, "%s  %03x:", i ? "\n" : "", i);
        put(out, " %02x", d[i]);
    }
    if (len)
        put(out, "\n");
}

/* idx is an absolute record index, or with back > 0 the back-th newest record of the same header read (1 = newest).
 * count records are printed from there; the first one that is gone ends the dump with an error. */
static int input_raw(struct dbg_mon_out *out, u64 base, u32 ring, u64 head, u64 idx, u64 back, u64 count)
{
    const char *name = input_rings[ring].name;

    if (back) {
        if (back > head) {
            put(out, "raw %s[-%lu] not captured yet\n", name, back);
            return MON_ERR;
        }
        idx = head - back;
    }
    for (u64 k = 0; k < count; k++) {
        u64 i = idx + k; /* k > 0 only after idx < head, so this cannot wrap */
        union input_slot rec;
        u32 len = 0;
        const u8 *d;
        int rc = i < head ? input_read_slot(base, ring, i, &rec) : 1;

        if (rc < 0)
            return fault(out);
        if (rc) {
            /* the first record keeps the stage A wording; later ones are simply not there yet */
            put(out, i >= head && k ? "raw %s[%lu] not captured yet\n" : "raw %s[%lu] overwritten\n", name, i);
            return MON_ERR;
        }
        d = input_data(&rec, ring, &len);
        put(out, "raw %s[%lu] len %u", name, i, len);
        input_trunc(out, &rec);
        put(out, "\n");
        input_hexdump(out, d, len);
    }
    return MON_OK;
}

/* A field of the status page header copied out of the 128 bytes read (a cast to the full struct would claim 150 KiB). */
#define HF(field)                                                                                   \
    ({                                                                                              \
        __typeof__(((struct input_status *)0)->field) f_;                                           \
        dbg_memmove(&f_, hb + offsetof(struct input_status, field), sizeof f_);                     \
        f_;                                                                                         \
    })

/* The head of a ring: from the page header, or for the extension rings one aligned 8-byte load (single-copy atomic). The
 * records carry their own seqlock, so the rings do not depend on the counters' stats_seq: a core that stopped inside an update
 * leaves its last frames readable. */
static int input_head(struct dbg_mon_out *out, u64 base, const u8 *hb, u32 ring, u64 *head)
{
    u64 off;

    if (ring == INPUT_RING_KEY || ring == INPUT_RING_TOUCH) {
        *head = ring == INPUT_RING_KEY ? HF(key_head) : HF(touch_head);
        return MON_OK;
    }
    off = ring == INPUT_RING_TRANS ? offsetof(struct input_ext, trans_head)
          : ring == INPUT_RING_KEYLOG ? offsetof(struct input_ext, keylog_head)
                                      : offsetof(struct input_ext, other_head);
    if (dbg_mem_read(base + EXT_OFF + off, head, sizeof *head))
        return fault(out);
    return MON_OK;
}

/* The core block of the extension is written by the service core outside input_capture, so stats_seq does not cover it: every field
 * is taken with one aligned load of its own size (never a copy of the block), and the line is only as consistent as that (the mean
 * divides two fields loaded one after the other). It stays readable when stats_seq is stuck odd. */
#define CORE_OFF (EXT_OFF + offsetof(struct input_ext, core))
#define CF(dst, field)                                                                                                 \
    dbg_mem_read(base + CORE_OFF + offsetof(struct input_core_stats, field), &(dst), sizeof(dst))

static u32 ticks_us(u64 ticks)
{
    u64 per_ms = dbg_ticks_per_ms();

    return (u32)(ticks * 1000 / (per_ms ? per_ms : 1));
}

/* INPUT_SVC=tick images only: the tick-hosted service run (input_svc_tick.c). Each field is one aligned load, like the core block; the
 * line is not printed while every counter is zero (a `core` image never writes them). In a tick image gapmax above is the longest gap
 * between two run starts and `svc` the service rounds' own time; here is the whole run (rounds and the PHY-kick poll), the ticks that
 * left at the gate or at the lock, and the runs that stopped at the round bound. */
static int input_tick_line(struct dbg_mon_out *out, u64 base)
{
    u64 sum;
    u32 runs, tmax, gated, bound, busy;

#define TF(dst, field) dbg_mem_read(base + EXT_OFF + offsetof(struct input_ext, tick) + offsetof(struct input_tick_stats, field), &(dst), sizeof(dst))
    if (TF(sum, ticks_sum) || TF(runs, runs) || TF(tmax, ticks_max) || TF(gated, gated) || TF(bound, bound) || TF(busy, busy))
        return fault(out);
#undef TF
    if (runs || gated || bound || busy)
        put(out, "input: tick runs %u max %u us mean %u us skipped busy %u gated %u bound-hit %u\n", runs, ticks_us(tmax),
            runs ? ticks_us(sum / runs) : 0, busy, gated, bound);
    return MON_OK;
}

/* INPUT_SVC=tick images only: the launch helper (input_loop.c), the last guest core serving the EL2 work from input_handover until the guest starts it as a vCPU.
 * One aligned load per field; no line while no helper was recorded (a `core` image, a tick image that did not start one). helper_vcpu_ms 0 = it still serves. */
static int input_helper_line(struct dbg_mon_out *out, u64 base)
{
    u32 cpu, runs, vms, gap;

#define HF4(dst, blk, st, field) dbg_mem_read(base + EXT_OFF + offsetof(struct input_ext, blk) + offsetof(struct st, field), &(dst), sizeof(dst))
    if (HF4(cpu, core, input_core_stats, helper_cpu))
        return fault(out);
    if (!cpu)
        return MON_OK;
    if (HF4(runs, core, input_core_stats, helper_runs) || HF4(vms, core, input_core_stats, helper_vcpu_ms) ||
        HF4(gap, tick, input_tick_stats, launch_gap_max_us))
        return fault(out);
#undef HF4
    if (vms)
        put(out, "input: helper cpu%u runs %u vcpu after %u ms launch gap max %u us\n", cpu, runs, vms, gap);
    else
        put(out, "input: helper cpu%u runs %u serving launch gap max %u us\n", cpu, runs, gap);
    return MON_OK;
}

/* `input`, fourth header line: how the service core waits, its service and wait times, and a recorded fault. The fault fields are
 * stored before fault_count, so they are read between two reads of the count and accepted when the count did not move; a count that
 * keeps moving (the core faulted again while it was read) prints the last copy with " changing". */
static int input_core_line(struct dbg_mon_out *out, u64 base)
{
    u64 calls, smax, ssum, gmax, esr = 0, elr = 0, far = 0;
    u32 idle, wmax, nfault = 0, again = 0;
    bool moving = false;
    int rc;

    if (CF(calls, svc_calls) || CF(smax, svc_ticks_max) || CF(ssum, svc_ticks_sum) || CF(gmax, gap_ticks_max) ||
        CF(idle, idle_mode) || CF(wmax, wake_max))
        return fault(out);
    for (u32 t = 0; t < INPUT_RETRY; t++) {
        if (CF(nfault, fault_count))
            return fault(out);
        dbg_dmb();
        if (!nfault)
            break;
        if (CF(esr, fault_esr) || CF(elr, fault_elr) || CF(far, fault_far))
            return fault(out);
        dbg_dmb();
        if (CF(again, fault_count))
            return fault(out);
        moving = again != nfault;
        if (!moving)
            break;
    }
    put(out, "input: core idle %s gapmax %u us wakes %u svc %lu max %u us mean %u us faults %u\n", input_idle_name(idle),
        ticks_us(gmax), wmax, calls, ticks_us(smax), calls ? ticks_us(ssum / calls) : 0, nfault);
    if (nfault)
        put(out, "input: fault esr %lx elr %lx far %lx%s\n", esr, elr, far, moving ? " changing" : "");
    rc = input_tick_line(out, base);
    return rc != MON_OK ? rc : input_helper_line(out, base);
}
#undef CF

/* `input stats`: the counters of the extension. */
static int input_stats(struct dbg_mon_out *out, u64 base)
{
    u8 eh[INPUT_EXT_BYTES];
    struct input_ifc ifc[INPUT_IFACES];
    struct input_key_stats ks;
    struct input_touch_stats ts;
    u64 kh, oh, th;
    int rc = input_read_ext(base, eh);

    if (rc < 0)
        return fault(out);
    if (rc == 1)
        return input_busy(out);
    if (rc == 2)
        put(out, "input: stats writer stopped mid-update (values may be inconsistent)\n");
    EF(ifc, ifc);
    EF(ks, keys);
    EF(ts, touch);
    EF(th, trans_head);
    EF(kh, keylog_head);
    EF(oh, other_head);
    put(out, "input: ifaces");
    for (u32 i = 0; i < INPUT_IFACES; i++)
        put(out, " if%u %u/%u", i, ifc[i].reports, ifc[i].other);
    put(out, "\n");
    put(out, "input: touch frames75 %u other %u nmax %u hist", ts.frames75, ts.frames_other, ts.n_max);
    for (u32 i = 0; i < INPUT_N_HIST; i++)
        if (ts.n_hist[i])
            put(out, i == INPUT_N_HIST - 1 ? " n%u+:%u" : " n%u:%u", i, ts.n_hist[i]);
    put(out, "\n");
    if (ts.x_min > ts.x_max)
        put(out, "input: touch x none\n");
    else
        put(out, "input: touch x %d..%d y %d..%d mmax %u pmax %u\n", ts.x_min, ts.x_max, ts.y_min, ts.y_max, ts.m_max,
            ts.p_max);
    if (ts.frames75) {
        put(out, "input: touch hdr");
        for (u32 i = 0; i < INPUT_TOUCH_HDR; i++)
            put(out, " %02u:%02x-%02x", i, ts.hdr_min[i], ts.hdr_max[i]);
        put(out, "\n");
    }
    if (ts.x_min <= ts.x_max) {
        put(out, "input: touch fin");
        for (u32 i = 0; i < INPUT_TOUCH_FINGER; i++)
            put(out, " %02u:%02x-%02x", i, ts.fin_min[i], ts.fin_max[i]);
        put(out, "\n");
    }
    put(out, "input: keys mods %02x vendor %02x usages", ks.mods_or, ks.vendor_or);
    for (u32 u = 0; u < 8 * sizeof ks.usage_seen; u++)
        if (ks.usage_seen[u >> 3] & 1u << (u & 7))
            put(out, " %02x", u);
    put(out, " | keylog %lu other %lu trans %lu\n", kh, oh, th);
    return rc ? MON_ERR : MON_OK;
}

/* `input snap`: the six extreme frames, one line each. */
static int input_snaps(struct dbg_mon_out *out, u64 base)
{
    for (u32 k = 0; k < INPUT_SNAPS; k++) {
        struct input_touch_rec rec;
        int rc = input_read_snap(base, k, &rec);

        if (rc < 0)
            return fault(out);
        if (rc) {
            int e = input_snap_unwritten(base, k);

            if (e < 0)
                return fault(out);
            put(out, "snap %s %s\n", input_snap_name(k), e ? "empty" : "overwritten");
        } else {
            u32 len = rec.h.len < INPUT_TOUCH_DATA ? rec.h.len : INPUT_TOUCH_DATA;

            put(out, "snap %s gen %u t=%u len %u id 75 n %u b23 %02x", input_snap_name(k), rec.h.seq, rec.h.t_ms, len,
                rec.data[22], rec.data[23]);
            input_fingers(out, rec.data, len);
            put(out, "\n");
        }
    }
    return MON_OK;
}

/* `input raw snap <name>`: the stored bytes of one snapshot. */
static int input_raw_snap(struct dbg_mon_out *out, u64 base, u32 k)
{
    struct input_touch_rec rec;
    int rc = input_read_snap(base, k, &rec);
    u32 len;

    if (rc < 0)
        return fault(out);
    if (rc) {
        int e = input_snap_unwritten(base, k);

        if (e < 0)
            return fault(out);
        put(out, "raw snap %s %s\n", input_snap_name(k), e ? "empty" : "overwritten");
        return MON_ERR;
    }
    len = rec.h.len < INPUT_TOUCH_DATA ? rec.h.len : INPUT_TOUCH_DATA;
    put(out, "raw snap %s gen %u len %u\n", input_snap_name(k), rec.h.seq, len);
    input_hexdump(out, rec.data, len);
    return MON_OK;
}

/* `input [key|touch|trans|keylog|other] [n]`, `input stats`, `input snap`, `input raw key|touch|trans|keylog <index|-back>
 * [count]` and `input raw snap <name>`: the input core's status page and the evidence it captured. Only reads (guarded,
 * nothing is written and nothing is sent to a device), so it is safe before the driver started and while the input core
 * writes: a record is accepted only after the three-read check, the counters only after the stats_seq check. */
static int cmd_input(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out, u64 now)
{
    u8 hb[INPUT_HDR_BYTES];
    u64 base = m->env.mbox->input_status, n = 0, back = 0, count = 1, head;
    u32 ring = INPUT_RING_NONE, snap = INPUT_SNAPS;
    bool raw = argc >= 2 && is(argv[1], "raw"), have_n = false, stats = false, snaps = false;
    u32 age = 0;

    if (raw && argc >= 3 && is(argv[2], "snap")) {
        for (u32 k = 0; argc == 4 && k < INPUT_SNAPS; k++)
            if (is(argv[3], input_snap_name(k)))
                snap = k;
        if (snap == INPUT_SNAPS)
            return bad_args(out);
    } else if (raw) {
        bool rel = argc >= 4 && argv[3][0] == '-';

        if (argc < 4 || argc > 5 || !(ring = input_ring_of(argv[2])) || ring == MON_RING_OTHER ||
            !num(argv[3] + rel, &n) || (rel && !n) || (argc == 5 && (!num(argv[4], &count) || !count || count > INPUT_RAW_COUNT)))
            return bad_args(out);
        if (rel)
            back = n;
    } else if (argc == 2 && is(argv[1], "stats")) {
        stats = true;
    } else if (argc == 2 && is(argv[1], "snap")) {
        snaps = true;
    } else {
        if (argc > 3 || (argc >= 2 && !(ring = input_ring_of(argv[1]))) || (argc == 3 && !num(argv[2], &n)))
            return bad_args(out);
        have_n = argc == 3;
    }
    if (!base) {
        put(out, "input: not running\n");
        return MON_OK;
    }
    if (dbg_mem_read(base, hb, INPUT_HDR_BYTES))
        return fault(out);
    if (HF(magic) != INPUT_STATUS_MAGIC) {
        put(out, "input: bad magic 0x%lx\n", HF(magic));
        return MON_ERR;
    }
    if ((stats || snaps || snap != INPUT_SNAPS || (ring && input_rings[ring].ext)) && HF(version) < 2) {
        put(out, "input: no stats (page version %u)\n", HF(version));
        return MON_ERR;
    }
    if (snap != INPUT_SNAPS)
        return input_raw_snap(out, base, snap);
    if (stats)
        return input_stats(out, base);
    if (snaps)
        return input_snaps(out, base);
    if (raw) {
        int rc = input_head(out, base, hb, ring, &head);

        return rc ? rc : input_raw(out, base, ring, head, n, back, count);
    }

    if (HF(core_hb_t) && (s64)(now - HF(core_hb_t)) > 0)
        age = age_ms(now, HF(core_hb_t));
    put(out, "input: state %s cpu %d settle %u ms hb %lu age ", input_state_name(HF(state)), HF(cpu), HF(settle_ms),
        HF(core_hb));
    if (HF(core_hb_t))
        put(out, "%u ms", age);
    else
        put(out, "never"); /* the core has not beaten yet: no age to give */
    if (HF(claimed)) /* the obhid claim (el2_obhid.h): what its first call returned, at counter ms */
        put(out, " claim %d at %u ms", HF(claim_rc), HF(claim_ms));
    put(out, "\n");
    put(out, "input: mtp %s tp %s keyboard %s mtfw %s %u bytes crc32 %08x load %s\n", input_mtp_name(HF(mtp_state)),
        input_tp_name(HF(tp_state)), HF(kbd_ready) ? "ready" : "not ready", input_mtfw_name(HF(mtfw)), HF(mtfw_len),
        HF(mtfw_crc32), input_load_name(HF(load)));
    put(out, "input: frames %u key %lu touch %lu desync %u badcsum %u rxmax %u cmds %lu unsupported %u ignored %u uncaptured %u\n",
        HF(frames), HF(key_head), HF(touch_head), HF(desync), HF(bad_csum), HF(rx_max), HF(cmd_head),
        HF(cmd_unsupported), HF(ignored), HF(uncaptured));
    if (HF(version) >= 2) {
        int rc = input_core_line(out, base);

        if (rc)
            return rc;
    }
    for (u32 r = INPUT_RING_KEY; r <= MON_RING_OTHER; r++) {
        const struct input_ring_desc *rd = &input_rings[r];
        int rc;

        if (ring ? r != ring : r > INPUT_RING_TOUCH)
            continue;
        rc = input_head(out, base, hb, r, &head);
        if (rc)
            return rc;
        rc = input_records(out, base, r, head, have_n && n < rd->cap ? n : have_n ? rd->cap : rd->def);
        if (rc)
            return rc;
    }
    return MON_OK;
}
#undef HF
#undef EF

/* `input inject key|chord|text|touch`: test input where the device's own input enters (docs/obhid-debug.md section 5). Keys go to the
 * key ring of the debug obhid driver's page while it is registered and a session is attached, else to the inject ring of the vinput
 * page, where the virtual keyboard's poll takes them the way it takes physical keys, else nowhere (an error). Touch ops go to obhid's
 * touch ring or nowhere. The first parse validates and counts the events and keeps them for obhid's page; the vinput ring is written
 * by a second parse. A ring's head moves only after every slot is written, so a command that does not fit or fails leaves nothing
 * queued. */
#define INJECT_TEXT_MAX 48 /* characters after the escapes */
#define INJECT_CHORD_MAX 6
#define INJECT_KEY_NAME 8
#define INJECT_EVENTS_MAX (INJECT_TEXT_MAX * 4) /* Shift down, key down, key up, Shift up per character: the most one command makes */

struct inj_out {
    u64 base, head; /* the page, and inj_head at the start of the command */
    u32 n;          /* events produced so far */
    bool write, fail;
    struct obhid_dbg_ev *ev; /* the first parse keeps every event here, for obhid's page (at most INJECT_EVENTS_MAX) */
};

static void inj_ev(struct inj_out *o, u8 code, u8 down)
{
    if (o->write && !o->fail) {
        u64 idx = o->head + o->n;
        struct vinput_inj s = {.seq = (u32)(idx + 1), .kind = VINPUT_INJ_KEY, .code = code, .down = down};

        o->fail = dbg_mem_write(o->base + offsetof(struct vinput_page, inj) + idx % VINPUT_INJ_SLOTS * sizeof s, &s, sizeof s);
    } else if (o->ev && o->n < INJECT_EVENTS_MAX) {
        o->ev[o->n] = (struct obhid_dbg_ev){.usage = code, .down = down, .zero = 0};
    }
    o->n++;
}

/* A key word of len chars: a name, or a usage 0x04..0xE7. */
static bool inj_key(const char *s, u32 len, u8 *usage)
{
    char w[INJECT_KEY_NAME];
    u64 v;

    if (!len || len >= sizeof w)
        return false;
    for (u32 i = 0; i < len; i++)
        w[i] = s[i];
    w[len] = 0;
    if (vinput_key_name(w, usage))
        return true;
    if (!num(w, &v) || v < 0x04 || v > 0xE7)
        return false;
    *usage = (u8)v;
    return true;
}

static bool inj_chord(struct inj_out *o, const char *s)
{
    u8 keys[INJECT_CHORD_MAX];
    u32 n = 0;

    for (;;) {
        u32 len = 0;

        while (s[len] && s[len] != '+')
            len++;
        if (n == INJECT_CHORD_MAX || !inj_key(s, len, &keys[n++]))
            return false;
        if (!s[len])
            break;
        s += len + 1;
    }
    for (u32 i = 0; i < n; i++)
        inj_ev(o, keys[i], 1);
    for (u32 i = n; i-- > 0;)
        inj_ev(o, keys[i], 0);
    return true;
}

/* One character of `inject text`: Shift down around it when the layout needs it. */
static bool inj_char(struct inj_out *o, u32 *chars, char c)
{
    bool shift;
    u8 usage;

    if (++*chars > INJECT_TEXT_MAX || !vinput_ascii_key(c, &usage, &shift))
        return false;
    if (shift)
        inj_ev(o, 0xE1, 1);
    inj_ev(o, usage, 1);
    inj_ev(o, usage, 0);
    if (shift)
        inj_ev(o, 0xE1, 0);
    return true;
}

/* The words joined with single spaces; \n, \t and \\ are escapes, any other backslash is an error. */
static bool inj_text(struct inj_out *o, int argc, char **argv)
{
    u32 chars = 0;

    for (int a = 3; a < argc; a++) {
        if (a > 3 && !inj_char(o, &chars, ' '))
            return false;
        for (const char *p = argv[a]; *p; p++) {
            char c = *p;

            if (c == '\\') {
                c = *++p;
                c = c == 'n' ? '\n' : c == 't' ? '\t' : c == '\\' ? '\\' : 0;
                if (!c)
                    return false;
            }
            if (!inj_char(o, &chars, c))
                return false;
        }
    }
    return true;
}

/* One pass over the command: false for arguments that are not valid. */
static bool inj_gen(struct inj_out *o, int argc, char **argv)
{
    if (is(argv[2], "text"))
        return argc >= 4 && inj_text(o, argc, argv);
    if (is(argv[2], "chord"))
        return argc == 4 && inj_chord(o, argv[3]);
    if (is(argv[2], "key") && (argc == 4 || argc == 5)) {
        u8 usage;
        bool down = argc == 5 && is(argv[4], "down"), up = argc == 5 && is(argv[4], "up");

        if (!inj_key(argv[3], dbg_strlen(argv[3]), &usage) || (argc == 5 && !down && !up && !is(argv[4], "tap")))
            return false;
        if (!up)
            inj_ev(o, usage, 1);
        if (!down)
            inj_ev(o, usage, 0);
        return true;
    }
    return false;
}

/* The vinput sink (the virtual keyboard's inject ring, until P:T30 removes it): the second parse writes the slots. */
static int inj_vinput(u64 base, int argc, char **argv, u32 n, struct dbg_mon_out *out)
{
    struct inj_out o = {.base = base};
    u64 magic, tail, head;
    u32 room;

    if (dbg_mem_read(o.base, &magic, sizeof magic) || dbg_mem_read(o.base + offsetof(struct vinput_page, inj_head), &head, sizeof head) ||
        dbg_mem_read(o.base + offsetof(struct vinput_page, inj_tail), &tail, sizeof tail))
        return fault(out);
    if (magic != VINPUT_MAGIC) {
        put(out, "input: inject: bad page magic 0x%lx\n", magic);
        return MON_ERR;
    }
    room = head - tail > VINPUT_INJ_SLOTS ? 0 : VINPUT_INJ_SLOTS - (u32)(head - tail);
    if (n > room) {
        put(out, "input: inject full: %u events, room %u (head %lu tail %lu)\n", n, room, head, tail);
        return MON_ERR;
    }
    o.write = true;
    o.head = head;
    inj_gen(&o, argc, argv);
    if (o.fail)
        return fault(out);
    dbg_dmb(); /* every slot is visible before the head that publishes it */
    head += o.n;
    if (dbg_mem_write(o.base + offsetof(struct vinput_page, inj_head), &head, sizeof head))
        return fault(out);
    put(out, "input: inject %u events queued (head %lu)\n", o.n, head);
    return MON_OK;
}

/* The obhid page writer's memory (dbg_obhid_inj.h): the debug core's guarded accesses, then dbg_dmb between the slots and the head. */
static int inj_rd(void *ctx, u64 addr, void *dst, u32 len)
{
    (void)ctx;
    return dbg_mem_read(addr, dst, len) ? -1 : 0;
}

static int inj_wr(void *ctx, u64 addr, const void *src, u32 len)
{
    (void)ctx;
    return dbg_mem_write(addr, src, len) ? -1 : 0;
}

static void inj_dmb(void *ctx)
{
    (void)ctx;
    dbg_dmb();
}

/* The result line of obhid_inj_put_keys / obhid_inj_put_touch (docs/obhid-debug.md section 5). */
static int inj_obhid_result(int rc, const struct obhid_inj_res *r, u32 n, bool touch, struct dbg_mon_out *out)
{
    const char *what = touch ? " touch" : "", *unit = touch ? "ops" : "events";

    switch (rc) {
        case OBHID_INJ_OK:
            put(out, "input: inject%s %u %s queued (head %lu)\n", what, n, unit, r->head);
            return MON_OK;
        case OBHID_INJ_FULL:
            put(out, "input: inject%s full: %u %s, room %u (head %lu tail %lu)\n", what, n, unit, r->room, r->head, r->tail);
            return MON_ERR;
        case OBHID_INJ_BAD_MAGIC:
            put(out, "input: inject: bad page magic 0x%lx\n", r->magic);
            return MON_ERR;
        case OBHID_INJ_BAD_VERSION:
            put(out, "input: inject%s: bad page version %u\n", touch ? " touch" : "", r->version);
            return MON_ERR;
        default:
            return fault(out);
    }
}

/* `input inject touch tap|click|move|scroll ...`: touch ops for obhid's touch ring (D§6.6); no other sink exists. */
static int inj_touch(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    volatile struct dbg_mbox *mb = m->env.mbox;
    const struct obhid_inj_mem mem = {NULL, inj_rd, inj_wr, inj_dmb};
    struct obhid_dbg_tev ops[OBHID_DBG_TSLOTS]; /* the largest command (scroll, 32 steps) is 102 ops */
    struct obhid_inj_res r;
    u64 page;
    int n, rc;

    n = obhid_inj_touch_ops(argc - 3, argv + 3, ops, OBHID_DBG_TSLOTS);
    if (n < 0)
        return bad_args(out);
    page = __atomic_load_n(&mb->obhid_test, __ATOMIC_ACQUIRE); /* one read: the sink and the writes use the same page */
    if (obhid_inj_sink(page, mb->host_attached, mb->vinput, true) != OBHID_INJ_SINK_OBHID) {
        put(out, "input: inject touch: no obhid page\n");
        return MON_ERR;
    }
    rc = obhid_inj_put_touch(&mem, page, ops, (u32)n, &r);
    return inj_obhid_result(rc, &r, (u32)n, true, out);
}

static int cmd_inject(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    volatile struct dbg_mbox *mb = m->env.mbox;
    const struct obhid_inj_mem mem = {NULL, inj_rd, inj_wr, inj_dmb};
    struct obhid_dbg_ev ev[INJECT_EVENTS_MAX];
    struct inj_out o = {.ev = ev};
    struct obhid_inj_res r;
    u64 page;
    int rc;

    if (argc >= 3 && is(argv[2], "touch"))
        return inj_touch(m, argc, argv, out);
    if (argc < 3 || !inj_gen(&o, argc, argv) || o.n > INJECT_EVENTS_MAX)
        return bad_args(out);
    page = __atomic_load_n(&mb->obhid_test, __ATOMIC_ACQUIRE); /* one read: the sink and the writes use the same page */
    switch (obhid_inj_sink(page, mb->host_attached, mb->vinput, false)) {
        case OBHID_INJ_SINK_OBHID:
            rc = obhid_inj_put_keys(&mem, page, ev, o.n, &r);
            return inj_obhid_result(rc, &r, o.n, false, out);
        case OBHID_INJ_SINK_VINPUT:
            return inj_vinput(mb->vinput, argc, argv, o.n, out);
        default:
            put(out, "input: inject: no test input sink (no obhid page, no virtual keyboard)\n");
            return MON_ERR;
    }
}

#ifndef RELEASE
/* `obhid`: the debug obhid driver's page (docs/obhid-debug.md section 5), read-only (no write to the page or any device). One copy of
 * 0x00..0x3F, the four ring indices and the counters block 0x180..0x3FF, which obhid brackets with the seqlock diag_seq: a copy counts
 * only when diag_seq read before and after it is the same even value, OBHID_SEQ_TRIES attempts. */
#define OBHID_HDR_LEN   0x40
#define OBHID_BLK_OFF   offsetof(struct obhid_dbg_page, diag_seq)
#define OBHID_BLK_LEN   (offsetof(struct obhid_dbg_page, ev) - OBHID_BLK_OFF)
#define OBHID_SEQ_TRIES 3
_Static_assert(OBHID_BLK_OFF == 0x180 && OBHID_BLK_OFF + OBHID_BLK_LEN == 0x400, "the counters block of docs/obhid-debug.md section 3");

/* The counters block as obhid wrote it, as one copy (the seqlock's), or false when the writer never let a copy settle. */
static int obhid_counters(u64 page, struct obhid_dbg_page *c, bool *settled)
{
    u64 seq_at = page + OBHID_BLK_OFF;

    *settled = false;
    for (u32 i = 0; i < OBHID_SEQ_TRIES; i++) {
        u32 s1, s2;

        if (dbg_mem_read(seq_at, &s1, sizeof s1))
            return -1;
        dbg_dmb();
        if (dbg_mem_read(seq_at, &c->diag_seq, OBHID_BLK_LEN))
            return -1;
        dbg_dmb();
        if (dbg_mem_read(seq_at, &s2, sizeof s2))
            return -1;
        if (s1 == s2 && !(s1 & 1)) {
            *settled = true;
            return 0;
        }
    }
    return 0;
}

#define OD(field) c.diag[offsetof(struct obhid_diag, field) / 4]

static int cmd_obhid(struct dbg_mon *m, int argc, struct dbg_mon_out *out)
{
    u64 page = __atomic_load_n(&m->env.mbox->obhid_test, __ATOMIC_ACQUIRE);
    struct obhid_dbg_page c; /* only the parts read below are filled */
    bool settled;
    u32 io_n;

    if (argc != 1)
        return bad_args(out);
    if (!page) {
        put(out, "obhid: not registered\n");
        return MON_OK;
    }
    if (dbg_mem_read(page, &c, OBHID_HDR_LEN))
        return fault(out);
    if (c.magic != OBHID_DBG_MAGIC) {
        put(out, "obhid: bad magic 0x%lx\n", c.magic);
        return MON_ERR;
    }
    if (!c.start_valid) {
        put(out, "obhid: start pending\n");
        return MON_OK;
    }
    /* obhid writes the start block, a dmb, then start_valid: once start_valid reads set, the block is read again after a dmb */
    dbg_dmb();
    if (dbg_mem_read(page + offsetof(struct obhid_dbg_page, rec_flags), &c.rec_flags, offsetof(struct obhid_dbg_page, start_valid) -
                                                                                        offsetof(struct obhid_dbg_page, rec_flags)) ||
        dbg_mem_read(page + offsetof(struct obhid_dbg_page, ev_head), &c.ev_head, sizeof c.ev_head) ||
        dbg_mem_read(page + offsetof(struct obhid_dbg_page, ev_tail), &c.ev_tail, sizeof c.ev_tail) ||
        dbg_mem_read(page + offsetof(struct obhid_dbg_page, tev_head), &c.tev_head, sizeof c.tev_head) ||
        dbg_mem_read(page + offsetof(struct obhid_dbg_page, tev_tail), &c.tev_tail, sizeof c.tev_tail) || obhid_counters(page, &c, &settled))
        return fault(out);
    put(out, "obhid: start 0x%08x claim %d tp_loaded %u collections 0x%x\n", c.start_status, c.claim_rc,
        (c.rec_flags & OBHID_INJ_REC_TP_LOADED) ? 1u : 0u, c.collections);
    if (!settled) {
        put(out, "obhid: counters busy (page changing)\n");
        return MON_ERR;
    }
    put(out, "obhid: counters mbox_rx %u rx_frames %u rx_desync %u received %u submitted %u dropped %u last_error 0x%08x\n", c.mbox_rx,
        c.rx_frames, c.rx_desync, c.received, c.submitted, c.dropped, c.last_error);
    put(out, "obhid: inject head %lu tail %lu events %u touch_frames %u bad %u\n", c.ev_head, c.ev_tail, c.inj_events, c.inj_touch,
        c.inj_bad);
    put(out, "obhid: inject touch head %lu tail %lu\n", c.tev_head, c.tev_tail);
    put(out, "obhid: diag rep_kbd %u rep_touch %u rep_other %u if0_msgs %u if0_f0 %u rx_max %u rx_badcsum %u resync_words %u mbox_echo %u "
             "mbox_ignored %u out_reports %u feat_get %u feat_set %u input_mode %u polls %u irqs %u\n",
        OD(rep_kbd), OD(rep_touch), OD(rep_other), OD(if0_msgs), OD(if0_f0), OD(rx_max), OD(rx_badcsum), OD(resync_words), OD(mbox_echo),
        OD(mbox_ignored), OD(out_reports), OD(feat_get), OD(feat_set), OD(input_mode), OD(polls), OD(irqs));
    put(out, "obhid: probe d0 entries %u first_prev %u last_prev %u exits %u last_target %u\n", c.probe.d0_entries,
        c.probe.d0_first_prev, c.probe.d0_last_prev, c.probe.d0_exits, c.probe.d0_last_target);
    io_n = c.probe.io_n < OBHID_DBG_PROBE_IO ? c.probe.io_n : OBHID_DBG_PROBE_IO; /* the guest's count, bounded by the table */
    for (u32 i = 0; i < io_n; i++) {
        const struct obhid_dbg_io *io = &c.probe.io[i];

        put(out, "obhid: probe io ioctl 0x%08x inlen %u outlen %u t3 0x%08x rlen %u rid %u rbuf_delta %d\n", io->ioctl, io->inlen,
            io->outlen, io->t3, io->rlen, io->rid, io->rbuf_delta);
    }
    return MON_OK;
}
#undef OD
#endif

static void trace_line(struct dbg_mon_out *out, const char *tag, u32 idx, const struct vinput_trace_rec *r)
{
    put(out, "vxhci: %s", tag);
    if (idx != ~0u)
        put(out, "[%u]", idx);
    put(out, " %s slot %u ep %u cc %u site %s trb %08x %08x %08x %08x\n", vinput_trace_kind(r->kind), r->slot, r->ep, r->cc,
        vinput_trace_site(r->site), r->d[0], r->d[1], r->d[2], r->d[3]);
}

/* `vxhci trace`: the trace ring of the page (vinput_page.h), oldest entry first, and the first refusal */
static int vxhci_trace(u64 base, struct dbg_mon_out *out)
{
    struct vinput_trace tr __attribute__((aligned(8)));
    u32 n, from, stalls;

    /* one copy, no seqlock: while the guest runs one entry (the oldest, or the newest) can be torn or stale */
    if (dbg_mem_read(base + offsetof(struct vinput_page, tr), &tr, sizeof tr) ||
        dbg_mem_read(base + offsetof(struct vinput_page, c.stalls), &stalls, sizeof stalls))
        return fault(out);
    /* refused: model refusals only; the device's Stalls are counted apart (`stalls`, also in the trace ring as site td_stall) */
    put(out, "vxhci: trace n %u refused %u stalls %u slots %u\n", tr.n, tr.refused, stalls, VINPUT_TRACE_SLOTS);
    if (tr.refused)
        trace_line(out, "first_refusal", ~0u, &tr.first);
    n = tr.n < VINPUT_TRACE_SLOTS ? tr.n : VINPUT_TRACE_SLOTS;
    from = tr.n - n;
    for (u32 k = from; k != tr.n; k++)
        trace_line(out, "tr", k, &tr.r[k % VINPUT_TRACE_SLOTS]);
    return MON_OK;
}

/* `usbpt [regs]` (dbg_usbpt.c): a copy of struct el2_usbpt_stat from the EL2 image, read without a lock (counters, a torn one is a count apart), and for
 * `regs` guarded 32-bit reads only, no write and no clear of any RW1C bit. */
static int usbpt_rd32(void *ctx, u64 addr, u32 *val)
{
    u64 v;

    UNUSED(ctx);
    if (dbg_mmio_read(addr, 4, &v))
        return 1;
    *val = (u32)v;
    return 0;
}

#ifdef OB_DCPX
/* the ids of the first calls after the bind, hex, comma separated ("-" when none) */
static const char *dpx_order(const struct dcpx_link *l, char *buf)
{
    unsigned n = 0;

    buf[0] = '-';
    buf[1] = 0;
    for (u32 i = 0; i < l->norder && i < DCPX_LINK_ORDER && n + 4 < 64; i++)
        n += (unsigned)dbg_snprintf(buf + n, 64 - n, i ? ",%x" : "%x", l->order[i]);
    return buf;
}

/* the W2b state of a session's link (fwd on, round trip, rate / lanes / up, the training verdict) as the tail of its dpx line */
static const char *dpx_fwd_tail(const struct dcpx_el2_stat *st, char *buf, unsigned cap)
{
    char tr[24];

    if (st->ls.train_by_hpd)
        dbg_snprintf(tr, sizeof tr, "hpd");
    else if (st->ls.train_seen)
        dbg_snprintf(tr, sizeof tr, "ret:0x%x", st->ls.train_ret);
    else
        dbg_snprintf(tr, sizeof tr, "none");
    dbg_snprintf(buf, cap, " fwd on=%u rt_last_us=%lu rt_max_us=%lu fin_last_us=%lu fin_max_us=%lu dropped=%u rate=0x%x lanes=%u up=%u train=%s", st->fwd_on, st->rt_last_us,
                 st->rt_max_us, st->fin_last_us, st->fin_max_us, st->fwd_dropped, st->ls.rate, st->ls.lanes, st->ls.up, tr);
    return buf;
}

#ifdef OB_DCPX_LATCH
/* the latch poll of one external display: what was asked, what came back, commit -> gone */
static void dcpx_latch_line(unsigned n, const struct dcpx_el2_stat *st, struct dbg_mon_out *out)
{
    const struct dcpx_latch *l = &st->latch;

    put(out, "dcpx: dcpext%u latch mode=%s state=%s why=%s asked=%u answered=%u held=%u gone=%u (first=%u early=%u) unknown=%u last=0x%x lost=%u never_gone=%u held_at_end=%u gone_us min=%u mean=%u "
             "max=%u h <4ms %u <8 %u <12 %u <17 %u <25 %u <34 %u more %u id=%u gaps=%u swaps=%u\n", n, dcpx_latch_mode_name(l->mode), dcpx_latch_state_name(l->st), dcpx_latch_why_name(l->why),
        l->asked, l->answered, l->n_held, l->n_gone, l->n_first, l->n_early, l->n_unknown, l->unknown_rc, l->n_lost, l->n_miss, st->xf_held_end, l->lat_min,
        l->n_gone ? (u32)(l->lat_sum / l->n_gone) : 0, l->lat_max, l->hist[0], l->hist[1], l->hist[2], l->hist[3], l->hist[4], l->hist[5], l->hist[6], st->xf_id, st->xf_id_gaps, st->xf_ok);
}
#endif

/* `dcpx [ring]`: read-only; the counters are read without the session locks (a torn word at worst) */
static int cmd_dcpx(int argc, char **argv, struct dbg_mon_out *out)
{
    static const char *const stn[] = {"absent", "attaching", "attached", "linked", "modeset", "dead"};
    struct dcpx_el2_glob g;
    char ord[64], tail[160];
    bool ring = argc >= 2 && is(argv[1], "ring");
    bool crash = argc == 3 && is(argv[1], "crash");
#ifdef OB_DCP_FLIP_IRQ
    if (argc >= 2 && argc <= 3 && is(argv[1], "panel")) { /* `dcpx panel [off|on]`: the same of the internal panel's DCP */
        struct dcp_flip_irq_stat st;

        if (argc == 3) {
            if (!is(argv[2], "off") && !is(argv[2], "on"))
                return bad_args(out);
            dcp_flip_irq_set(is(argv[2], "on"));
        }
        dcp_flip_irq_stat(&st);
        put(out, "dcpx: panel irq switch=%s vec=0x%x armed=%d parked=%d takes=%u busy=%u swaps=%u asked=%u gone=%u lost=%u flip_lock_hold_ns_max=%lu\n", st.on ? "on" : "off", st.vec, st.armed,
            st.parked, st.takes, st.busy, st.swaps, st.asked, st.gone, st.lost, dcp_flip_lock_hold_max_ns());
        return MON_OK;
    }
#endif
#ifdef OB_DCPX_IRQ
    if (argc >= 2 && argc <= 3 && is(argv[1], "irq")) { /* `dcpx irq [off|on]`: the mailbox interrupt (EL2 memory only; off: a line stays masked from its next event on) */
        if (argc == 3) {
            if (!is(argv[2], "off") && !is(argv[2], "on"))
                return bad_args(out);
            dcpx_el2_irq_set(is(argv[2], "on"));
        }
        put(out, "dcpx: irq switch=%s\n", dcpx_el2_irq_get() ? "on" : "off");
        for (unsigned n = 0; n < DCPX_NSESS; n++) {
            struct dcpx_el2_stat st;

            dcpx_el2_stat(n, &st);
            put(out, "dcpx: dcpext%u irq vec=0x%x armed=%d takes=%u parked=%u kicks=%u storm=%d swaps=%u lat_avg_us=%u lat_max_us=%u\n", n, st.u5_vec, st.irq_armed, st.irq_takes, st.irq_parked,
                st.kicks, st.irq_storm, st.xf_ok, st.xf_lat_avg_us, st.xf_lat_max_us);
        }
        return MON_OK;
    }
#endif
#ifdef OB_DCPX_LATCH
    if (argc >= 2 && argc <= 3 && is(argv[1], "latch")) { /* `dcpx latch [off|ask|done]`: the switches of the latch poll (EL2 memory only), then one line per display */
        if (argc == 3) {
            u32 m = is(argv[2], "off") ? DCPX_LM_OFF : is(argv[2], "ask") ? DCPX_LM_ASK : is(argv[2], "done") ? DCPX_LM_DONE : 3;

            if (m > DCPX_LM_DONE)
                return bad_args(out);
            dcpx_el2_latch_set(m);
        }
        put(out, "dcpx: latch switch=%s\n", dcpx_latch_mode_name(dcpx_el2_latch_get()));
        for (unsigned n = 0; n < DCPX_NSESS; n++) {
            struct dcpx_el2_stat st;

            dcpx_el2_stat(n, &st);
            if (st.xf_open || st.latch.asked)
                dcpx_latch_line(n, &st, out);
        }
        return MON_OK;
    }
#endif
    int only = -1; /* `dcpx ring <n>`: one session's ring (4 x 64 lines may not fit a reply) */
    u32 cr_off = 0;

    if (crash) { /* `dcpx crash <byte offset>`: the status below shows that window of the crashlog buffer */
        u64 v;

        if (!num(argv[2], &v) || v > 0xffffffffull)
            return bad_args(out);
        cr_off = (u32)v;
        dcpx_el2_crashlog_at(cr_off);
    } else if (argc > 3 || (argc >= 2 && !ring) || (argc == 3 && (argv[2][0] < '0' || argv[2][0] >= '0' + DCPX_NSESS || argv[2][1])))
        return bad_args(out);
    if (!crash)
        dcpx_el2_crashlog_at(0);
    if (argc == 3 && !crash)
        only = argv[2][0] - '0';
    dcpx_el2_glob(&g);
    for (unsigned n = 0; n < DCPX_NSESS; n++) {
        struct dcpx_el2_stat st;

        dcpx_el2_stat(n, &st);
        if (ring) {
            const char *l;

            if (only >= 0 && (unsigned)only != n)
                continue;
            put(out, "dcpx: dcpext%u ring %u lines ever, kept:\n", n, st.ring_total);
            for (u32 i = 0; (l = dcpx_el2_ring_line(n, i)); i++)
                put(out, "dcpx: dcpext%u  %s\n", n, l);
            continue;
        }
        put(out, "dcpx: dcpext%u state=%s gate=%d attach rc=%d step=%u ms=%u msgs=%u syslog=%u calls=%u refused=%u unknown=%u noted=%u deferred_tx=%u late=%u tx_refused=%u pending=%u "
                 "crashed=%u dead=%u pool=0x%lx merged=%u stalls=%u held=%u unanswered=%u revived=%u\n",
            n, st.state < 6 ? stn[st.state] : "?", st.gate, st.attach_rc, st.step, st.attach_ms, st.msgs, st.syslog_lines, st.cnt.calls, st.cnt.refused, st.cnt.unknown, st.cnt.noted,
            st.txq_deferred, st.txq_late, st.txq_refused, st.txq_pending, st.crashed, st.dead, st.pool,
            st.txq_merged, st.txq_stalls, st.rx_held, st.unanswered, st.revived);
        if (st.link.bound)
            put(out, "dcpx: dcpext%u dpx bound port=%u dpin=%u stage=%s word=0x%lx posts v=%d c=%d r=%d first_call_us=%lu calls_since_bind=%u order=%s fwd q=%u replied=%u timeout=%u stale=%u defer_busy=%u%s\n",
                n, st.link.port, st.link.k, dcpx_link_stage_name(st.link.stage), st.link.word, st.link.rc[0], st.link.rc[1], st.link.rc[2], st.link.first_call_us, st.link.calls_since_bind,
                dpx_order(&st.link, ord), st.fwd_q, st.fwd_replied, st.fwd_timeout, st.fwd_stale, st.defer_busy, dpx_fwd_tail(&st, tail, sizeof tail));
        else
            put(out, "dcpx: dcpext%u dpx unbound stage=%s fwd q=%u replied=%u timeout=%u stale=%u defer_busy=%u%s\n", n, dcpx_link_stage_name(st.link.stage), st.fwd_q, st.fwd_replied,
                st.fwd_timeout, st.fwd_stale, st.defer_busy, dpx_fwd_tail(&st, tail, sizeof tail));
        if (st.link.bound || st.mm.stage != DCPX_MM_IDLE)
            put(out, "dcpx: dcpext%u mode stage=%s w=%u h=%u hz=%u idx=%u hpd=%d timings=%u colors=%u posts=%u rc=%d why=%s fail_stage=%s t_link_ms=%u t_mode_ms=%u t_rate0_ms=%u sdp_err=%u\n", n,
                dcpx_mm_stage_name(st.mm.stage), st.mm.w, st.mm.h, st.mm.hz, st.mm.picked, st.mm.hpd, st.n_timings, st.n_colors, st.mm.nposts, st.mm.rc, dcpx_mm_why_name(st.mm.why),
                dcpx_mm_stage_name(st.mm.fail_stage), st.t_link_ms, st.t_mode_ms, st.t_rate0_ms, st.ls.sdp_err);
        if (!ring && st.crashed_seen) {
            u32 q;

            put(out, "dcpx: dcpext%u crashlog buf dva=0x%lx len=0x%lx off=0x%x copied=%u\n", n, st.crashlog_pa, st.crashlog_buflen, cr_off, st.crashlog_len);
            for (q = 0; q < 128 && q < st.crashlog_len; q += 32)
                put(out, "dcpx: dcpext%u crashlog hex[%u]: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n", n, q,
                    st.crashlog[q], st.crashlog[q + 1], st.crashlog[q + 2], st.crashlog[q + 3], st.crashlog[q + 4], st.crashlog[q + 5], st.crashlog[q + 6], st.crashlog[q + 7],
                    st.crashlog[q + 8], st.crashlog[q + 9], st.crashlog[q + 10], st.crashlog[q + 11], st.crashlog[q + 12], st.crashlog[q + 13], st.crashlog[q + 14], st.crashlog[q + 15],
                    st.crashlog[q + 16], st.crashlog[q + 17], st.crashlog[q + 18], st.crashlog[q + 19], st.crashlog[q + 20], st.crashlog[q + 21], st.crashlog[q + 22], st.crashlog[q + 23],
                    st.crashlog[q + 24], st.crashlog[q + 25], st.crashlog[q + 26], st.crashlog[q + 27], st.crashlog[q + 28], st.crashlog[q + 29], st.crashlog[q + 30], st.crashlog[q + 31]);
        }
        if (!ring && st.crashlog_len) { /* W3: the strings of the DCP's crashlog (>= 5 printable bytes each) */
            u32 k = 0, i, lines = 0;
            char sb[100];

            for (i = 0; i <= st.crashlog_len && lines < 40; i++) {
                u8 c = i < st.crashlog_len ? st.crashlog[i] : 0;

                if (c >= 0x20 && c < 0x7f && k < sizeof sb - 1) {
                    sb[k++] = (char)c;
                } else {
                    if (k >= 5) {
                        sb[k] = 0;
                        put(out, "dcpx: dcpext%u crashlog: %s\n", n, sb);
                        lines++;
                    }
                    k = 0;
                }
            }
        }
        if (!ring && st.tm) { /* W3 native mode: every timing entry the DCP offered (valid, w, h, fps, the two words after) */
            u32 k, nt = dcpx_mode_count(st.tm, st.tm_len);

            for (k = 0; k < nt && k < 64; k++) {
                const u8 *te = dcpx_mode_entry(st.tm, st.tm_len, k);
                u32 tw[6];

                memcpy(tw, te, sizeof tw);
                put(out, "dcpx: dcpext%u timing[%u] v=%u %ux%u fps=%u.%03u raw=%x,%x,%x,%x,%x,%x\n", n, k, tw[0], tw[1], tw[2], tw[3] >> 16, ((tw[3] & 0xffffu) * 1000u) >> 16, tw[0], tw[1], tw[2],
                    tw[3], tw[4], tw[5]);
            }
        }
        put(out, "dcpx: dcpext%u xflip open=%u home=%u maps=%u unmaps=%u job_fail=%u swaps ok=%u fail=%u recov=%u busy=%u lat_max_us=%u lat_avg_us=%u win=%u\n", n, st.xf_open, st.xf_home, st.xf_maps,
            st.xf_unmaps, st.xf_job_fail, st.xf_ok, st.xf_fail, st.xf_recov, st.xf_busy, st.xf_lat_max_us, st.xf_lat_avg_us, st.slot_win == 3);
#ifdef OB_DCPX_LATCH
        dcpx_latch_line(n, &st, out);
#endif
        put(out, "dcpx: dcpext%u u5 vec=0x%x samples=%u hi_with_msg=%u lo_with_msg=%u hi_empty=%u served=%u\n", n, st.u5_vec, st.u5_samples, st.u5_hi_with_msg, st.u5_lo_with_msg,
            st.u5_hi_empty, g.sched.served[n]);
    }
    if (!ring)
        put(out, "dcpx: dpx_busy=%u dpev p2 raised=%u acked=%u p3 raised=%u acked=%u\n", g.dpx_busy, g.dpev_raised[0], g.dpev_acked[0], g.dpev_raised[1], g.dpev_acked[1]);
#ifdef TB_SVC_PWR
    if (!ring) {
        struct tbsvc_dpclk dc;

        if (tbsvc_dpclk_el2_snapshot(&dc))
            put(out, "dcpx: dpclk not initialised\n");
        else
            put(out, "dcpx: dpclk p2 %s job=%d rate=0x%x last=%d p3 %s job=%d rate=0x%x last=%d calls=%u pending=%u ok=%u err=%u denied=%u timeouts=%u busy=%u last_denied=0x%lx\n",
                dc.p[0].avail ? "avail" : "refused", dc.p[0].active ? 1 + (int)dc.p[0].job.stage : 0, dc.p[0].rate, dc.p[0].have_final ? dc.p[0].final : 0,
                dc.p[1].avail ? "avail" : "refused", dc.p[1].active ? 1 + (int)dc.p[1].job.stage : 0, dc.p[1].rate, dc.p[1].have_final ? dc.p[1].final : 0,
                dc.calls, dc.pending, dc.ok, dc.err, dc.denied, dc.timeouts, dc.busy, dc.last_denied_pa);
    }
#endif
    if (!ring)
        put(out, "dcpx: tick visits=%u idle=%u skipped_busy=%u sched_busy=%u visit_ns_max=%lu visit_ns_mean=%lu allow_refused=%u last=0x%lx flip_lock_hold_ns_max=%lu\n", g.sched.visits,
            g.sched.idle_visits, g.sched.skipped_busy, g.sched_busy, g.sched.ns_max, g.sched.timed ? g.sched.ns_sum / g.sched.timed : 0, g.refused, g.refused_pa, g.flip_hold_ns);
    return MON_OK;
}
#endif

#ifdef TB_SVC_PWR
/* `tbsvc [trace]`: a seqlocked copy of the TB_PWR state (no lock is taken, nothing is written), printed after the copy */
static int cmd_tbsvc(int argc, char **argv, struct dbg_mon_out *out)
{
    static struct tbsvc_pwr sn;
    static const char *const opn[TBPWR_NOPS] = {"query", "acio", "edge", "edge_status", "lstx", "settle", "release"};
    static struct tbp_port tab;
    bool trace = argc == 2 && is(argv[1], "trace"), table = argc == 2 && is(argv[1], "table"), rc = argc == 2 && is(argv[1], "rc");
    bool irq = argc == 2 && is(argv[1], "irq");

    if (argc > 2 || (argc == 2 && !trace && !table && !rc && !irq))
        return bad_args(out);
    if (irq) { /* EVENTS-PORTS A: the forwarded acio / acio-cpu / dart-acio rows and the HPM live path, a copy (no lock) */
        static struct tbsvc_irq_stats st;
        static struct tbsvc_hpm_live_stats hs;
        u32 en, hi, al, n = 0;

        tbsvc_irq_el2_stats(&st);
        put(out, "tbsvc: irq ok=%u refused=%u rows=%u live p2=%u p3=%u base p2=%u p3=%u gate on=%u off=%u unmask_refused=%u storms=%u storm_clears=%u\n", st.ok,
            st.refused, st.nrows, st.live[2], st.live[3], st.base[2], st.base[3], st.gate_on, st.gate_off, st.refused_unmask, st.storms, st.storm_clears);
        put(out, "tbsvc: irq rows with events or wanted (intid=aic:ev[w][S]):");
        for (u32 i = 0; i < st.nrows; i++)
            if (st.row[i].ev || st.row[i].want || st.row[i].stormed) {
                put(out, " %u=%u:%u%s%s", st.row[i].intid, st.row[i].vector, st.row[i].ev, st.row[i].want ? "w" : "", st.row[i].stormed ? "S" : "");
                n++;
            }
        put(out, "%s\n", n ? "" : " none");
        for (u32 p = 2; p <= 3; p++) {
            tbsvc_hpm_el2_stats(p, &hs, &en, &hi, &al);
            put(out, "tbsvc: hpm port%u path=%u en=%u pend=%u intid=%u aic=%u irq=%u spurious=%u sp_trips=%u late=%u lower=%u svc=%u queued=%u busy=%u bus_err=%u refused=%u foreign=%u/0x%x st=0x%x->0x%x ns_max en=%u dis=%u svc=%u\n",
                p, (en >> 2) & 1, en & 1, (en >> 1) & 1, hi, al, hs.irq, hs.spurious, hs.sp_trips, hs.late, hs.lower, hs.svc, hs.queued, hs.busy, hs.bus_err, hs.refused,
                hs.foreign_bank, hs.foreign_word, hs.st_before, hs.st_after, hs.ns_max[0], hs.ns_max[1], hs.ns_max[2]);
            put(out, "tbsvc: hpm port%u job_ns_max en=%u dis=%u svc=%u visits=%u visit_ns_max=%u wakes=%u reselects=%u\n", p, hs.job_ns_max[0], hs.job_ns_max[1], hs.job_ns_max[2],
                hs.visits, hs.work_ns_max, hs.wakes, hs.reselects);
            if (hs.err_n)
                put(out, "tbsvc: hpm port%u last spmi failure #%u: reg 0x%x phase %u code %u last select byte 0x%x polls %u after %u us\n", p, hs.err_n, hs.err & 0xff,
                    (hs.err >> 8) & 0xff, (hs.err >> 16) & 0xff, hs.err >> 24, hs.err_polls, hs.err_us);
        }
        return MON_OK;
    }
    if (rc) { /* E4: the MSI lines of each TB root turned into guest SPIs */
        static struct tbsvc_rc_irqs ri;

        for (u32 p = 2; p <= 3; p++) {
            if (tbsvc_rc_el2_irqs(p, &ri)) {
                put(out, "tbsvc: rc port%u: no TB_RC\n", p);
                continue;
            }
            put(out, "tbsvc: rc port%u irq armed=%u fwd=%lu late=%lu lines %u+%u spi %u+%u by spi:", p, ri.armed, (unsigned long)ri.fwd, (unsigned long)ri.late, ri.line0, ri.n,
                ri.spi0, ri.n);
            for (u32 k = 0; k < ri.n; k++)
                if (ri.by_spi[k])
                    put(out, " %u=%u", ri.spi0 + k, ri.by_spi[k]);
            put(out, "\n");
        }
        return MON_OK;
    }
    if (table) { /* built now, read-only: what init would find (a probe launches nothing, so init has not run) */
        for (u32 p = 2; p <= 3; p++) {
            if (tbsvc_pwr_el2_table(p, &tab)) {
                put(out, "tbsvc: table refused: init has run (the tables are in `tbsvc`)\n");
                return MON_OK;
            }
            put(out, "tbsvc: table port%u %s why=%s%s%s ndev=%u lstx=0x%lx\n", p, tab.why == TBP_OK ? "avail" : "refused", tbp_why_name(tab.why),
                tab.why_dev[0] ? " dev=" : "", tab.why_dev, tab.ndev, (unsigned long)tab.lstx_pa);
            for (u32 i = 0; i < tab.ndev; i++) {
                const struct tbp_dev *d = &tab.dev[i];

                put(out, "  dev%u %s id=%u ps=0x%lx v=0x%08x%s%s%s%s%s closure=%d\n", i, d->name, (unsigned)d->id, (unsigned long)d->ps,
                    (unsigned)d->init_v, (d->flags & TBP_F_NOPS) ? " virtual" : "", (d->flags & TBP_F_WASON) ? " was-on" : "",
                    (d->flags & TBP_F_PHY) ? " phy" : "", (d->flags & TBP_F_ACIO) ? " acio" : "", (d->flags & TBP_F_SHARED) ? " shared" : "",
                    tbp_in_acio_closure(&tab, i));
            }
        }
        return MON_OK;
    }
    if (tbsvc_pwr_el2_snapshot(&sn)) {
        put(out, "tbsvc: not initialised or busy\n");
        return MON_OK;
    }
    put(out, "tbsvc: calls=%u busy=%u ticks per us=%u max_ticks", sn.calls, sn.busy, sn.hw ? sn.hw->io.tpu : 0);
    for (u32 k = 0; k < TBPWR_NOPS; k++)
        put(out, " %s=%u", opn[k], sn.max_ticks[k]);
    put(out, "\n");
    if (trace) {
        u32 n = sn.ring_n < TBPWR_NTRACE ? sn.ring_n : TBPWR_NTRACE;

        for (u32 k = 0; k < n; k++) {
            const struct tbsvc_pwr_trace *t = &sn.ring[(sn.ring_n - n + k) % TBPWR_NTRACE];

            put(out, "t%u op=%s port=%u arg=%u st=%d ticks=%u writes=%u state=0x%x raw=0x%x,0x%x,0x%x t0=0x%lx\n", sn.ring_n - n + k,
                t->op < TBPWR_NOPS ? opn[t->op] : t->op == TBPWR_TRACE_PARK ? "park" : "?", t->port, t->arg, t->st, t->ticks, t->writes, t->state, t->raw[0], t->raw[1], t->raw[2],
                (unsigned long)t->t0);
        }
        return MON_OK;
    }
    for (u32 k = 0; k < sn.share.n && k < TBE_NSHARE; k++)
        put(out, "shared ps=0x%lx holders=%u el2_on=%u\n", (unsigned long)sn.share.s[k].ps, sn.share.s[k].nh, sn.share.s[k].el2_on);
    for (u32 p = 0; p < 2; p++) {
        const struct tbsvc_pwr_port *P = &sn.p[p];

        put(out, "port%u %s why=%s%s%s state=0x%08x acio=%d edge=%u/%u raw=0x%x,0x%x,0x%x edge_ticks=%u lstx=%u pin=0x%lx err=%u calls=%u\n",
            p + 2, P->avail ? "avail" : "refused", tbp_why_name(P->tab.why), P->tab.why_dev[0] ? " dev=" : "", P->tab.why_dev,
            tbsvc_pwr_state(&sn, p + 2), P->avail ? tbe_acio_state(&P->eng) : -1, P->edge_written, P->edge_done, P->edge_raw[0], P->edge_raw[1],
            P->edge_raw[2], P->edge_ticks, P->lstx, (unsigned long)P->tab.lstx_pa, P->last_err, P->calls);
        for (u32 i = 0; i < P->tab.ndev; i++) {
            const struct tbp_dev *d = &P->tab.dev[i];
            const struct tbe_dev *e = &P->eng.d[i];

            put(out, "  dev%u %s ps=0x%lx init=0x%08x%s%s%s%s req=%x sub=%u settled=%x last=0x%08x settle=%u max=%u writes=%u\n", i, d->name,
                (unsigned long)d->ps, d->init_v, (d->flags & TBP_F_NOPS) ? " virtual" : "", (d->flags & TBP_F_WASON) ? " was-on" : "",
                tbe_writable(&P->eng, i) ? " ours" : "", (d->flags & TBP_F_SHARED) ? (e->rel ? " shared released" : " shared") : "", e->req,
                e->sub, e->settled, e->last, e->settle_ticks, e->max_settle, e->writes);
        }
    }
    return MON_OK;
}
#endif

static int cmd_usbpt(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    static struct el2_usbpt_stat st;
    u64 base = m->env.mbox->usbpt_stat;
    bool regs = argc == 2 && is(argv[1], "regs"), dart = argc == 2 && is(argv[1], "dart");
    u32 n;

    if (argc > 2 || (argc == 2 && !regs && !dart))
        return bad_args(out);
    if (!base) {
        put(out, "usbpt: off\n");
        return MON_OK;
    }
    if (dbg_mem_read(base, &st, sizeof st))
        return fault(out);
    st.vcpus = m->env.mbox->el2_vcpu_count;
    if (dart) {
        n = (u32)dbg_usbpt_format_dart(&st, usbpt_rd32, NULL, out->buf + out->len, out->max - out->len);
    } else if (regs) {
        for (n = 0; n < USBPT_MAX_PORTS && !st.base[n]; n++)
            ;
        if (n == USBPT_MAX_PORTS) {
            put(out, "usbpt: no guest running\n");
            return MON_OK;
        }
        n = (u32)dbg_usbpt_format_regs(&st, usbpt_rd32, NULL, out->buf + out->len, out->max - out->len);
    } else {
        n = (u32)dbg_usbpt_format(&st, out->buf + out->len, out->max - out->len);
    }
    out->len += n;
    return MON_OK;
}

#ifdef WLAN_BOOT
/* `wlanpt poll [k]`: the diagnostics poll's latest values and table state, then chunk k of its text (wlan_boot.h, wlan_boot_poll) */
static int cmd_wlanpt_poll(u64 base, const struct wlan_boot_log *h, u64 k, struct dbg_mon_out *out)
{
    static char buf[1600];
    u32 off, n;

    put(out, "wlanpt poll: %u polls, %u skipped (lock busy), %u lines dropped; latest +%u ms after the hand-over; dead mask 0x%x\n", h->polls, h->poll_skips,
        h->poll_drops, h->poll_ms, h->pv_dead);
    put(out, "wlanpt poll: bt exec_stage %u ipc_status %u, ctl exec_stage %u, cfg 0xf80 0x%x 0x%x 0x%x, port+0x100 0x%08x, dart err 0x%08x 0x%08x 0x%08x, bt cmd/sts 0x%08x\n",
        h->pv[WLAN_BOOT_PV_BT_STAGE], h->pv[WLAN_BOOT_PV_BT_IPC], h->pv[WLAN_BOOT_PV_CTL_STAGE], h->pv[WLAN_BOOT_PV_F80_0], h->pv[WLAN_BOOT_PV_F80_1],
        h->pv[WLAN_BOOT_PV_F80_2], h->pv[WLAN_BOOT_PV_PORT100], h->pv[WLAN_BOOT_PV_DART100], h->pv[WLAN_BOOT_PV_DART170], h->pv[WLAN_BOOT_PV_DART174],
        h->pv[WLAN_BOOT_PV_BT_STS]);
    if (h->tbl_first_ms)
        put(out, "wlanpt poll: %u table pages, %u differ now, the first change at +%u ms\n", h->tbl_n, h->tbl_bad, h->tbl_first_ms - 1);
    else
        put(out, "wlanpt poll: %u table pages, %u differ now, no change seen\n", h->tbl_n, h->tbl_bad);
    if (h->trap_on == 2) {
        if (h->trap_n[0])
            put(out, "wlanpt poll: ZALIAS zero page: %u words written, first +0x%x = 0x%08x\n", h->trap_n[0], h->trap_off[0], h->trap_val[0]);
        else
            put(out, "wlanpt poll: ZALIAS zero page: untouched\n");
        if (h->trap_first_ms)
            put(out, "wlanpt poll: ZALIAS first write at +%u ms\n", h->trap_first_ms - 1);
    } else if (h->trap_on) {
        for (u32 c = 0; c < 2; c++) {
            if (h->trap_n[c])
                put(out, "wlanpt poll: TRAP scratch %u (%s): %u words differ, first at page offset 0x%x = 0x%08x\n", c, c ? "IOVA 1 GiB and above" : "IOVA below 1 GiB",
                    h->trap_n[c], h->trap_off[c], h->trap_val[c]);
            else
                put(out, "wlanpt poll: TRAP scratch %u (%s): untouched\n", c, c ? "IOVA 1 GiB and above" : "IOVA below 1 GiB");
        }
        if (h->trap_first_ms)
            put(out, "wlanpt poll: TRAP first hit at +%u ms\n", h->trap_first_ms - 1);
    }
    off = (u32)k * (sizeof buf - 1);
    if (k > 64 || off >= h->poll_len)
        return MON_OK;
    n = h->poll_len - off < sizeof buf - 1 ? h->poll_len - off : sizeof buf - 1;
    if (dbg_mem_read(base + sizeof *h + h->cap + off, buf, n))
        return fault(out);
    buf[n] = 0;
    put(out, "%s%s", buf, off + n < h->poll_len ? "\n(more: wlanpt poll <k+1>)\n" : "");
    return MON_OK;
}

/* `wlanpt [k]` (wlan_boot.h): the header of struct wlan_boot_log and chunk k of its text, copied from the EL2 image without a lock; `wlanpt poll [k]`: the
 * diagnostics poll instead */
static int cmd_wlanpt(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    static char buf[1600];
    struct wlan_boot_log h;
    u64 base = m->env.mbox->wlan_log, k = 0;
    u32 off, n;
    bool poll = argc >= 2 && is(argv[1], "poll");

    if (argc > 3 || (argc == 3 && !poll) || (argc == 2 && !poll && !num(argv[1], &k)) || (argc == 3 && !num(argv[2], &k)))
        return bad_args(out);
    if (!base) {
        put(out, "wlanpt: off\n");
        return MON_OK;
    }
    if (dbg_mem_read(base, &h, sizeof h))
        return fault(out);
    if (h.magic != WLAN_BOOT_LOG_MAGIC || h.len > h.cap || h.poll_len > h.poll_cap) {
        put(out, "wlanpt: no log (magic 0x%x)\n", h.magic);
        return MON_OK;
    }
    if (poll)
        return cmd_wlanpt_poll(base, &h, k, out);
    put(out, "wlanpt: state %u log %u bytes; ecam reads %u writes %u absent %u bar writes %u cmd writes %u msi writes %u bar home %u; real cmd/sts 0x%08x\n",
        h.state, h.len, h.vcfg_reads, h.vcfg_writes, h.vcfg_absent, h.vcfg_bar_writes, h.vcfg_cmd_writes, h.vcfg_msi_writes, h.bar_home, h.cmd_now);
    put(out, "wlanpt: command writes held %u, bt exec_stage at the latest ecam access %u; poll %u runs, %u table pages (wlanpt poll)\n", h.vcfg_held,
        h.stage_now, h.polls, h.tbl_n);
    put(out, "wlanpt: msi spi %u fwd %u foreign %u setspi %u spurious %u other-cause %u by-vector bt %u wifi %u path %s strikes %u trials %u\n", h.msi_spi, h.msi_fwd, h.msi_foreign,
        h.msi_setspi, h.msi_spurious, h.msi_other, h.msi_vfwd[0], h.msi_vfwd[1],
        (const char *const[]){"port-interrupt", "port-interrupt (waiting)", "vector trial", "port-interrupt (watch)", "vector", "?", "?", "?"}[h.msi_trial & 7],
        (h.msi_trial >> 8) & 0xff, h.msi_trial >> 16);
#if defined(WLAN_BOOT) && !defined(DBG_HOST)
    if (k == 0) {
        char d[320];

        if (wlan_boot_msi_diag(d, sizeof d) > 0)
            put(out, "%s", d);
    }
#endif
    off = (u32)k * (sizeof buf - 1);
    if (k > 64 || off >= h.len)
        return MON_OK;
    n = h.len - off < sizeof buf - 1 ? h.len - off : sizeof buf - 1;
    if (dbg_mem_read(base + sizeof h + off, buf, n))
        return fault(out);
    buf[n] = 0;
    put(out, "%s%s", buf, off + n < h.len ? "\n(more: wlanpt <k+1>)\n" : "");
    return MON_OK;
}
#endif

/* `fd` (fd_embed.h): one copy of the state record fd_embed_stage keeps in the main image; written once, before the debug core can ask. */
static int cmd_fd(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    struct fd_embed_state st;
    u64 base = m->env.mbox->fd_state;

    UNUSED(argv);
    if (argc != 1)
        return bad_args(out);
    if (!base) {
        put(out, "fd: no state yet\n");
        return MON_OK;
    }
    if (dbg_mem_read(base, &st, sizeof st))
        return fault(out);
    st.fd_tag[sizeof st.fd_tag - 1] = 0;
    put(out, "fd: source=%s rc=%s crc=0x%08x tag=%s\n", fd_source_name(st.src), fd_rc_name(st.rc), st.crc, st.fd_tag);
    put(out, "fd: base=0x%lx\n", (u64)OB_FD_BASE);
    return MON_OK;
}

#ifdef NATIVE_KIS
/* `native` (dbg_native.c): the state line after every form; publish and withdraw are volatile register and RAM writes, nothing persistent. */
static int cmd_native(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    struct native_status s;
    int rc;

    if (argc == 2 && is(argv[1], "publish")) {
        rc = native_publish_now();
        if (rc) {
            put(out, "native: publish failed rc=%d (%s)\n", rc, native_rc_name(rc));
            return MON_ERR;
        }
    } else if (argc == 2 && is(argv[1], "withdraw")) {
        native_status(&s);
        native_withdraw(NWHY_MONITOR);
        if (s.st == NATIVE_OFF || s.st == NATIVE_WITHDRAWN)
            put(out, "native: nothing to withdraw (%s)\n", native_state_name(s.st));
        else
            put(out, "native: tadfu withdrawn (%s)\n", native_why_name(NWHY_MONITOR));
    } else if (argc != 1) {
        return bad_args(out);
    }
    native_status(&s);
    put(out, "native: state=%s latched=%u iova=0x%lx phys=0x%lx len=0x%lx publishes=%u fails=%u rc=%d hdr400=0x%x hdr800=0x%x tcr=0x%x ttbr=0x%x con_drop=%u\n", native_state_name(s.st), s.latched,
        (u64)NATIVE_TADFU_IOVA, s.phys, s.len, s.publishes, s.fails, s.rc, s.hdr400, s.hdr800, s.tcr, s.ttbr, m->env.mbox->con_drop);
    return MON_OK;
}
#endif

#ifdef HWPROBE
/* `hwprobe` (dbg_hwprobe.c): no argument and no address; reads only, one guarded access of exactly the row's width per word, no write call of
 * any kind. Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a native
 * Windows driver. */
static int hwprobe_rd(void *ctx, u64 addr, u32 width, u64 *val, u64 *esr)
{
    UNUSED(ctx);
    if (dbg_mmio_read(addr, width, val)) {
        *esr = dbg_guard_last_esr();
        return 1;
    }
    /* the SError flag is sticky: a read that completed can still have raised one */
    return dbg_serror_pending() ? 2 : 0;
}

/* `hwprobe agxmem`'s EL2-readability gate (dbg_hwprobe.c, T-MEM): every 4 KiB page of the span must translate at
 * EL2 before any load of it, the same mmu_el2_readable check rtkit.c refuses an unreadable buffer with; a page
 * the gate denies is never loaded (the walk prints `... not EL2-readable ... skipped` and touches nothing). */
static int agxmem_readable(void *ctx, u64 base, u64 size)
{
    UNUSED(ctx);
    for (u64 a = base; a < base + size; a += 0x1000)
        if (!mmu_el2_readable(a))
            return 0;
    return 1;
}

#if defined(AGX_LOG_IN_INFO)
/* `info`'s H2-INIT6 info-at-stop append: the validated `hwprobe agxlog` answer, read-only through the same
 * rd/gate pair the command uses; the append is why a failure capture (info-at-stop.txt) sees the KMD log. */
static void info_append_agxlog(struct dbg_mon_out *out)
{
    static const struct agxlog_io io = {NULL, agxmem_readable, hwprobe_rd};

    out->len += (u32)dbg_hwprobe_format_agxlog(adt, &io, out->buf + out->len, out->max - out->len);
}
#endif

/* the PTD table's words, kept off the debug core's small stack (plan task BU2-2) */
static u64 hwprobe_ptd_words[HWPROBE_PTD_WORDS];
/* and the tsens table's (plan task BU3-2) */
static u64 hwprobe_tsens_words[HWPROBE_TSENS_WORDS];

/* the coherent-read side of `hwprobe pmp` (dbg_pmp_m5a.c): a guarded dbg_mem_read of exactly len, no retry; the
 * SError flag is sticky, so a read that completed can still report 2 */
static int hwprobe_pmp_coh(void *ctx, u64 pa, void *dst, u32 len)
{
    UNUSED(ctx);
    if (dbg_mem_read(pa, dst, len))
        return 1;
    return dbg_serror_pending() ? 2 : 0;
}

/* `hwprobe tsens site <cluster> <sub> <idx>`: ONE guarded 32-bit read of one temperature site (cluster 0..2 = MACC0, MACC1, PACC; sub 0..2; idx
 * 0..11), for the 54 sites no hardware run has read: if the bus hangs, the last command line sent names the site. Said on the console before the
 * load. Read only. */
static int hwprobe_tsens_site(int argc, char **argv, struct dbg_mon_out *out)
{
    u64 c, sub, idx, pa = 0, v = 0, esr = 0;
    int rc;

    if (argc != 6 || !num(argv[3], &c) || !num(argv[4], &sub) || !num(argv[5], &idx) || c > 0xff || sub > 0xff || idx > 0xff ||
        !tsens_sample_pa((u32)c, (u32)sub, (u32)idx, &pa))
        return bad_args(out);
    if (dbg_serror_pending()) {
        put(out, "hwprobe: serror pending before the read, nothing read\n");
        return MON_OK;
    }
    dbg_trace("hwprobe tsens site c%u sub%u idx%u pa 0x%lx: reading", (u32)c, (u32)sub, (u32)idx, pa);
    rc = hwprobe_rd(NULL, pa, 4, &v, &esr);
    if (rc)
        put(out, "hwprobe tsens site c%u sub%u idx%u pa=0x%lx %s esr=0x%lx\n", (u32)c, (u32)sub, (u32)idx, pa, rc == 2 ? "serror" : "fault", esr);
    else
        put(out, "hwprobe tsens site c%u sub%u idx%u pa=0x%lx val=0x%08x proven=%u\n", (u32)c, (u32)sub, (u32)idx, pa, (u32)v,
            (u32)tsens_site_proven((u32)c, (u32)sub, (u32)idx));
    return MON_OK;
}

/* the scratch of `hwprobe gpu crash`, kept off the debug core's small stack */
static u8 hwprobe_gpu_scratch[GPU_CRASH_MAX];

/* `hwprobe gpu [crash <pa> [bytes]] [ring <hdr_pa> <data_pa> <slots> [n]] [rec <e730_pa>]`: argv[2..] */
static int hwprobe_gpu(int argc, char **argv, struct dbg_mon_out *out)
{
    static const struct agxlog_io io = {NULL, agxmem_readable, hwprobe_rd};
    struct gpu_args a = {0};
    u64 v, v2, v3, v4;
    int i = 2;

    while (i < argc) {
        if (is(argv[i], "crash") && i + 1 < argc && !a.crash_pa && num(argv[i + 1], &v) && v) {
            a.crash_pa = v;
            i += 2;
            if (i < argc && num(argv[i], &v2)) {
                a.crash_bytes = (u32)(v2 > GPU_CRASH_MAX ? GPU_CRASH_MAX : v2);
                i++;
            }
        } else if (is(argv[i], "ring") && i + 3 < argc && !a.ring_hdr && num(argv[i + 1], &v) && num(argv[i + 2], &v2) && num(argv[i + 3], &v3) && v && v2 &&
                   v3 && v3 <= GPU_RING_MAX_SLOTS) {
            a.ring_hdr = v;
            a.ring_data = v2;
            a.slots = (u32)v3;
            i += 4;
            if (i < argc && num(argv[i], &v4)) {
                a.n = (u32)(v4 > 32 ? 32 : v4);
                i++;
            }
        } else if (is(argv[i], "rec") && i + 1 < argc && !a.rec_pa && num(argv[i + 1], &v) && v) {
            a.rec_pa = v;
            i += 2;
        } else {
            return bad_args(out);
        }
    }
    if (dbg_serror_pending()) {
        put(out, "hwprobe: serror pending before the walk, nothing read\n");
        return MON_OK;
    }
    out->len += (u32)dbg_hwprobe_format_gpu(&a, &io, hwprobe_gpu_scratch, sizeof hwprobe_gpu_scratch, out->buf + out->len, out->max - out->len);
    return MON_OK;
}

static int cmd_hwprobe(int argc, char **argv, struct dbg_mon_out *out)
{
    bool pmp = false, ptd = false, tsens = false, agxmem = false, agxstat = false, agxlog = false;

    if (argc >= 3 && is(argv[1], "tsens") && is(argv[2], "site"))
        return hwprobe_tsens_site(argc, argv, out);
    if (argc >= 2 && is(argv[1], "gpu"))
        return hwprobe_gpu(argc, argv, out);
    if (argc == 2 && is(argv[1], "pmp"))
        pmp = true;
    else if (argc == 2 && is(argv[1], "ptd"))
        ptd = true;
    else if (argc == 2 && is(argv[1], "tsens"))
        tsens = true;
    else if (argc == 2 && is(argv[1], "agxmem"))
        agxmem = true;
    else if (argc == 2 && is(argv[1], "agxstat"))
        agxstat = true;
    else if (argc == 2 && is(argv[1], "agxlog"))
        agxlog = true;
    else if (argc != 1)
        return bad_args(out);
    if (dbg_serror_pending()) {
        put(out, "hwprobe: serror pending before the walk, nothing read\n");
        return MON_OK;
    }
    if (pmp)
        out->len += (u32)dbg_pmp_m5a_format(hwprobe_rd, hwprobe_pmp_coh, NULL, out->buf + out->len, out->max - out->len);
    else if (ptd)
        out->len += (u32)dbg_hwprobe_format_ptd(hwprobe_rd, NULL, hwprobe_ptd_words, HWPROBE_PTD_WORDS, out->buf + out->len, out->max - out->len);
    else if (tsens)
        out->len += (u32)dbg_hwprobe_format_tsens(hwprobe_rd, NULL, hwprobe_tsens_words, HWPROBE_TSENS_WORDS, out->buf + out->len, out->max - out->len);
    else if (agxmem) {
        static const struct agxmem_io io = {NULL, agxmem_readable, hwprobe_rd};

        out->len += (u32)dbg_hwprobe_format_agxmem(adt, &io, out->buf + out->len, out->max - out->len);
    } else if (agxstat)
        out->len += (u32)dbg_hwprobe_format_agxstat(hwprobe_rd, NULL, out->buf + out->len, out->max - out->len);
    else if (agxlog) {
        static const struct agxlog_io io = {NULL, agxmem_readable, hwprobe_rd};

        out->len += (u32)dbg_hwprobe_format_agxlog(adt, &io, out->buf + out->len, out->max - out->len);
    } else
        out->len += (u32)dbg_hwprobe_format(hwprobe_rows, hwprobe_nrows, hwprobe_rd, NULL, out->buf + out->len, out->max - out->len);
    return MON_OK;
}
#endif

#if defined(PMP_M5B) && !defined(RELEASE)
/* `pmp-m5b` (dbg_pmp_m5b.c pure policy + this binding): the one-attempt hold-state start of the iBoot-preloaded T6050
 * PMP (plan 2026-11-15-pmp-m5b.md stage M5B). The
 * debug core validates the M5A layout (refuse a changed or malformed one), stores at most the two bootargs tags
 * DIDB/DIVD when different and takes the latch; the DART adoption, rtkit_boot_bounded (10 s, the sole RUN writer)
 * and the witnesses run on the MAIN CORE through the debug mailbox (DBG_CMD_PMP_M5B_START, src/soc/t6050/pmp_m5b_main.c),
 * because the debug core may reference no ASC/RTKit/DART/IOVA code (check_boundary.sh). No mailbox write of our own
 * (the enable bits are already set), no asc_cpu_stop, no retry, no chainload; a timeout leaves a factual partial
 * result. One attempt per image: the latch below is taken before the first store. */
/* the outer wait for the main core: the 10 s handshake bound plus the 2 s witness sampling, with slack */
#define PMP_M5B_REPLY_TIMEOUT_MS 15000u

static bool take_timeout(int *argc, char **argv, u32 *ms); /* the -t parser, defined below */

static struct pmp_m5b_attempt pmp_m5b_attempt;

static const char *const pmp_m5b_layout_refuse[] = {"", "span off changed", "span size changed", "image head changed"};
static const char *const pmp_m5b_span_refuse[] = {"", "truncated tag", "payload past the span", "non-printable key",
                                                  "DIDB/DIVD missing or duplicated", "patch payload size",
                                                  "tag layout mismatch"};

/* a precheck coherent read: one guarded dbg_mem_read of exactly len, no retry; a fault or the sticky SError flag
 * refuses the whole command with the phase named */
static bool pmp_m5b_coh(u64 pa, void *dst, u32 len, struct dbg_mon_out *out, const char *phase)
{
    if (dbg_mem_read(pa, dst, len)) {
        put(out, "pmp-m5b: precheck %s fault esr=0x%lx\n", phase, (unsigned long)dbg_guard_last_esr());
        return false;
    }
    if (dbg_serror_pending()) {
        put(out, "pmp-m5b: precheck %s serror\n", phase);
        return false;
    }
    return true;
}

static bool pmp_m5b_rd32(u64 pa, u32 *val, struct dbg_mon_out *out, const char *phase)
{
    u64 v = 0;

    if (dbg_mmio_read(pa, 4, &v)) {
        put(out, "pmp-m5b: precheck %s fault esr=0x%lx\n", phase, (unsigned long)dbg_guard_last_esr());
        return false;
    }
    if (dbg_serror_pending()) {
        put(out, "pmp-m5b: precheck %s serror\n", phase);
        return false;
    }
    *val = (u32)v;
    return true;
}

/* `pmp-sram snap|diff|dump` (PMP start images): the read-only view of what the started PMP changed in its 1 MiB
 * SRAM. snap stores the CRC32 of every 4 KiB page; diff lists the pages whose CRC differs now and rewinds the dump
 * cursor; each dump prints up to three changed pages, from the cursor on (`page 0x.. ` then hex with zero runs
 * as `z<count>.`), and says whether more remain. Guarded reads only, no write, no main core. */
#define PMP_SRAM_PAGE 0x1000u
#define PMP_SRAM_PAGES (DBG_PMP_M5A_SRAM_SIZE / PMP_SRAM_PAGE)
static u32 pmp_sram_crc[PMP_SRAM_PAGES];
static u8 pmp_sram_changed[PMP_SRAM_PAGES];
static u8 pmp_sram_have; /* 1 snap taken, 2 diff taken */
static u32 pmp_sram_cursor;

static int cmd_pmp_sram(int argc, char **argv, struct dbg_mon_out *out)
{
    static u8 page[PMP_SRAM_PAGE];
    bool snap = argc == 2 && is(argv[1], "snap"), diff = argc == 2 && is(argv[1], "diff");
    bool dump = argc == 2 && is(argv[1], "dump");
    u32 left = 3; /* pages per dump reply: 60 KB of text outlasted the host's 20 s reply limit (run pmp-sram-base) */

    if (argc == 2 && is(argv[1], "all")) { /* every page counts as changed: the dump then yields the whole image */
        for (u32 i = 0; i < PMP_SRAM_PAGES; i++)
            pmp_sram_changed[i] = 1;
        pmp_sram_have = 2;
        pmp_sram_cursor = 0;
        put(out, "pmp-sram: all %u pages selected\n", (u32)PMP_SRAM_PAGES);
        return MON_OK;
    }
    if (!snap && !diff && !dump)
        return bad_args(out);
    if ((diff && !pmp_sram_have) || (dump && pmp_sram_have != 2)) {
        put(out, "pmp-sram: %s first\n", diff ? "snap" : "diff");
        return MON_OK;
    }
    if (snap || diff) {
        u32 n = 0;

        for (u32 i = 0; i < PMP_SRAM_PAGES; i++) {
            u32 crc;

            if (dbg_mem_read(DBG_PMP_M5A_SRAM_PA + (u64)i * PMP_SRAM_PAGE, page, sizeof page) || dbg_serror_pending()) {
                put(out, "pmp-sram: read fault at page 0x%02x\n", i);
                return MON_OK;
            }
            crc = dbg_crc32(0, page, sizeof page);
            if (snap) {
                pmp_sram_crc[i] = crc;
            } else {
                pmp_sram_changed[i] = crc != pmp_sram_crc[i];
                n += pmp_sram_changed[i];
            }
        }
        if (snap) {
            pmp_sram_have = 1;
            put(out, "pmp-sram: snap of %u pages\n", (u32)PMP_SRAM_PAGES);
            return MON_OK;
        }
        pmp_sram_have = 2;
        pmp_sram_cursor = 0;
        put(out, "pmp-sram: %u changed pages:", n);
        for (u32 i = 0; i < PMP_SRAM_PAGES; i++)
            if (pmp_sram_changed[i])
                put(out, " %02x", i);
        put(out, "\n");
        return MON_OK;
    }
    while (pmp_sram_cursor < PMP_SRAM_PAGES) {
        u32 i = pmp_sram_cursor, zeros = 0;

        if (!pmp_sram_changed[i]) {
            pmp_sram_cursor++;
            continue;
        }
        if (out->max - out->len < 2 * PMP_SRAM_PAGE + 64 || !left--)
            break; /* the worst case of one page does not fit any more, or the reply is long enough */
        if (dbg_mem_read(DBG_PMP_M5A_SRAM_PA + (u64)i * PMP_SRAM_PAGE, page, sizeof page) || dbg_serror_pending()) {
            put(out, "pmp-sram: read fault at page 0x%02x\n", i);
            return MON_OK;
        }
        put(out, "page 0x%02x ", i);
        for (u32 k = 0; k < PMP_SRAM_PAGE; k++) {
            if (!page[k]) {
                zeros++;
                continue;
            }
            if (zeros == 1)
                put(out, "00");
            else if (zeros)
                put(out, "z%u.", zeros);
            zeros = 0;
            put(out, "%02x", page[k]);
        }
        if (zeros)
            put(out, "z%u.", zeros);
        put(out, "\n");
        pmp_sram_cursor++;
    }
    while (pmp_sram_cursor < PMP_SRAM_PAGES && !pmp_sram_changed[pmp_sram_cursor])
        pmp_sram_cursor++;
    put(out, "pmp-sram: more=%u\n", (u32)(pmp_sram_cursor < PMP_SRAM_PAGES));
    return MON_OK;
}

static int cmd_pmp_m5b(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out, u64 now)
{
    u32 timeout_ms = PMP_M5B_REPLY_TIMEOUT_MS;
    int args = argc - 1; /* the words after the command name */
    u8 head[DBG_PMP_M5B_HEAD_BYTES];
    u8 chunk[1024];
    u8 span[DBG_PMP_M5B_SPAN_SIZE];
    u8 words[8];
    u8 le[4];
    struct pmp_m5b_plan plan;
    u32 crc = 0, span_off, span_size, tcr, ttbr, protect, streams;
    int rc;

    if (!take_timeout(&args, argv + 1, &timeout_ms) || args != 0)
        return bad_args(out);
    if (pmp_m5b_attempt.attempted) {
        put(out, "pmp-m5b: already attempted, nothing done\n");
        return MON_OK;
    }
    if (dbg_serror_pending()) {
        put(out, "pmp-m5b: serror pending, refused\n");
        return MON_OK;
    }

    /* 1. the image precheck: head, whole-image CRC32 in bounded chunks, the span words */
    if (!pmp_m5b_coh(DBG_PMP_M5A_SRAM_PA, head, sizeof head, out, "head"))
        return MON_OK;
    for (u32 off = 0; off < DBG_PMP_M5A_SRAM_SIZE; off += sizeof chunk) {
        u32 n = DBG_PMP_M5A_SRAM_SIZE - off;

        if (n > sizeof chunk)
            n = sizeof chunk;
        if (!pmp_m5b_coh(DBG_PMP_M5A_SRAM_PA + off, chunk, n, out, "crc32"))
            return MON_OK;
        crc = dbg_crc32(crc, chunk, n);
    }
    if (!pmp_m5b_coh(DBG_PMP_M5A_SPAN_OFF_PA, words, sizeof words, out, "span"))
        return MON_OK;
    span_off = (u32)words[0] | (u32)words[1] << 8 | (u32)words[2] << 16 | (u32)words[3] << 24;
    span_size = (u32)words[4] | (u32)words[5] << 8 | (u32)words[6] << 16 | (u32)words[7] << 24;
    /* the diagnosis ahead of any refusal: the observed layout next to the M5A-validated constants it must equal;
     * the whole-image CRC is printed as a per-boot diagnostic only (the KC boot changed it with just GKTS/ECAP),
     * never a requirement; a refuse line below then names which component changed, no write either way */
    put(out, "pmp-m5b: layout observed span off=0x%08x size=0x%08x crc=0x%08x (diagnostic) head=%02x%02x%02x%02x\n",
        span_off, span_size, crc, head[0], head[1], head[2], head[3]);
    put(out, "pmp-m5b: layout expect span off=0x%08x size=0x%08x head=%02x%02x%02x%02x\n", (u32)DBG_PMP_M5B_SPAN_OFF,
        (u32)DBG_PMP_M5B_SPAN_SIZE, (u32)DBG_PMP_M5B_HEAD0, (u32)DBG_PMP_M5B_HEAD1, (u32)DBG_PMP_M5B_HEAD2,
        (u32)DBG_PMP_M5B_HEAD3);
    rc = pmp_m5b_layout_check(span_off, span_size, head, sizeof head);
    if (rc) {
        put(out, "pmp-m5b: refuse layout: %s\n", pmp_m5b_layout_refuse[rc]);
        return MON_OK;
    }

    /* 2. the span and the write set: at most the two stores, everything else untouched */
    if (!pmp_m5b_coh(DBG_PMP_M5A_SRAM_PA + span_off, span, span_size, out, "span"))
        return MON_OK;
    rc = pmp_m5b_span_parse(span, span_size, &plan);
    if (rc) {
        if (plan.bad_tag != ~0u)
            put(out, "pmp-m5b: refuse span: %s (tag %u)\n", pmp_m5b_span_refuse[rc], plan.bad_tag);
        else
            put(out, "pmp-m5b: refuse span: %s\n", pmp_m5b_span_refuse[rc]);
        /* every span refusal shows what was read next to what the M5A table wants, before any write */
        out->len += (u32)pmp_m5b_tag_diag_format("pmp-m5b", plan.bad_tag, plan.bad_off, span, span_size,
                                                 out->buf + out->len, out->max - out->len);
        return MON_OK;
    }
    out->len += (u32)pmp_m5b_plan_format(&plan, out->buf + out->len, out->max - out->len);

    /* 3. the dart-pmp0 adoption precheck: all four words must equal the M5A-observed values exactly */
    if (!pmp_m5b_rd32(DBG_PMP_M5A_DART_TCR_PA, &tcr, out, "dart") ||
        !pmp_m5b_rd32(DBG_PMP_M5A_DART_TTBR_PA, &ttbr, out, "dart") ||
        !pmp_m5b_rd32(DBG_PMP_M5A_DART_PROTECT_PA, &protect, out, "dart") ||
        !pmp_m5b_rd32(DBG_PMP_M5A_DART_ENABLE_STREAMS_PA, &streams, out, "dart"))
        return MON_OK;
    if (!pmp_m5b_dart_matches(tcr, ttbr, protect, streams)) {
        put(out, "pmp-m5b: refuse dart: not in the M5A state (tcr=0x%08x ttbr=0x%08x protect=0x%08x streams=0x%08x)\n",
            tcr, ttbr, protect, streams);
        put(out, "pmp-m5b: expect dart: tcr=0x%08x ttbr=0x%08x protect=0x%08x streams=0x%08x\n",
            (u32)DBG_PMP_M5B_DART_TCR, (u32)DBG_PMP_M5B_DART_TTBR, (u32)DBG_PMP_M5B_DART_PROTECT,
            (u32)DBG_PMP_M5B_DART_STREAMS);
        return MON_OK;
    }

    /* 4. commit: the latch is taken before the first store; a store fault leaves a partial result */
    pmp_m5b_attempt.attempted = 1;
    if (plan.didb_store) {
        le[0] = (u8)DBG_PMP_M5B_DIDB_VALUE;
        le[1] = (u8)(DBG_PMP_M5B_DIDB_VALUE >> 8);
        le[2] = (u8)(DBG_PMP_M5B_DIDB_VALUE >> 16);
        le[3] = (u8)(DBG_PMP_M5B_DIDB_VALUE >> 24);
        if (dbg_mem_write(DBG_PMP_M5A_SRAM_PA + span_off + plan.didb_off, le, sizeof le)) {
            put(out, "pmp-m5b: store DIDB fault (partial, no RUN)\n");
            return MON_OK;
        }
    }
    if (plan.divd_store) {
        le[0] = (u8)DBG_PMP_M5B_DIVD_VALUE;
        le[1] = (u8)(DBG_PMP_M5B_DIVD_VALUE >> 8);
        le[2] = (u8)(DBG_PMP_M5B_DIVD_VALUE >> 16);
        le[3] = (u8)(DBG_PMP_M5B_DIVD_VALUE >> 24);
        if (dbg_mem_write(DBG_PMP_M5A_SRAM_PA + span_off + plan.divd_off, le, sizeof le)) {
            put(out, "pmp-m5b: store DIVD fault (partial, no RUN)\n");
            return MON_OK;
        }
    }
    if (!pmp_m5b_coh(DBG_PMP_M5A_SRAM_PA + span_off + plan.didb_off, words, 4, out, "readback") ||
        !pmp_m5b_coh(DBG_PMP_M5A_SRAM_PA + span_off + plan.divd_off, words + 4, 4, out, "readback"))
        return MON_OK;
    put(out, "pmp-m5b: patch readback DIDB=0x%08x DIVD=0x%08x\n",
        (u32)words[0] | (u32)words[1] << 8 | (u32)words[2] << 16 | (u32)words[3] << 24,
        (u32)words[4] | (u32)words[5] << 8 | (u32)words[6] << 16 | (u32)words[7] << 24);

    /* 5. the main core adopts dart-pmp0 (no register writes), runs rtkit_boot_bounded as the sole RUN writer and
     * reads the witnesses; the reply text lands through the mailbox poll */
    {
        int rc = dbg_mbox_post(&m->mb, m->env.mbox, DBG_CMD_PMP_M5B_START, NULL, NULL, now,
                               (u64)timeout_ms * dbg_ticks_per_ms());

        if (rc == -16) {
            put(out, "pmp-m5b: main core busy (partial: patch stored, no RUN)\n");
            return MON_OK;
        }
        if (rc < 0) {
            put(out, "pmp-m5b: main core not serving (stage %s) (partial: patch stored, no RUN)\n",
                m->env.mbox ? dbg_stage_name(m->env.mbox->main_stage) : "none");
            return MON_OK;
        }
        return MON_PENDING;
    }
}
#endif

#if defined(PMP_M5C) && !defined(RELEASE)
/* `pmp-m5c` (dbg_pmp_m5c.c pure policy + this binding): the one-attempt ApplePMPv2 hold-state run (plan
 * 2026-11-15-pmp-m5c1.md). The
 * debug core validates the M5A layout (refuse a changed or malformed one), stores at most the six macOS-parity
 * bootargs tags when different and takes the latch; the M5B preparation, the sole RUN, the endpoint-0x20 pump and
 * the witnesses run on the MAIN CORE through the debug mailbox (DBG_CMD_PMP_M5C_START, src/soc/t6050/pmp_m5c.c), because the
 * debug core may reference no ASC/RTKit/DART/IOVA code (check_boundary.sh). No v1 protocol, no 0x46 host registry
 * set, no CLPC vote, no mailbox write of our own, no asc_cpu_stop, no retry, no chainload; a timeout leaves a
 * factual partial result. One attempt per image: the latch below is taken before the first store. */
/* the outer wait for the main core: the 10 s handshake bound plus the 2 s witness sampling, with slack */
#define PMP_M5C_REPLY_TIMEOUT_MS 15000u

static bool take_timeout(int *argc, char **argv, u32 *ms); /* the -t parser, defined below */

static struct pmp_m5c_attempt pmp_m5c_attempt;

static const char *const pmp_m5c_layout_refuse[] = {"", "span off changed", "span size changed", "image head changed"};
static const char *const pmp_m5c_span_refuse[] = {"", "truncated tag", "payload past the span", "non-printable key",
                                                  "DIDB/DIVD missing or duplicated", "patch payload size",
                                                  "tag layout mismatch"};

/* a precheck coherent read: one guarded dbg_mem_read of exactly len, no retry; a fault or the sticky SError flag
 * refuses the whole command with the phase named */
static bool pmp_m5c_coh(u64 pa, void *dst, u32 len, struct dbg_mon_out *out, const char *phase)
{
    if (dbg_mem_read(pa, dst, len)) {
        put(out, "pmp-m5c: precheck %s fault esr=0x%lx\n", phase, (unsigned long)dbg_guard_last_esr());
        return false;
    }
    if (dbg_serror_pending()) {
        put(out, "pmp-m5c: precheck %s serror\n", phase);
        return false;
    }
    return true;
}

static bool pmp_m5c_rd32(u64 pa, u32 *val, struct dbg_mon_out *out, const char *phase)
{
    u64 v = 0;

    if (dbg_mmio_read(pa, 4, &v)) {
        put(out, "pmp-m5c: precheck %s fault esr=0x%lx\n", phase, (unsigned long)dbg_guard_last_esr());
        return false;
    }
    if (dbg_serror_pending()) {
        put(out, "pmp-m5c: precheck %s serror\n", phase);
        return false;
    }
    *val = (u32)v;
    return true;
}

static int cmd_pmp_m5c(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out, u64 now)
{
    u32 timeout_ms = PMP_M5C_REPLY_TIMEOUT_MS;
    int args = argc - 1; /* the words after the command name */
    u8 head[DBG_PMP_M5B_HEAD_BYTES];
    u8 chunk[1024];
    u8 span[DBG_PMP_M5B_SPAN_SIZE];
    u8 words[8];
    u8 rb[4 * DBG_PMP_M5C_NTAGS];
    u8 le[4];
    struct pmp_m5c_plan plan;
    u32 crc = 0, span_off, span_size, tcr, ttbr, protect, streams;
    int rc;

    if (!take_timeout(&args, argv + 1, &timeout_ms) || args != 0)
        return bad_args(out);
    if (pmp_m5c_attempt.attempted) {
        put(out, "pmp-m5c: already attempted, nothing done\n");
        return MON_OK;
    }
    if (dbg_serror_pending()) {
        put(out, "pmp-m5c: serror pending, refused\n");
        return MON_OK;
    }

    /* 1. the image precheck: head, whole-image CRC32 in bounded chunks, the span words */
    if (!pmp_m5c_coh(DBG_PMP_M5A_SRAM_PA, head, sizeof head, out, "head"))
        return MON_OK;
    for (u32 off = 0; off < DBG_PMP_M5A_SRAM_SIZE; off += sizeof chunk) {
        u32 n = DBG_PMP_M5A_SRAM_SIZE - off;

        if (n > sizeof chunk)
            n = sizeof chunk;
        if (!pmp_m5c_coh(DBG_PMP_M5A_SRAM_PA + off, chunk, n, out, "crc32"))
            return MON_OK;
        crc = dbg_crc32(crc, chunk, n);
    }
    if (!pmp_m5c_coh(DBG_PMP_M5A_SPAN_OFF_PA, words, sizeof words, out, "span"))
        return MON_OK;
    span_off = (u32)words[0] | (u32)words[1] << 8 | (u32)words[2] << 16 | (u32)words[3] << 24;
    span_size = (u32)words[4] | (u32)words[5] << 8 | (u32)words[6] << 16 | (u32)words[7] << 24;
    /* the same diagnosis as M5B: the observed layout next to the constants, the CRC a per-boot diagnostic only */
    put(out, "pmp-m5c: layout observed span off=0x%08x size=0x%08x crc=0x%08x (diagnostic) head=%02x%02x%02x%02x\n",
        span_off, span_size, crc, head[0], head[1], head[2], head[3]);
    put(out, "pmp-m5c: layout expect span off=0x%08x size=0x%08x head=%02x%02x%02x%02x\n", (u32)DBG_PMP_M5B_SPAN_OFF,
        (u32)DBG_PMP_M5B_SPAN_SIZE, (u32)DBG_PMP_M5B_HEAD0, (u32)DBG_PMP_M5B_HEAD1, (u32)DBG_PMP_M5B_HEAD2,
        (u32)DBG_PMP_M5B_HEAD3);
    rc = pmp_m5b_layout_check(span_off, span_size, head, sizeof head);
    if (rc) {
        put(out, "pmp-m5c: refuse layout: %s\n", pmp_m5c_layout_refuse[rc]);
        return MON_OK;
    }

    /* 2. the span and the write set: at most the two stores, everything else untouched */
    if (!pmp_m5c_coh(DBG_PMP_M5A_SRAM_PA + span_off, span, span_size, out, "span"))
        return MON_OK;
    rc = pmp_m5c_span_parse(span, span_size, &plan);
    if (rc) {
        if (plan.bad_tag != ~0u)
            put(out, "pmp-m5c: refuse span: %s (tag %u)\n", pmp_m5c_span_refuse[rc], plan.bad_tag);
        else
            put(out, "pmp-m5c: refuse span: %s\n", pmp_m5c_span_refuse[rc]);
        /* every span refusal shows what was read next to what the M5A table wants, before any write */
        out->len += (u32)pmp_m5b_tag_diag_format("pmp-m5c", plan.bad_tag, plan.bad_off, span, span_size,
                                                 out->buf + out->len, out->max - out->len);
        return MON_OK;
    }
    out->len += (u32)pmp_m5c_plan_format(&plan, out->buf + out->len, out->max - out->len);

    /* 3. the dart-pmp0 adoption precheck: all four words must equal the M5A-observed values exactly */
    if (!pmp_m5c_rd32(DBG_PMP_M5A_DART_TCR_PA, &tcr, out, "dart") ||
        !pmp_m5c_rd32(DBG_PMP_M5A_DART_TTBR_PA, &ttbr, out, "dart") ||
        !pmp_m5c_rd32(DBG_PMP_M5A_DART_PROTECT_PA, &protect, out, "dart") ||
        !pmp_m5c_rd32(DBG_PMP_M5A_DART_ENABLE_STREAMS_PA, &streams, out, "dart"))
        return MON_OK;
    if (!pmp_m5b_dart_matches(tcr, ttbr, protect, streams)) {
        put(out, "pmp-m5c: refuse dart: not in the M5A state (tcr=0x%08x ttbr=0x%08x protect=0x%08x streams=0x%08x)\n",
            tcr, ttbr, protect, streams);
        put(out, "pmp-m5c: expect dart: tcr=0x%08x ttbr=0x%08x protect=0x%08x streams=0x%08x\n",
            (u32)DBG_PMP_M5B_DART_TCR, (u32)DBG_PMP_M5B_DART_TTBR, (u32)DBG_PMP_M5B_DART_PROTECT,
            (u32)DBG_PMP_M5B_DART_STREAMS);
        return MON_OK;
    }

    /* 4. commit: the latch is taken before the first store; a store fault leaves a partial result */
    pmp_m5c_attempt.attempted = 1;
    {
        static const struct {
            const char *name;
            u32 value;
        } targets[DBG_PMP_M5C_NTAGS] = {{"DIDB", DBG_PMP_M5C_DIDB_VALUE}, {"DIVD", DBG_PMP_M5C_DIVD_VALUE},
                                        {"_CMP", DBG_PMP_M5C__CMP_VALUE}, {"VCMP", DBG_PMP_M5C_VCMP_VALUE},
                                        {"BCMP", DBG_PMP_M5C_BCMP_VALUE}, {"MCMP", DBG_PMP_M5C_MCMP_VALUE}};

        for (u32 i = 0; i < DBG_PMP_M5C_NTAGS; i++) {
            if (!plan.tag[i].store)
                continue;
            le[0] = (u8)targets[i].value;
            le[1] = (u8)(targets[i].value >> 8);
            le[2] = (u8)(targets[i].value >> 16);
            le[3] = (u8)(targets[i].value >> 24);
            if (dbg_mem_write(DBG_PMP_M5A_SRAM_PA + span_off + plan.tag[i].off, le, sizeof le)) {
                put(out, "pmp-m5c: store %s fault (partial, no RUN)\n", targets[i].name);
                return MON_OK;
            }
        }
    }
    for (u32 i = 0; i < DBG_PMP_M5C_NTAGS; i++) /* the readback names all six current values */
        if (!pmp_m5c_coh(DBG_PMP_M5A_SRAM_PA + span_off + plan.tag[i].off, rb + 4 * i, 4, out, "readback"))
            return MON_OK;
    put(out,
        "pmp-m5c: patch readback DIDB=0x%08x DIVD=0x%08x _CMP=0x%08x VCMP=0x%08x BCMP=0x%08x MCMP=0x%08x\n",
        (u32)rb[0] | (u32)rb[1] << 8 | (u32)rb[2] << 16 | (u32)rb[3] << 24,
        (u32)rb[4] | (u32)rb[5] << 8 | (u32)rb[6] << 16 | (u32)rb[7] << 24,
        (u32)rb[8] | (u32)rb[9] << 8 | (u32)rb[10] << 16 | (u32)rb[11] << 24,
        (u32)rb[12] | (u32)rb[13] << 8 | (u32)rb[14] << 16 | (u32)rb[15] << 24,
        (u32)rb[16] | (u32)rb[17] << 8 | (u32)rb[18] << 16 | (u32)rb[19] << 24,
        (u32)rb[20] | (u32)rb[21] << 8 | (u32)rb[22] << 16 | (u32)rb[23] << 24);

    /* 5. the main core adopts dart-pmp0 (no register writes), runs rtkit_boot_bounded as the sole RUN writer and
     * reads the witnesses; the reply text lands through the mailbox poll */
    {
        int rc = dbg_mbox_post(&m->mb, m->env.mbox, DBG_CMD_PMP_M5C_START, NULL, NULL, now,
                               (u64)timeout_ms * dbg_ticks_per_ms());

        if (rc == -16) {
            put(out, "pmp-m5c: main core busy (partial: patch stored, no RUN)\n");
            return MON_OK;
        }
        if (rc < 0) {
            put(out, "pmp-m5c: main core not serving (stage %s) (partial: patch stored, no RUN)\n",
                m->env.mbox ? dbg_stage_name(m->env.mbox->main_stage) : "none");
            return MON_OK;
        }
        return MON_PENDING;
    }
}
#endif
#ifdef AGX_PWRPROBE
/* `agxpwr` (dbg_agxpwr.c, task A9-PWR): the fixed GFX power step and the probe table, no arguments. The writes are the three
 * PS words of the GFX parent chain (dbg_agxpwr.c ps_write checks each address); every other access is a guarded read. Runs on the debug
 * core in MAINLOOP only, before any guest: once a launch has begun the GPU belongs to the guest's driver. Shim reason: none at run time,
 * a diagnostic step for the S1-H1 power+identity gate; exit path: deleted once agxkmd's own probe line has been seen. */
static int agxpwr_rd(void *ctx, u64 pa, u32 width, u64 *val, u64 *esr)
{
    UNUSED(ctx);
    if (dbg_mmio_read(pa, width, val)) {
        *esr = dbg_guard_last_esr();
        return 1;
    }
    /* the SError flag is sticky: a read that completed can still have raised one */
    return dbg_serror_pending() ? 2 : 0;
}

static int agxpwr_wr32(void *ctx, u64 pa, u32 v, u64 *esr)
{
    UNUSED(ctx);
    if (dbg_mmio_write(pa, 4, v)) {
        *esr = dbg_guard_last_esr();
        return 1;
    }
    return dbg_serror_pending() ? 2 : 0;
}

/* at least us microseconds of the counter (CNTFRQ_EL0 on the hardware); the debug core has no other work during the step */
static void agxpwr_udelay(void *ctx, u32 us)
{
    u64 end = dbg_now() + (dbg_ticks_per_ms() * us + 999) / 1000 + 1;

    UNUSED(ctx);
    while ((s64)(dbg_now() - end) < 0)
        ;
}

static int cmd_agxpwr(struct dbg_mon *m, int argc, struct dbg_mon_out *out)
{
    static const struct agxpwr_io io = {NULL, agxpwr_rd, agxpwr_wr32, agxpwr_udelay};
    u32 stage = m->env.mbox->main_stage;
    int end;

    if (argc != 1)
        return bad_args(out);
    if (stage != DBG_STAGE_MAINLOOP) {
        put(out, "agxpwr: refused: main stage %s, the step runs only in MAINLOOP before any guest; nothing read or written\n",
            dbg_stage_name(stage));
        return MON_ERR;
    }
    if (dbg_serror_pending()) {
        put(out, "agxpwr: serror pending before the step, nothing read or written\n");
        return MON_ERR;
    }
    out->len += (u32)dbg_agxpwr_run(&io, out->buf + out->len, out->max - out->len, &end);
    return end == AGXPWR_END_BAD_IO ? MON_ERR : MON_OK;
}
#endif

#ifdef RSM_DART_TEST
/* `rsmdart` (dbg_rsmdart.c): volatile register writes to dart-rsm and RAM writes to the DBG region's page tables and buffer, nothing persistent. Shim reason: the native TADFU
 * device's DMA goes through dart-rsm (an IOVA Base) and Windows has no model for it; exit path: the Base the guest driver programs, or `rsmdart off`. */
static struct dbg_rsmdart_saved rsmdart_saved[RSMDART_MAX_SID];
#define RSMDART_TBL ((void *)(DBG_REGION_BASE + DBG_RSMDART_OFF))
#define RSMDART_BUF ((u32 *)(DBG_REGION_BASE + DBG_RSMDART_BUF_OFF))
#define RSMDART_INVAL_MAX RSMDART_MAX_LEN /* the sideload window is at most 64 MiB */
#define RSMDART_BUF_PA (DBG_REGION_BASE + DBG_RSMDART_BUF_OFF)

/* an address argument that may be the keyword `buf` (the static target buffer's physical address) or `win` (the base of the sideload window, as for crc32) */
static bool rsmdart_addr(const struct dbg_mon *m, const char *s, u64 *v)
{
    if (is(s, "buf")) {
        *v = RSMDART_BUF_PA;
        return true;
    }
    return addr_arg(m, s, v);
}

/* DRAM the monitor may touch, or the target buffer (the DBG region is outside the DRAM ranges) */
static bool rsmdart_range_ok(const struct dbg_cfg *cfg, u64 addr, u64 len)
{
    u64 ok;

    return dbg_rsmdart_in_window(RSMDART_BUF_PA, DBG_RSMDART_BUF_SIZE, addr, len) || (len && dbg_dram_clamp(cfg, addr, len, &ok) && ok == len);
}

static int rsmdart_rd(void *ctx, u32 off, u32 *val)
{
    u64 v;

    UNUSED(ctx);
    if (dbg_mmio_read(RSMDART_BASE + off, 4, &v))
        return 1;
    *val = (u32)v;
    return 0;
}

static int rsmdart_wr(void *ctx, u32 off, u32 val)
{
    UNUSED(ctx);
    return dbg_mmio_write(RSMDART_BASE + off, 4, val);
}

static int rsmdart_hdr_wr(void *ctx, u32 off, u32 val)
{
    UNUSED(ctx);
    return dbg_mmio_write(RSMDART_HDR_BASE + off, 4, val);
}

static int rsmdart_rc(struct dbg_mon_out *out, const char *what, int rc)
{
    static const char *const why[] = {[1] = "bad argument (alignment, length, sid, or nothing saved for `off`)", [2] = "iova outside 42 bits or the range crosses one 32 MiB span",
                                      [3] = "a register access faulted", [4] = "TLB command stayed busy", [5] = "TCR/TTBR did not read back (PROTECT set?)"};

    put(out, "rsmdart: %s failed rc=%d: %s\n", what, rc, rc <= -1 && rc >= -5 ? why[-rc] : "?");
    return MON_ERR;
}

static int cmd_rsmdart(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    const struct dbg_cfg *cfg = (const struct dbg_cfg *)&m->env.mbox->cfg;
    u64 a, b, c, d;
    u32 sid = 0;
    int rc;

    if (argc < 2)
        return bad_args(out);
    if (is(argv[1], "diag") && argc == 2) {
        out->len += (u32)dbg_rsmdart_format_diag(rsmdart_rd, NULL, rsmdart_saved, out->buf + out->len, out->max - out->len);
        return MON_OK;
    }
    if (is(argv[1], "buf") && argc <= 3) {
        u32 pat = 0xA5A5A5A5u;

        if (argc == 3 && (!num(argv[2], &a) || a > 0xffffffffULL))
            return bad_args(out);
        if (argc == 3)
            pat = (u32)a;
        for (u32 i = 0; i < DBG_RSMDART_BUF_SIZE / 4; i++)
            RSMDART_BUF[i] = pat;
        dbg_dc_civac(RSMDART_BUF, DBG_RSMDART_BUF_SIZE);
        dbg_dsb();
        put(out, "rsmdart: buf phys=0x%lx size=0x%lx fill=0x%08x tables phys=0x%lx\n", (u64)DBG_REGION_BASE + DBG_RSMDART_BUF_OFF, (u64)DBG_RSMDART_BUF_SIZE, pat,
            (u64)DBG_REGION_BASE + DBG_RSMDART_OFF);
        return MON_OK;
    }
    if (is(argv[1], "map") && (argc == 5 || argc == 6)) {
        u64 tbl_pa = DBG_REGION_BASE + DBG_RSMDART_OFF;
        bool all = argc == 6 && is(argv[5], "all");
        u32 done = 0;

        if (!num(argv[2], &a) || !rsmdart_addr(m, argv[3], &b) || !num(argv[4], &c) || (argc == 6 && !all && (!num(argv[5], &d) || d >= RSMDART_MAX_SID)))
            return bad_args(out);
        if (argc == 6 && !all)
            sid = (u32)d;
        if (is(argv[3], "win") && !dbg_sideload_win_has(&m->env.link->tadfu.win, b, c)) {
            put(out, "rsmdart: len 0x%lx is longer than the sideload window (0x%lx)\n", c, m->env.link->tadfu.win.size);
            return MON_ERR;
        }
        if (!rsmdart_range_ok(cfg, b, c)) {
            put(out, "rsmdart: phys range is neither the target buffer nor DRAM\n");
            return MON_ERR;
        }
        if ((rc = dbg_rsmdart_build(RSMDART_TBL, tbl_pa, a, b, c)))
            return rsmdart_rc(out, "build", rc);
        dbg_dc_civac(RSMDART_TBL, DBG_RSMDART_TBL_SIZE);
        dbg_dsb();
        /* `all`: the one table goes on every sid whose TCR has translate set (the device's stream is not known for certain) */
        for (u32 i = all ? 0 : sid; i < (all ? RSMDART_MAX_SID : sid + 1); i++) {
            u32 tcr;

            if (all && (rsmdart_rd(NULL, RSMDART_OFF_TCR + 4 * i, &tcr) || !(tcr & 1)))
                continue;
            if ((rc = dbg_rsmdart_program(rsmdart_rd, rsmdart_wr, NULL, &rsmdart_saved[i], i, dbg_rsmdart_tcr_translate(), dbg_rsmdart_ttbr(tbl_pa), true)))
                return rsmdart_rc(out, "program", rc);
            put(out, "rsmdart: map sid%u iova=0x%lx phys=0x%lx len=0x%lx ttbr=0x%08x tcr=0x%08x tables=0x%lx ok\n", i, a, b, c, dbg_rsmdart_ttbr(tbl_pa), dbg_rsmdart_tcr_translate(), tbl_pa);
            done++;
        }
        if (!done) {
            put(out, "rsmdart: map all: no sid has translate set in TCR, nothing written\n");
            return MON_ERR;
        }
        return MON_OK;
    }
    if (is(argv[1], "publish") && argc == 5) { /* the header writes of the native TADFU listing, with Base = the mapped IOVA (dbg_rsmdart.h) */
        if (!num(argv[2], &a) || !num(argv[3], &b) || !num(argv[4], &c) || b > 0xffffffffULL || c > 0xffffffffULL)
            return bad_args(out);
        if ((rc = dbg_rsmdart_publish(rsmdart_hdr_wr, NULL, a, (u32)b, (u32)c)))
            return rsmdart_rc(out, "publish", rc);
        put(out, "rsmdart: publish iova=0x%lx capacity=0x%lx transfer=0x%lx ok (0x800=1, 0x404, 0x408, 0x40c, 0x410/0x414, 0x400=aDFU, 0x800=3)\n", a, b, c);
        return MON_OK;
    }
    if (is(argv[1], "bypass") && argc == 3) {
        if (!num(argv[2], &a) || a >= RSMDART_MAX_SID)
            return bad_args(out);
        if ((rc = dbg_rsmdart_program(rsmdart_rd, rsmdart_wr, NULL, &rsmdart_saved[a], (u32)a, RSMDART_TCR_BYPASS, 0, false)))
            return rsmdart_rc(out, "bypass", rc);
        put(out, "rsmdart: bypass sid%lu tcr=0x%08x ok\n", a, (u32)RSMDART_TCR_BYPASS);
        return MON_OK;
    }
    if (is(argv[1], "off") && argc == 2) {
        u32 done = 0;

        for (u32 i = 0; i < RSMDART_MAX_SID; i++) {
            if (!rsmdart_saved[i].valid)
                continue;
            if ((rc = dbg_rsmdart_restore(rsmdart_rd, rsmdart_wr, NULL, &rsmdart_saved[i])))
                return rsmdart_rc(out, "off", rc);
            done++;
        }
        if (!done)
            return rsmdart_rc(out, "off", RSMDART_E_ARG);
        put(out, "rsmdart: off ok (%u sid(s): saved TCR/TTBR written back)\n", done);
        return MON_OK;
    }
    if (is(argv[1], "rd") && argc == 3) {
        const volatile u32 *p;

        if (!num(argv[2], &a) || (a & 3) || a >= DBG_RSMDART_BUF_SIZE)
            return bad_args(out);
        p = (const volatile u32 *)(RSMDART_BUF_PA + a);
        dbg_dc_civac((const void *)p, 4); /* the device wrote behind the cache: drop the line, then read */
        dbg_dsb();
        put(out, "rsmdart: buf+0x%lx = 0x%08x\n", a, *p);
        return MON_OK;
    }
    if (is(argv[1], "crc") && (argc == 2 || argc == 4)) {
        u32 crc = 0;

        a = 0;
        b = 0x4000;
        if (argc == 4 && (!num(argv[2], &a) || !num(argv[3], &b)))
            return bad_args(out);
        if (!dbg_rsmdart_in_window(0, DBG_RSMDART_BUF_SIZE, a, b))
            return bad_args(out);
        dbg_dc_civac((const void *)(RSMDART_BUF_PA + a), b);
        dbg_dsb();
        for (u64 off = 0; off < b; off += 0x1000) {
            u64 n = b - off < 0x1000 ? b - off : 0x1000;

            crc = dbg_crc32(crc, (const void *)(RSMDART_BUF_PA + a + off), n);
        }
        put(out, "rsmdart: crc32 0x%08x buf+0x%lx len 0x%lx\n", crc, a, b);
        return MON_OK;
    }
    if (is(argv[1], "inval") && argc == 4) {
        if (!rsmdart_addr(m, argv[2], &a) || !num(argv[3], &b) || !b || b > RSMDART_INVAL_MAX)
            return bad_args(out);
        if (!rsmdart_range_ok(cfg, a, b)) {
            put(out, "rsmdart: range is neither the target buffer nor DRAM\n");
            return MON_ERR;
        }
        dbg_dc_civac((const void *)a, b);
        dbg_dsb();
        put(out, "rsmdart: inval 0x%lx len 0x%lx ok\n", a, b);
        return MON_OK;
    }
    return bad_args(out);
}
#endif

#ifdef SMC_TELEM
/* `power` (dbg_power.c): the telemetry page and the guard's status page at the addresses the main core put in the mailbox. The copies are static, the debug core's stack is small. */
static int cmd_power(struct dbg_mon *m, int argc, struct dbg_mon_out *out, u64 now)
{
    static struct smct_page page;
    static struct cpuperf_status guard;

    if (argc != 1)
        return bad_args(out);
    out->len += (u32)dbg_power_show(m->env.mbox->smc_telem, m->env.mbox->cpuperf_status, m->env.mbox->floor_lease, now / dbg_ticks_per_ms(), &page, &guard, out->buf + out->len, out->max - out->len);
    return MON_OK;
}
#endif

#ifdef CPUPERF_GUARD
/* `cpuperf` (dbg_cpuperf.c): the status page at the address the main core put in the mailbox, copied under its seqlock with guarded reads
 * (`cpuperf: busy` when it never settles, `cpuperf: unreadable` on a fault, `cpuperf: not resident` before the boot core filled it). No
 * argument, no write. The copy is static, the debug core's stack is small. Shim reason: Windows has no Apple DVFS or SMC driver; exit path:
 * stage 2 (ACPI CPPC with EL2-backed registers), later a native Windows driver. */
static int cmd_cpuperf(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    static struct cpuperf_status page;

    if (argc == 3 && is(argv[1], "gts") && (is(argv[2], "on") || is(argv[2], "off"))) {
#ifdef CPUPERF_TSENS
        bool on = is(argv[2], "on");
        u32 host = __atomic_load_n(&m->env.mbox->gts_host, __ATOMIC_ACQUIRE);

        __atomic_store_n(&m->env.mbox->gts_enable, on ? 1u : 0u, __ATOMIC_RELEASE);
        put(out, on ? "cpuperf gts: on (the EL2 service core sweeps the nine proven temperature sites, one round per second; the first sweep is named on the console) host=%s\n"
                    : "cpuperf gts: off (the EL2 service core takes no more loads) host=%s\n",
            dbg_cpuperf_gts_host_name(host));
#else
        put(out, "cpuperf gts: this build has no G-TS (CPUPERF_TSENS=1)\n");
#endif
        return MON_OK;
    }
    if (argc == 2 && is(argv[1], "cppc")) {
        out->len += (u32)dbg_cpuperf_show_cppc(m->env.mbox->cpuperf_status, &page, out->buf + out->len, out->max - out->len);
        return MON_OK;
    }
    if (argc != 1)
        return bad_args(out);
    out->len += (u32)dbg_cpuperf_show(m->env.mbox->cpuperf_status, &page, __atomic_load_n(&m->env.mbox->gts_host, __ATOMIC_ACQUIRE), out->buf + out->len, out->max - out->len);
    return MON_OK;
}
#endif

#ifdef KD_VUART
/* `kd [stat]` and `kd poll <max> [<hex>]`: the guest's virtual debug UART (kdvuart.h). poll moves up to <max> (1..KD_POLL_MAX) bytes the guest wrote out of the TX ring and
 * queues the hex bytes (at most KD_POLL_MAX) for the guest's RX ring, then bumps the heartbeat the guest uses to tell "a debugger is connected". Reply lines:
 *   kd: got=<n> sent=<m> pend=<p> free=<f> seq=<s>
 *   kd-data: <2n hex chars>          (only when n > 0)
 * `sent` < the bytes given means the RX ring was full: the host keeps the rest and offers it again. Guarded accesses only; the guest runs meanwhile. */
#define KD_POLL_MAX 1024u
static int kd_rd(void *ctx, u64 a, void *d, u32 n)
{
    (void)ctx;
    return dbg_mem_read(a, d, n);
}

static int kd_wr(void *ctx, u64 a, const void *s, u32 n)
{
    (void)ctx;
    return dbg_mem_write(a, s, n);
}

static int cmd_kd(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    u64 page = m->env.mbox->kd_vuart, max;
    static const struct kdv_mem mem = {kd_rd, kd_wr, NULL};
    struct kdv_hdr h;

    if (!page) {
        put(out, "kd: not running\n");
        return MON_OK;
    }
    if (argc == 1 || (argc == 2 && is(argv[1], "stat"))) {
        if (dbg_mem_read(page, &h, sizeof h))
            return fault(out);
        if (h.magic != KDV_MAGIC) {
            put(out, "kd: bad magic 0x%x\n", h.magic);
            return MON_ERR;
        }
        put(out, "kd: base 0x%lx subtype 0x%x polls %u attached %u tx head %u tail %u rx head %u tail %u\n", h.base, h.subtype, h.poll_seq, h.attached,
            h.tx_head, h.tx_tail, h.rx_head, h.rx_tail);
        put(out, "kd: reads %u writes %u unknown %u bad_size %u tx_bytes %u rx_bytes %u tx_drop %u tx_stall %u rx_empty %u cr 0x%x ibrd %u fbrd %u lcrh 0x%x imsc 0x%x\n",
            h.reads, h.writes, h.unknown, h.bad_size, h.tx_bytes, h.rx_bytes, h.tx_drop, h.tx_stall, h.rx_empty_reads, h.cr, h.ibrd, h.fbrd, h.lcrh, h.imsc);
        return MON_OK;
    }
    if (argc >= 3 && argc <= 4 && is(argv[1], "poll") && num(argv[2], &max) && max >= 1 && max <= KD_POLL_MAX) {
        u8 in[KD_POLL_MAX], buf[KD_POLL_MAX];
        u32 in_n = 0;
        struct kdv_poll r;

        if (argc == 4) {
            const char *x = argv[3];

            for (; x[0] && x[1] && in_n < KD_POLL_MAX; x += 2, in_n++) {
                int hi = dbg_hex_val(x[0]), lo = dbg_hex_val(x[1]);

                if (hi < 0 || lo < 0)
                    return bad_args(out);
                in[in_n] = (u8)(hi << 4 | lo);
            }
            if (*x)
                return bad_args(out); /* odd length, or more than KD_POLL_MAX bytes */
        }
        switch (kdv_host_poll(&mem, page, in, in_n, buf, (u32)max, &r)) {
        case KDV_POLL_OK:
            break;
        case KDV_POLL_BAD_PAGE:
            put(out, "kd: bad page\n");
            return MON_ERR;
        default:
            return fault(out);
        }
        put(out, "kd: got=%u sent=%u pend=%u free=%u seq=%u\n", r.got, r.sent, r.tx_pending, r.rx_free, r.poll_seq);
        if (r.got) {
            put(out, "kd-data: ");
            for (u32 i = 0; i < r.got; i++)
                put(out, "%02x", buf[i]);
            put(out, "\n");
        }
        return MON_OK;
    }
    return bad_args(out);
}
#endif

/* `vxhci [mmio|trace]`: the virtual xHCI's page, one 1024-byte copy from the header to the end of the access log. VF reads a
 * field out of that copy (a cast to the full struct would claim 4 KiB). */
#define VF(field)                                                                                   \
    ({                                                                                              \
        __typeof__(((struct vinput_page *)0)->field) f_;                                            \
        dbg_memmove(&f_, (u8 *)buf + offsetof(struct vinput_page, field), sizeof f_);               \
        f_;                                                                                         \
    })
/* xHCI 6.2.3 endpoint state, as the virtual xHCI keeps it */
static const char *ep_state_name(u32 s)
{
    return s == 0 ? "disabled" : s == 1 ? "running" : s == 2 ? "halted" : s == 3 ? "stopped" : "?";
}

static int cmd_vxhci(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    u64 base = m->env.mbox->vinput;
    u64 buf[1024 / 8];
    bool mmio = argc == 2 && is(argv[1], "mmio"), trace = argc == 2 && is(argv[1], "trace");

    if (argc > 2 || (argc == 2 && !mmio && !trace))
        return bad_args(out);
    if (!base) {
        put(out, "vxhci: not running\n");
        return MON_OK;
    }
    if (dbg_mem_read(base, buf, sizeof buf))
        return fault(out);
    if (VF(magic) != VINPUT_MAGIC) {
        put(out, "vxhci: bad magic 0x%lx\n", VF(magic));
        return MON_ERR;
    }
    if (trace)
        return vxhci_trace(base, out);
    put(out, "vxhci: base 0x%lx size 0x%lx intid %u mmio r %lu w %lu unknown %lu doorbells %lu events %lu\n", VF(base),
        VF(size), VF(intid), VF(c.mmio_reads), VF(c.mmio_writes), VF(c.mmio_unknown), VF(c.doorbells), VF(c.events));
    put(out, "vxhci: usbcmd %08x usbsts %08x portsc %08x iman %08x irq up %u down %u pumps %lu busy %lu\n", VF(c.usbcmd),
        VF(c.usbsts), VF(c.portsc), VF(c.iman), VF(c.irq_up), VF(c.irq_down), VF(c.pumps), VF(c.pump_busy));
    put(out, "vxhci: slot state %u addr %u config %u cmds %u errors %u xfers %u errors %u stalls %u full %u bad_dma %u\n",
        VF(c.slot_state), VF(c.dev_addr), VF(c.config), VF(c.cmds), VF(c.cmd_errors), VF(c.xfers), VF(c.xfer_errors), VF(c.stalls), VF(c.ev_full),
        VF(c.bad_dma));
    {
        u32 e3 = VF(c.s2_ep3), e4 = VF(c.s2_ep4);

        put(out, "vxhci: slot2 state=%u ep3=%s ep4=%s\n", VF(c.s2_state), ep_state_name(e3), ep_state_name(e4));
        if (VF(c.msc_present))
            put(out, "vmsc: lun0 rd=%lu lun1 rd=%lu bad_cbw=%u\n", VF(c.msc_rd[0]), VF(c.msc_rd[1]), VF(c.msc_bad_cbw));
        else
            put(out, "vmsc: none\n");
    }
    put(out, "vxhci: hid protocol %u idle %u leds %02x led_reports %u in_trbs %u reports %u done %u coalesced %u dropped %u lost %u rawbad %u rollover %u\n",
        VF(c.protocol), VF(c.idle), VF(c.leds), VF(c.led_reports), VF(c.in_trbs), VF(c.reports), VF(c.reports_done), VF(c.coalesced),
        VF(c.dropped_unconfigured), VF(c.kbd_lost), VF(c.kbd_raw_bad), VF(c.rollover));
    put(out, "vxhci: inject head %lu tail %lu taken %u bad %u dropped %u\n", VF(inj_head), VF(inj_tail), VF(inj_taken),
        VF(inj_bad), VF(inj_dropped));
    for (u32 i = 0; i < VX_MS_COUNT; i++)
        if (VF(ms_t[i]))
            put(out, "vxhci: milestone %s t=%u ms\n", vinput_ms_name(i), VF(ms_t[i]) - 1);
    if (mmio) {
        u32 n = VF(c.log_n) < VINPUT_LOG_SLOTS ? (u32)VF(c.log_n) : VINPUT_LOG_SLOTS;

        for (u32 i = 0; i < n; i++)
            put(out, "vxhci: mmio[%u] %c %04x size %u val %lx\n", i, VF(log[i].write) ? 'w' : 'r', VF(log[i].off),
                VF(log[i].size), VF(log[i].val));
    }
    return MON_OK;
}

/* `ms` and `wait`: what a hardware run waits on, in one short line. Each word is what `info`, `el2`, `el2cpus` and `vxhci` print, read
 * the same way (guarded copies, no lock, nothing written), so a harness reads one reply of about 130 bytes instead of four of
 * kilobytes, or blocks in `wait` and gets the line the tick the milestone is there. */
enum { WAIT_NONE, WAIT_MAINLOOP, WAIT_UEFI, WAIT_KERNEL, WAIT_KBD, WAIT_TADFU };
#define WAIT_DEFAULT_MS 10000
#define WAIT_MAX_MS     600000
#define WAIT_EVERY_MS   10 /* the pages change at the 10 ms tick of the cores that write them */

struct ms {
    u32 stage, hb_ms, crashes, cpus_on; /* cpus_on: vCPUs the guest started by PSCI CPU_ON, so never the boot vCPU (hw-run adds it) */
    u32 vcpus_up, vcpus;               /* vCPUs running now (ON or WFI, the boot vCPU included) of the guest's vCPUs */
    bool fault, serror, el2, kernel, kbd, off; /* off: the guest did SYSTEM_OFF (mailbox guest_off) */
    u32 usb_cfg, usb_restarts, usb_reenum, usb_cmd_fail, usb_lost, usb_link; /* the debug link, the `usb=` word: configured/restarts/reenum/cmd_fail/lost/link */
};

static void ms_read(struct dbg_mon *m, u64 now, struct ms *s)
{
    const volatile struct dbg_mbox *mb = m->env.mbox;
    u64 base, v = 0;
    u32 n = mb->el2_vcpu_count, t = 0;

    *s = (struct ms){.stage = mb->main_stage,
                     .hb_ms = age_ms(now, m->env.stall->hb_changed_at),
                     .crashes = *m->env.crashes,
                     .fault = mb->main_ctx.kind == DBG_CTX_FAULT,
                     .serror = dbg_serror_pending(),
                     .off = mb->guest_off != 0,
#if DBG_GADGET
                     .usb_cfg = dwc3_configured(m->env.usb),
                     .usb_restarts = m->env.usb->stats.restarts,
                     .usb_reenum = m->env.usb->reenum_tries,
                     .usb_cmd_fail = m->env.usb->cmd_fail,
                     .usb_lost = m->env.usb->stats.evt_overflow,
                     .usb_link = m->env.usb->link_state
#endif
    };
    /* the guest's own vector table in kernel space (TTBR1 half): the firmware and the boot loader run from low addresses */
    if ((base = mb->el2_status) && !dbg_mem_read(base + offsetof(struct el2_status, vbar_tracked), &v, sizeof v)) {
        s->el2 = true;
        s->kernel = v >> 48 == 0xffff;
    }
    if (n > EL2_STATUS_VCPUS)
        n = EL2_STATUS_VCPUS;
    for (u32 i = 0; (base = mb->el2_vcpus) && i < n; i++) {
        u64 addr = base + (u64)i * sizeof(struct el2_vcpu_sum);
        struct el2_vcpu_sum row;
        u32 before = 0, after = 1;

        /* one attempt a row: a row caught mid-write counts next time */
        if (dbg_mem_read(addr + offsetof(struct el2_vcpu_sum, seq), &before, sizeof before) || dbg_mem_read(addr, &row, sizeof row) ||
            dbg_mem_read(addr + offsetof(struct el2_vcpu_sum, seq), &after, sizeof after))
            continue;
        if (!el2_vcpu_sum_stable(before, after) || row.seq != before)
            continue;
        if (row.psci_on)
            s->cpus_on++;
        if (row.state == EL2_SUM_ON || row.state == EL2_SUM_WFI)
            s->vcpus_up++;
    }
    s->vcpus = n;
    v = 0;
    if ((base = mb->vinput) && !dbg_mem_read(base + offsetof(struct vinput_page, magic), &v, sizeof v) && v == VINPUT_MAGIC &&
        !dbg_mem_read(base + offsetof(struct vinput_page, ms_t) + VX_MS_CONFIGURED * sizeof t, &t, sizeof t))
        s->kbd = t != 0;
}

static void ms_put(struct dbg_mon_out *out, const struct ms *s, u64 now)
{
    put(out, "ms: stage=%s hb=%u fault=%u crashes=%u serror=%u el2=%u kernel=%u cpus_on=%u kbd=%u up=%u usb=%u/%u/%u/%u/%u/%u off=%u vcpus=%u/%u\n", dbg_stage_name(s->stage),
        s->hb_ms, s->fault, s->crashes, s->serror, s->el2, s->kernel, s->cpus_on, s->kbd, (u32)(now / dbg_ticks_per_ms()), s->usb_cfg, s->usb_restarts,
        s->usb_reenum, s->usb_cmd_fail, s->usb_lost, s->usb_link, s->off, s->vcpus_up, s->vcpus);
}

static int cmd_ms(struct dbg_mon *m, int argc, struct dbg_mon_out *out, u64 now)
{
    struct ms s;

    if (argc != 1)
        return bad_args(out);
    ms_read(m, now, &s);
    ms_put(out, &s, now);
    return MON_OK;
}

/* MON_PENDING while the milestone is not there; else the verdict word and the line. A parked or faulted main core can reach nothing more. */
static int wait_check(struct dbg_mon *m, struct dbg_mon_out *out, u64 now)
{
    struct ms s;
    bool reached, failed;

    ms_read(m, now, &s);
    reached = m->wait_what == WAIT_MAINLOOP ? s.stage == DBG_STAGE_MAINLOOP
              : m->wait_what == WAIT_UEFI   ? s.stage == DBG_STAGE_IN_UEFI
              : m->wait_what == WAIT_KERNEL ? s.kernel
#if DBG_GADGET
              : m->wait_what == WAIT_TADFU  ? (m->env.link->tadfu.push.done || dbg_sideload_push_idle(&m->env.link->tadfu, now, dbg_ticks_per_ms())) &&
                                                  m->env.link->tadfu.push.written >= m->wait_bytes /* a push has completed (complete_dfu) or gone idle since the last reset, with at least -n bytes written */
#endif
                                            : s.kbd;
    failed = s.stage == DBG_STAGE_PARKED || s.fault;
    if (!reached && !failed && (s64)(now - m->wait_until) < 0)
        return MON_PENDING;
    put(out, "wait: %s\n", reached ? "reached" : failed ? "failed" : "timeout");
    ms_put(out, &s, now);
    return reached ? MON_OK : MON_ERR;
}

static bool take_timeout(int *argc, char **argv, u32 *ms);

/* Takes `-n <bytes>` out of argv (argc counts the words after the command name): false for a missing or bad number. */
static bool take_bytes(int *argc, char **argv, u64 *bytes, bool *given)
{
    for (int i = 0; i < *argc; i++) {
        if (!is(argv[i], "-n"))
            continue;
        if (i + 1 >= *argc || !num(argv[i + 1], bytes) || *given)
            return false;
        *given = true;
        for (int j = i; j + 2 < *argc; j++)
            argv[j] = argv[j + 2];
        *argc -= 2;
        i--;
    }
    return true;
}

static int cmd_wait(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out, u64 now)
{
    u32 ms = WAIT_DEFAULT_MS;
    u64 nbytes = 0;
    bool have_n = false;
    int rc;

    if (!take_timeout(&argc, argv, &ms) || !take_bytes(&argc, argv, &nbytes, &have_n) || argc != 2 || ms > WAIT_MAX_MS ||
        (have_n && !is(argv[1], "tadfu")))
        return bad_args(out);
#if !DBG_GADGET
    if (is(argv[1], "tadfu")) {
        put(out, "wait: no gadget in this image (DBG_GADGET=0)\n");
        return MON_OK;
    }
#endif
    m->wait_bytes = nbytes;
    m->wait_what = is(argv[1], "mainloop") ? WAIT_MAINLOOP
                   : is(argv[1], "uefi")   ? WAIT_UEFI
                   : is(argv[1], "kernel") ? WAIT_KERNEL
                   : is(argv[1], "kbd")    ? WAIT_KBD
                   : is(argv[1], "tadfu")  ? WAIT_TADFU
                                           : WAIT_NONE;
    if (!m->wait_what)
        return bad_args(out);
    m->wait_until = now + (u64)ms * dbg_ticks_per_ms();
    m->wait_next = now + WAIT_EVERY_MS * dbg_ticks_per_ms();
    rc = wait_check(m, out, now);
    if (rc != MON_PENDING)
        m->wait_what = WAIT_NONE;
    return rc;
}

/*
 * `prof`: the EL2 sampling profiler (el2_prof.h, OB_PROF=1 images). The block is in the main image's .bss and the ring in its heap, both cacheable
 * for this core too; the control words are written with atomics, the records and pages are read through the guarded coherent read. Nothing here
 * writes guest memory: `prof page` walks the guest's stage 1 by reading its tables and copies the page out.
 */
#define PROF_STOP_SPINS 1000000u
#define PROF_PAGE_LINE  96 /* page bytes per `G` line */
#define PROF_PAGES_MAX  2 /* two 4 KiB pages are about 11 KiB of text: inside DBG_PROF_REPLY_MAX */

static u8 prof_page_buf[4096];

static volatile struct el2_prof *prof_block(struct dbg_mon *m, struct dbg_mon_out *out)
{
    u64 a = m->env.mbox->el2_prof, magic = 0;

    if (!a) {
        put(out, "prof: no profiler (an OB_PROF=1 image, after `uefi prepare` or launch)\n");
        return NULL;
    }
    if (dbg_mem_read(a, &magic, sizeof magic) || magic != EL2_PROF_MAGIC) {
        put(out, "prof: block at 0x%lx unreadable or bad magic 0x%lx\n", a, magic);
        return NULL;
    }
    return (volatile struct el2_prof *)a;
}

static void prof_stat(struct dbg_mon *m, volatile struct el2_prof *p, struct dbg_mon_out *out)
{
    u64 head = __atomic_load_n(&p->head, __ATOMIC_ACQUIRE);
    u32 n = m->env.mbox->el2_vcpu_count;

    put(out, "prof: armed=%u gen=%u hz=%u mask=0x%lx flags=0x%x ttbr=0x%lx stride=%u cap=%u head=%lu kept=%lu overrun=%lu busy=%u ring=0x%lx bytes=0x%lx\n",
        p->armed, p->gen, p->hz, p->mask, p->flags, p->ttbr_match, p->stride, p->cap, head, el2_prof_kept(head, p->cap),
        el2_prof_overrun(head, p->cap), p->busy, p->ring, p->ring_bytes);
    if (!n || n > EL2_PROF_CPUS)
        n = EL2_PROF_CPUS;
    for (u32 i = 0; i < n; i++) {
        volatile struct el2_prof_cpu *c = &p->cpu[i];

        if (c->ticks)
            put(out, "prof vcpu%u ticks=%lu el0=%lu el1=%lu kept=%lu filtered=%lu tcr=0x%lx\n", i, c->ticks, c->el0, c->el1, c->kept,
                c->filtered, c->tcr);
    }
}

/* prof start [hz] [mask] [insn] [all] [ttbr=<base>] */
static int prof_start(struct dbg_mon *m, volatile struct el2_prof *p, int argc, char **argv, struct dbg_mon_out *out)
{
    u64 hz = EL2_PROF_HZ_DEFAULT, mask = 0, ttbr = 0, v;
    u32 flags = 0, nums = 0, n = m->env.mbox->el2_vcpu_count, stride;

    for (int i = 0; i < argc; i++) {
        if (is(argv[i], "insn"))
            flags |= EL2_PROF_F_INSN;
        else if (is(argv[i], "all"))
            flags |= EL2_PROF_F_ALL_EL;
        else if (!dbg_strncmp(argv[i], "ttbr=", 5) && num(argv[i] + 5, &ttbr))
            flags |= EL2_PROF_F_TTBR;
        else if (num(argv[i], &v) && nums < 2) {
            if (nums++ == 0)
                hz = v;
            else
                mask = v;
        } else
            return bad_args(out);
    }
    if (hz < EL2_PROF_HZ_MIN || hz > EL2_PROF_HZ_MAX) {
        put(out, "prof: hz %lu outside %u..%u\n", hz, EL2_PROF_HZ_MIN, EL2_PROF_HZ_MAX);
        return MON_ERR;
    }
    if (nums < 2)
        mask = n && n < 64 ? (1ULL << n) - 1 : ~0ULL;
    if (__atomic_load_n(&p->armed, __ATOMIC_SEQ_CST) || __atomic_load_n(&p->busy, __ATOMIC_SEQ_CST)) {
        put(out, "prof: running, `prof stop` first\n");
        return MON_ERR;
    }
    stride = flags & EL2_PROF_F_INSN ? EL2_PROF_REC_INSN : EL2_PROF_REC_BASE;
    if (!p->ring || !el2_prof_cap(p->ring_bytes, stride)) {
        put(out, "prof: no ring\n");
        return MON_ERR;
    }
    p->stride = stride;
    p->cap = el2_prof_cap(p->ring_bytes, stride);
    p->hz = (u32)hz;
    p->mask = mask;
    p->flags = flags;
    p->ttbr_match = ttbr;
    for (u32 i = 0; i < EL2_PROF_CPUS; i++) {
        volatile struct el2_prof_cpu *c = &p->cpu[i];

        c->ticks = c->el0 = c->el1 = c->kept = c->filtered = c->tcr = 0;
    }
    __atomic_store_n(&p->head, 0, __ATOMIC_SEQ_CST);
    p->gen = p->gen + 1;
    __atomic_store_n(&p->armed, 1, __ATOMIC_SEQ_CST);
    put(out, "prof: started gen=%u hz=%lu mask=0x%lx flags=0x%x stride=%u cap=%u\n", p->gen, hz, mask, flags, stride, p->cap);
    return MON_OK;
}

static int prof_stop(volatile struct el2_prof *p, struct dbg_mon_out *out)
{
    u32 spins = 0;

    __atomic_store_n(&p->armed, 0, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&p->busy, __ATOMIC_SEQ_CST) && spins < PROF_STOP_SPINS)
        spins++;
    if (__atomic_load_n(&p->busy, __ATOMIC_SEQ_CST)) {
        put(out, "prof: stopped, but busy=%u after %u spins\n", p->busy, spins);
        return MON_ERR;
    }
    put(out, "prof: stopped head=%lu kept=%lu overrun=%lu\n", p->head, el2_prof_kept(p->head, p->cap), el2_prof_overrun(p->head, p->cap));
    return MON_OK;
}

/* prof dump [from] [count]: the kept records from index `from`, as many as fit, base64 in `P <index> <b64>` lines, then `prof dump end`. */
static int prof_dump(volatile struct el2_prof *p, int argc, char **argv, struct dbg_mon_out *out)
{
    u64 from = 0, want = ~0ULL, kept;
    u32 stride = p->stride, n, crc = 0;
    u8 rec[DBG_PROF_LINE_RECS * EL2_PROF_REC_INSN];
    char line[2 + 8 + 1 + 4 * sizeof rec / 3 + 4];

    if (argc > 2 || (argc > 0 && !num(argv[0], &from)) || (argc > 1 && !num(argv[1], &want)))
        return bad_args(out);
    if (__atomic_load_n(&p->armed, __ATOMIC_SEQ_CST) || __atomic_load_n(&p->busy, __ATOMIC_SEQ_CST)) {
        put(out, "prof: running, `prof stop` first\n");
        return MON_ERR;
    }
    if (stride != EL2_PROF_REC_BASE && stride != EL2_PROF_REC_INSN) {
        put(out, "prof: nothing recorded\n");
        return MON_ERR;
    }
    kept = el2_prof_kept(__atomic_load_n(&p->head, __ATOMIC_ACQUIRE), p->cap);
    if (from > kept)
        from = kept;
    n = dbg_prof_dump_fit(dbg_prof_reply_room(out->max - out->len), 160, stride);
    if (n > kept - from)
        n = (u32)(kept - from);
    if (n > want)
        n = (u32)want;
    put(out, "prof dump gen=%u from=%lu n=%u kept=%lu stride=%u\n", p->gen, from, n, kept, stride);
    for (u32 i = 0; i < n; i += DBG_PROF_LINE_RECS) {
        u32 k = n - i < DBG_PROF_LINE_RECS ? n - i : DBG_PROF_LINE_RECS;
        u64 at = p->ring + (from + i) * stride;
        int o;

        if (dbg_mem_read_coherent(at, rec, k * stride))
            return fault(out);
        crc = dbg_crc32(crc, rec, k * stride);
        o = dbg_snprintf(line, sizeof line, "P %08lx ", from + i);
        o += (int)dbg_b64_encode(rec, k * stride, line + o);
        put(out, "%s\n", line);
    }
    put(out, "prof dump end next=%lu crc=0x%08x\n", from + n, crc);
    return MON_OK;
}

static int prof_rd64(void *ctx, u64 pa, u64 *v)
{
    const struct dbg_cfg *cfg = ctx;
    u64 ok;

    if ((pa & 7) || !dbg_dram_clamp(cfg, pa, 8, &ok) || ok != 8)
        return -1;
    return dbg_mem_read_coherent(pa, v, 8);
}

/* prof page <ttbr0> <va> | rec=<index> [npages] [tcr=<tcr>]: up to 2 guest pages from va's page on, through the guest's stage 1 under ttbr0 (TCR: tcr= or the first
 * vCPU row that kept a sample), `G <offset> <b64>` lines per page. */
static int prof_page(struct dbg_mon *m, volatile struct el2_prof *p, int argc, char **argv, struct dbg_mon_out *out)
{
    const struct dbg_cfg *cfg = (const struct dbg_cfg *)&m->env.mbox->cfg;
    u64 ttbr, va, npages = 1, tcr = 0, v;
    char line[2 + 8 + 1 + 4 * PROF_PAGE_LINE / 3 + 4];

    int first = 2;

    if (argc >= 1 && !dbg_strncmp(argv[0], "rec=", 4)) { /* rec=<index>: the TTBR0 and PC page of a kept record of a stopped run */
        u64 idx, rv[3];

        if (!num(argv[0] + 4, &idx))
            return bad_args(out);
        if (__atomic_load_n(&p->armed, __ATOMIC_SEQ_CST) || idx >= el2_prof_kept(p->head, p->cap) || !p->stride) {
            put(out, "prof: rec=%lu is not a kept record of a stopped run\n", idx);
            return MON_ERR;
        }
        if (dbg_mem_read_coherent(p->ring + idx * p->stride, rv, sizeof rv))
            return fault(out);
        va = rv[0];
        ttbr = rv[2];
        first = 1;
    } else if (argc < 2 || !num(argv[0], &ttbr) || !num(argv[1], &va))
        return bad_args(out);
    for (int i = first; i < argc; i++) {
        if (!dbg_strncmp(argv[i], "tcr=", 4) && num(argv[i] + 4, &tcr))
            continue;
        if (i == first && num(argv[i], &v) && v >= 1 && v <= PROF_PAGES_MAX) {
            npages = v;
            continue;
        }
        return bad_args(out);
    }
    for (u32 i = 0; !tcr && i < EL2_PROF_CPUS; i++)
        tcr = p->cpu[i].tcr;
    if (!tcr) {
        put(out, "prof: no TCR (no kept sample yet): give tcr=\n");
        return MON_ERR;
    }
    va &= ~0xfffULL;
    for (u64 pg = 0; pg < npages; pg++, va += 4096) {
        u64 pa = 0, ok;
        int level, rc = dbg_prof_s1_walk(ttbr, tcr, va, prof_rd64, (void *)cfg, &pa, &level);
        u32 crc;

        if (rc) {
            put(out, "prof page va=0x%lx none rc=%d level=%d\n", va, rc, level);
            continue;
        }
        if (!dbg_dram_clamp(cfg, pa, 4096, &ok) || ok != 4096) {
            put(out, "prof page va=0x%lx pa=0x%lx not DRAM\n", va, pa);
            continue;
        }
        if (out->max - out->len < 6000) {
            put(out, "prof page va=0x%lx no room, ask again from here\n", va);
            break;
        }
        if (dbg_mem_read_coherent(pa, prof_page_buf, sizeof prof_page_buf))
            return fault(out);
        crc = dbg_crc32(0, prof_page_buf, sizeof prof_page_buf);
        put(out, "prof page va=0x%lx pa=0x%lx tcr=0x%lx crc=0x%08x\n", va, pa, tcr, crc);
        for (u32 off = 0; off < sizeof prof_page_buf; off += PROF_PAGE_LINE) {
            u32 k = sizeof prof_page_buf - off < PROF_PAGE_LINE ? sizeof prof_page_buf - off : PROF_PAGE_LINE;
            int o = dbg_snprintf(line, sizeof line, "G %08x ", off);

            dbg_b64_encode(prof_page_buf + off, k, line + o);
            put(out, "%s\n", line);
        }
    }
    put(out, "prof page end\n");
    return MON_OK;
}

static int cmd_prof(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out)
{
    volatile struct el2_prof *p = prof_block(m, out);

    if (!p)
        return MON_ERR;
    if (argc < 2 || is(argv[1], "stat")) {
        prof_stat(m, p, out);
        return MON_OK;
    }
    if (is(argv[1], "start"))
        return prof_start(m, p, argc - 2, argv + 2, out);
    if (is(argv[1], "stop"))
        return prof_stop(p, out);
    if (is(argv[1], "dump"))
        return prof_dump(p, argc - 2, argv + 2, out);
    if (is(argv[1], "page"))
        return prof_page(m, p, argc - 2, argv + 2, out);
    return bad_args(out);
}

static int cmd_wdt(struct dbg_mon *m, struct dbg_mon_out *out)
{
    const volatile struct dbg_cfg *c = &m->env.mbox->cfg;
    struct wdt_banks b = wdt_banks(m);

    if (c->wdt_version != 3 || !b.bank0) {
        put(out, "wdt: no v3 banks (version %u bank0 0x%lx)\n", c->wdt_version, b.bank0);
        return MON_ERR;
    }
    put(out, "wdt: armed=%u redisarm=%u ctrl=0x%x aon=0x%x apcfg=0x%x tick=%u\n", wdt_v3_armed(&b, dbg_rd32),
        *m->env.wdt_redisarm, dbg_rd32(b.bank0 + WDT_B0_CTRL), dbg_rd32(b.bank0 + WDT_B0_AON_EN),
        dbg_rd32(b.bank3), m->env.mbox->wdt_redisarm_tick);
    return MON_OK;
}

/* `reboot [wdt]`. An SMC_RESTART image (with the guard requests, CPUPERF_RAISE) restarts the way macOS does first: the guard's host runs the platform restart
 * (PMU boot_stage, SMC MBSE rest + phra, smc_restart.h) and this core's watchdog write stays the net under it, 400 ms later when no host takes the request and
 * 3 s later when one does and the SoC is still up. `reboot wdt` is the old reboot: this core forces the watchdog 100 ms after the answer, whatever the other cores do. */
static int cmd_reboot(struct dbg_mon *m, int argc, char **argv, struct dbg_mon_out *out, u64 now)
{
    bool wdt_only = false;

    if (argc > 2 || (argc == 2 && !is(argv[1], "wdt")))
        return bad_args(out);
    wdt_only = argc == 2;
    if (!m->env.mbox->cfg.wdt_bank0) {
        put(out, "reboot: no WDT bank\n");
        return MON_ERR;
    }
#if defined(SMC_RESTART) && defined(CPUPERF_RAISE)
    if (!wdt_only) {
        put(out, "rebooting (SMC restart first, watchdog fallback)\n");
        after(m, MON_ACT_REBOOT_ASK, now);
        return MON_OK;
    }
#endif
    (void)wdt_only;
    put(out, "rebooting\n");
    after(m, MON_ACT_REBOOT, now);
    return MON_OK;
}

/* Takes `-t <ms>` out of argv (argc counts the words after the command name). */
static bool take_timeout(int *argc, char **argv, u32 *ms)
{
    u64 t;

    for (int i = 0; i < *argc; i++) {
        if (!is(argv[i], "-t"))
            continue;
        if (i + 1 >= *argc || !num(argv[i + 1], &t))
            return false;
        *ms = t;
        for (int j = i; j + 2 < *argc; j++)
            argv[j] = argv[j + 2];
        *argc -= 2;
        break;
    }
    return true;
}

/* "zc=0" (the zero-copy GOP off, UEFI_FLAG_ZC_OFF in bit 8 of the mode word) or "zc=1" (the default) anywhere in the
 * arguments of uefi prepare and uefi launch is removed and its flag returned; any other zc= value is refused. */
static bool take_zc(int *argc, char **argv, u64 *flags)
{
    for (int i = 0; i < *argc; i++) {
        if (dbg_strncmp(argv[i], "zc=", 3))
            continue;
        if (is(argv[i], "zc=0"))
            *flags |= DBG_UEFI_FLAG_ZC_OFF;
        else if (!is(argv[i], "zc=1"))
            return false;
        for (int j = i; j + 1 < *argc; j++)
            argv[j] = argv[j + 1];
        (*argc)--;
        i--;
    }
    return true;
}

/* "ob.secureboot=on" or "ob.secureboot=1" (the values secure_boot_oneshot accepts from the boot command line)
 * anywhere in the arguments of uefi prepare and uefi launch is removed and sets the one-shot Secure Boot flag
 * (UEFI_FLAG_SECBOOT, bit 9 of the mode word), which uefi_prepare_once OR-s with the command-line producer.
 * Any other value, or the word given twice, is refused. On any other command the word is not removed and dies
 * in the numeric-argument loop like any unknown word. */
static bool take_secboot(int *argc, char **argv, u64 *flags)
{
    bool seen = false;

    for (int i = 0; i < *argc; i++) {
        if (dbg_strncmp(argv[i], "ob.secureboot=", 14))
            continue;
        if (seen || (!is(argv[i], "ob.secureboot=on") && !is(argv[i], "ob.secureboot=1")))
            return false;
        seen = true;
        *flags |= DBG_UEFI_FLAG_SECBOOT;
        for (int j = i; j + 1 < *argc; j++)
            argv[j] = argv[j + 1];
        (*argc)--;
        i--;
    }
    return true;
}

/* true when an "ob.secureboot=" word is still present: take_secboot only runs for uefi prepare/launch, so on any
 * other command the word reached here and must be refused explicitly — the text commands (obset, `cpuperf smc
 * read`, CPUPERF_SMC_POKE=1) join their leftover words into req_text without a numeric check and would post it. */
static bool has_secboot_word(int argc, char **argv)
{
    for (int i = 0; i < argc; i++)
        if (!dbg_strncmp(argv[i], "ob.secureboot=", 14))
            return true;
    return false;
}

/* "target=<t>", "esp=<guid>" and "loader=<path>" anywhere in the arguments of uefi prepare and uefi launch are removed and joined, in the order given,
 * into text (space separated; the main core's boot_launch_parse checks the values). Any of them given twice, or a token too long for the request text,
 * is refused. */
static bool take_policy(int *argc, char **argv, char *text, u32 max)
{
    u32 n = 0;
    u32 seen = 0;

    text[0] = 0;
    for (int i = 0; i < *argc; i++) {
        u32 bit = !dbg_strncmp(argv[i], "target=", 7) ? 1 : !dbg_strncmp(argv[i], "esp=", 4) ? 2 : !dbg_strncmp(argv[i], "loader=", 7) ? 4 : !dbg_strncmp(argv[i], "dbgcore=", 8) ? 8 : 0;
        u32 len;

        if (!bit)
            continue;
        len = dbg_strlen(argv[i]);
        if ((seen & bit) || n + (n ? 1 : 0) + len + 1 > max)
            return false;
        seen |= bit;
        if (n)
            text[n++] = ' ';
        dbg_memmove(text + n, argv[i], len + 1);
        n += len;
        for (int j = i; j + 1 < *argc; j++)
            argv[j] = argv[j + 1];
        (*argc)--;
        i--;
    }
    return true;
}

/* The words of the sideload commands that are not addresses: `check` (both), `full`, `kc` and `noslot` (image), `crc=<n>` (both). Removed from argv; flags gets the
 * DBG_SL_* bits and *crc the value. False for a bad crc= value, `full` or `kc` on `sideload fd`, or a word given twice. */
static bool take_sideload(u32 cmd, int *argc, char **argv, u64 *flags, u64 *crc)
{
    for (int i = 0; i < *argc; i++) {
        u64 bit = 0, v = 0;

        if (is(argv[i], "check"))
            bit = DBG_SL_CHECK;
        else if (is(argv[i], "full"))
            bit = cmd == DBG_CMD_SIDELOAD_IMAGE ? DBG_SL_FULL : (u64)-1;
        else if (is(argv[i], "kc"))
            bit = cmd == DBG_CMD_SIDELOAD_IMAGE ? DBG_SL_KC : (u64)-1;
        else if (is(argv[i], "noslot"))
            bit = cmd == DBG_CMD_SIDELOAD_IMAGE ? DBG_SL_NOSLOT : (u64)-1;
        else if (!dbg_strncmp(argv[i], "crc=", 4))
            bit = num(argv[i] + 4, &v) && v <= 0xffffffffu ? DBG_SL_CRC : (u64)-1;
        if (!bit)
            continue;
        if (bit == (u64)-1 || (*flags & bit))
            return false;
        *flags |= bit;
        if (bit == DBG_SL_CRC)
            *crc = v;
        for (int j = i; j + 1 < *argc; j++)
            argv[j] = argv[j + 1];
        (*argc)--;
        i--;
    }
    return true;
}

/* obset <name> <value|-d> [token]: the request text is "<name> <value>" (what the main core splits), arg[0] the token */
static bool obset_args(int argc, char **argv, u64 *token, char *text, u32 max)
{
    u32 nn, vn;

    if (argc < 2 || argc > 3 || (argc == 3 && !num(argv[2], token)))
        return false;
    nn = dbg_strlen(argv[0]);
    vn = dbg_strlen(argv[1]);
    if (nn + 1 + vn + 1 > max)
        return false;
    dbg_memmove(text, argv[0], nn);
    text[nn] = ' ';
    dbg_memmove(text + nn + 1, argv[1], vn + 1);
    return true;
}

#ifdef CPUPERF_RAISE
/* Posts a guard test request to the guard's host through the mailbox words guard_req / guard_ack (cpuperf_greq.h) and answers at once: the host serves it at its next poll and prints
 * the result on the console (`cpuperf: bias ...` / `cpuperf: unlatch ...`); the previous request's ack and the status page (`cpuperf`, bias=) show what came of it. */
static int cmd_guard_req(struct dbg_mon *m, u32 cmd, u64 arg, struct dbg_mon_out *out)
{
    bool bias = cmd == DBG_CMD_CPUPERF_BIAS;
    u64 ack = __atomic_load_n(&m->env.mbox->guard_ack, __ATOMIC_ACQUIRE);
    u32 seq;

    if (cpuperf_greq_post((u64 *)&m->env.mbox->guard_req, bias ? CPUPERF_GREQ_BIAS : CPUPERF_GREQ_UNLATCH, (s64)arg, &seq)) {
        put(out, "cpuperf bias refused: outside +-%d mC, nothing posted\n", CPUPERF_GREQ_BIAS_MAX_MC);
        return MON_ERR;
    }
    put(out, "cpuperf %s: request %u posted to the guard host (main core stage %s serves no command); the host serves it at its next poll and prints the result on the console", bias ? "bias" : "unlatch",
        seq, dbg_stage_name(m->env.mbox->main_stage));
    if (cpuperf_greq_seq(ack))
        put(out, "; previous request %u: %s", cpuperf_greq_seq(ack), cpuperf_greq_val(ack) ? "refused" : "done");
    put(out, "\n");
    return MON_OK;
}
#endif

static int mbox_exec(struct dbg_mon *m, const struct mbox_cmd *e, int argc, char **argv,
                     struct dbg_mon_out *out, u64 now)
{
    u32 timeout_ms = m->env.mbox_timeout_ms;
    u64 arg[6] = {0}, flags = 0, sl_flags = 0, sl_crc = 0;
    char text[128]; /* a request's text: dbg_mbox req_text */
    const char *post_text = NULL;
    int rc;

    if (e->hw_test && m->env.inline_mode) {
        put(out, "DBG_INLINE: refused (no lifeline)\n");
        return MON_ERR;
    }
    if (!take_timeout(&argc, argv, &timeout_ms) ||
        ((e->cmd == DBG_CMD_UEFI_PREPARE || e->cmd == DBG_CMD_UEFI_LAUNCH || e->cmd == DBG_CMD_SIDELOAD_FD) && !take_zc(&argc, argv, &flags)) ||
        ((e->cmd == DBG_CMD_UEFI_PREPARE || e->cmd == DBG_CMD_UEFI_LAUNCH) && !take_secboot(&argc, argv, &flags)) ||
        ((e->cmd == DBG_CMD_UEFI_PREPARE || e->cmd == DBG_CMD_UEFI_LAUNCH) && !take_policy(&argc, argv, text, sizeof text)) ||
        ((e->cmd != DBG_CMD_UEFI_PREPARE && e->cmd != DBG_CMD_UEFI_LAUNCH) && has_secboot_word(argc, argv)) ||
        ((e->cmd == DBG_CMD_SIDELOAD_FD || e->cmd == DBG_CMD_SIDELOAD_IMAGE) && !take_sideload(e->cmd, &argc, argv, &sl_flags, &sl_crc)) ||
        (u32)argc < e->min_args || (u32)argc > e->max_args)
        return bad_args(out);
    /* `nvme start`: the unchanged nvme_init sequence has its own bounded timeouts (HELLO, boot status, controller
     * disable/enable) whose worst case exceeds the 5 s default; -t still overrides */
    if (e->cmd == DBG_CMD_NVME_S1_KC_START && timeout_ms < 30000)
        timeout_ms = 30000;
    if ((e->cmd == DBG_CMD_UEFI_PREPARE || e->cmd == DBG_CMD_UEFI_LAUNCH) && text[0])
        post_text = text;
    if (e->cmd == DBG_CMD_CPUPERF_SMC_READ) { /* the words go as text */
        u32 n = 0;

        text[0] = 0;
        for (int i = 0; i < argc; i++) {
            u32 l = dbg_strlen(argv[i]);

            if (n + l + 2 > sizeof text)
                return bad_args(out);
            if (n)
                text[n++] = ' ';
            dbg_memmove(text + n, argv[i], l + 1);
            n += l;
        }
        post_text = text;
        argc = 0;
    }
#ifdef TB_MON
    if (e->cmd == DBG_CMD_TB) { /* the words go as text, the main core parses them (tbmon_run) */
        u32 n = 0;

        text[0] = 0;
        for (int i = 0; i < argc; i++) {
            u32 l = dbg_strlen(argv[i]);

            if (n + l + 2 > sizeof text)
                return bad_args(out);
            if (n)
                text[n++] = ' ';
            dbg_memmove(text + n, argv[i], l + 1);
            n += l;
        }
        post_text = text;
        argc = 0;
    }
#endif
    if (e->cmd == DBG_CMD_OBSET && argc) {
        if (!obset_args(argc, argv, &arg[0], text, sizeof text))
            return bad_args(out);
        post_text = text;
        argc = 0;
    }
    for (int i = 0; i < argc; i++) {
        bool sl = e->cmd == DBG_CMD_SIDELOAD_FD || e->cmd == DBG_CMD_SIDELOAD_IMAGE;

        if (!(sl && i == 0 ? addr_arg(m, argv[i], &arg[i]) : e->cmd == DBG_CMD_CPUPERF_BIAS ? snum(argv[i], &arg[i]) : num(argv[i], &arg[i])))
            return bad_args(out);
    }
    /* uefi launch: the sixth argument is the mode, 0 or 1 for EL1 and 2 for the legacy EL2 jump (UEFI_MODE_*) */
    if (e->cmd == DBG_CMD_UEFI_LAUNCH && arg[5] > 2)
        return bad_args(out);
    /* sideload: arg[2] the DBG_SL_* flags, arg[3] the CRC the pushed bytes must have (arg[0] the address, arg[1] the length) */
    if (e->cmd == DBG_CMD_SIDELOAD_FD || e->cmd == DBG_CMD_SIDELOAD_IMAGE) {
        arg[2] = sl_flags;
        arg[3] = sl_crc;
    }
    /* ichprobe smp [cpu]: arg[1] says whether a cpu was named, since cpu 0 is a cpu */
    if (e->cmd == DBG_CMD_ICHPROBE_SMP)
        arg[1] = (u64)argc;
#ifdef WLAN_UP
    if (e->cmd >= DBG_CMD_WLAN_UP && e->cmd <= DBG_CMD_WLAN_FN)
        arg[4] = (u64)argc;
#endif
    arg[5] |= flags;
#ifdef CPUPERF_RAISE
    /* `cpuperf bias` and `cpuperf unlatch` under a running guest: the main core serves no command in this stage, and the guard's host (the EL2 service core, or the tick host) reads a
     * mailbox word instead (cpuperf_greq.h). In a stage that serves commands they go the old way, with the main core's wait for a guard round and its report. */
    if ((e->cmd == DBG_CMD_CPUPERF_BIAS || e->cmd == DBG_CMD_CPUPERF_UNLATCH) && !dbg_cmd_allowed(e->cmd, m->env.mbox->main_stage))
        return cmd_guard_req(m, e->cmd, arg[0], out);
#endif
#ifdef TSO_GUEST
    if (e->cmd == DBG_CMD_TSOH2A) {
        struct tso_h2a_row own;

        /* the probe is D0, read-only, before any guest launch: the same el2-resident gate as the main side */
        if (m->env.mbox->el2_vcpus) {
            put(out, "tsoh2a: refused: a guest launch has run (el2 resident); D0 is read-only before any launch\n");
            return MON_ERR;
        }
        /* the 18th core is this one: its row is read here, with the same line shape the answer's rows use */
        dbg_tsoh2a_own_row(&own);
        put_tso_h2a_row(out, m->env.mbox->cfg.dbg_cpu, &own);
    }
#endif
    rc = dbg_mbox_post(&m->mb, m->env.mbox, e->cmd, arg, post_text, now,
                       (u64)timeout_ms * dbg_ticks_per_ms());
#ifdef CPUPERF_RAISE
    if (rc == -1 && e->cmd == DBG_CMD_CPUPERF_BIAS && m->env.mbox->el2_lat && (s64)arg[0] >= -100000 && (s64)arg[0] <= 100000) {
        /* the main core is the guest: the tick host takes the request (cpuperf_tick_hook) */
        __atomic_store_n(&m->env.mbox->cpuperf_bias_req, (s32)(s64)arg[0], __ATOMIC_RELAXED);
        __atomic_store_n(&m->env.mbox->cpuperf_bias_seq, m->env.mbox->cpuperf_bias_seq + 1, __ATOMIC_RELEASE);
        put(out, "cpuperf: bias %ld mC requested from the tick host (the main core is the guest)\n", (long)(s64)arg[0]);
        return MON_OK;
    }
#endif
    if (rc == -1) {
        put(out, "main core stage %s cannot serve %s\n", dbg_stage_name(m->env.mbox->main_stage),
            e->name);
        return MON_ERR;
    }
    if (rc < 0) {
        put(out, "mailbox busy\n");
        return MON_ERR;
    }
    m->launching = e->cmd == DBG_CMD_UEFI_LAUNCH;
    m->pending_cmd = e->cmd;
    return MON_PENDING;
}

void mon_init(struct dbg_mon *m, const struct dbg_mon_env *env)
{
    *m = (struct dbg_mon){.env = *env};
    m->ctx_seq = env->mbox->main_ctx_seq;
    m->ctx_at = dbg_now();
}

#ifdef OB_MON_READONLY
/* OB_MON_WRITES=0 (an installed object): the raw writes, the calls into RAM, the guard's and the fans' test knobs and the tests that stop the main core. The commands that bring the
 * machine back (sideload, reboot, altboot, boot auto, uefi launch) and every read stay. */
static bool mon_write_refused(int argc, char **argv)
{
    static const char *const no[] = {"payload run", "call", "test hang-main", "test fault-main", "cpuperf raise", "cpuperf apsc off", "cpuperf apsc on", "cpuperf unlatch", "cpuperf bias",
                                     "cpuperf gts", "cpuperf fans curve", "cpuperf fans hybrid", "cpuperf fans max", "el1probe reset", "rsmdart"};

    if (width_of(argv[0], "wr") || (argc > 2 && is(argv[0], "dcpx") && (is(argv[1], "latch") || is(argv[1], "irq") || is(argv[1], "panel"))))
        return true;
    for (u32 i = 0; i < sizeof no / sizeof no[0]; i++)
        if (words(no[i], argc, argv))
            return true;
    return false;
}
#endif

int mon_exec(struct dbg_mon *m, const char *line, struct dbg_mon_out *out, u64 now)
{
    char buf[LINE_BYTES], *argv[ARGV_MAX];
    u32 len = dbg_strlen(line), w;
    int argc;

    if (len >= sizeof buf)
        return bad_args(out);
    dbg_memmove(buf, line, len + 1);
    argc = tokenize(buf, argv);
    if (argc < 0)
        return bad_args(out);
    if (!argc)
        return cmd_help(out);
#ifdef OB_MON_READONLY
    if (mon_write_refused(argc, argv)) {
        put(out, "%s: refused: this image's monitor has no raw writes and no tests (OB_MON_WRITES=0); sideload a lab image\n", argv[0]);
        return MON_ERR;
    }
#endif

    for (u32 i = 0; i < sizeof mbox_cmds / sizeof mbox_cmds[0]; i++) {
        int n = words(mbox_cmds[i].name, argc, argv);

        if (n)
            return mbox_exec(m, &mbox_cmds[i], argc - n, argv + n, out, now);
    }
    if (is(argv[0], "help"))
        return cmd_help(out);
    if (is(argv[0], "info"))
        return cmd_info(m, out, now);
    if (is(argv[0], "ms"))
        return cmd_ms(m, argc, out, now);
    if (is(argv[0], "wait"))
        return cmd_wait(m, argc, argv, out, now);
    if (is(argv[0], "log") && argc > 1 && is(argv[1], "verbose"))
        return cmd_log_verbose(m, argc, argv, out);
    if (is(argv[0], "log"))
        return cmd_log(m, argc, argv, out);
    if (is(argv[0], "dbglog"))
        return cmd_dbglog(out);
    if (is(argv[0], "fb"))
        return cmd_fb(m, out);
    if (is(argv[0], "fbshot"))
        return cmd_fbshot(m, argc, argv, out);
    if (is(argv[0], "base"))
        return cmd_base(m, out);
    if (is(argv[0], "bootargs"))
        return cmd_bootargs(m, out);
    if (is(argv[0], "el2diag"))
        return cmd_el2diag(m, out);
    if (is(argv[0], "el2"))
        return cmd_el2(m, argc, argv, out);
    if (is(argv[0], "el2cpus"))
        return cmd_el2cpus(m, out);
    if (is(argv[0], "nvme"))
        return cmd_nvme(m, argc, argv, out);
    if (is(argv[0], "el2regs"))
        return cmd_el2regs(m, argc, argv, out);
    if (is(argv[0], "el2brk"))
        return cmd_el2brk(m, out);
    if (is(argv[0], "el2vgic"))
        return cmd_el2vgic(m, out);
    if (is(argv[0], "vgic"))
        return cmd_vgic(m, argc, argv, out);
    if (is(argv[0], "cpus"))
        return cmd_cpus(m, out);
    if (is(argv[0], "execpool"))
        return cmd_execpool(m, out);
    if ((w = width_of(argv[0], "rd")))
        return cmd_rd(w, argc, argv, out);
    if ((w = width_of(argv[0], "wr")))
        return cmd_wr(m, w, argc, argv, out);
    if (is(argv[0], "crc32"))
        return cmd_crc32(m, argc, argv, out);
#ifdef NATIVE_KIS
    if (is(argv[0], "native"))
        return cmd_native(m, argc, argv, out);
#endif
#ifdef RSM_DART_TEST
    if (is(argv[0], "rsmdart"))
        return cmd_rsmdart(m, argc, argv, out);
#endif
    if (argc >= 2 && is(argv[0], "sideload") && is(argv[1], "window"))
        return cmd_sideload_window(m, argc, out);
    if (is(argv[0], "kis"))
        return cmd_kis(m, argc, argv, out, now);
    if (is(argv[0], "usb"))
        return cmd_usb(m, argc, argv, out, now);
    if (is(argv[0], "input") && argc >= 2 && is(argv[1], "inject"))
        return cmd_inject(m, argc, argv, out);
#ifndef RELEASE
    if (is(argv[0], "obhid"))
        return cmd_obhid(m, argc, out);
#endif
    if (is(argv[0], "input"))
        return cmd_input(m, argc, argv, out, now);
    if (is(argv[0], "vxhci"))
        return cmd_vxhci(m, argc, argv, out);
#ifdef KD_VUART
    if (is(argv[0], "kd"))
        return cmd_kd(m, argc, argv, out);
#endif
    if (is(argv[0], "usbpt"))
        return cmd_usbpt(m, argc, argv, out);
#ifdef OB_DCPX
    if (is(argv[0], "dcpx"))
        return cmd_dcpx(argc, argv, out);
#endif
#ifdef TB_SVC_PWR
    if (is(argv[0], "tbsvc"))
        return cmd_tbsvc(argc, argv, out);
#endif
    if (is(argv[0], "fd"))
        return cmd_fd(m, argc, argv, out);
#ifdef WLAN_BOOT
    if (is(argv[0], "wlanpt"))
        return cmd_wlanpt(m, argc, argv, out);
#endif
#ifdef HWPROBE
    if (is(argv[0], "hwprobe"))
        return cmd_hwprobe(argc, argv, out);
    if (is(argv[0], "gpu")) { /* alias: `gpu ...` = `hwprobe gpu ...` */
        char *av[16];
        int k;

        if (argc > 14)
            return bad_args(out);
        av[0] = (char *)"hwprobe";
        av[1] = (char *)"gpu";
        for (k = 1; k < argc; k++)
            av[k + 1] = argv[k];
        return hwprobe_gpu(argc + 1, av, out);
    }
#endif
#if defined(PMP_M5B) && !defined(RELEASE)
    if (is(argv[0], "pmp-m5b"))
        return cmd_pmp_m5b(m, argc, argv, out, now);
    if (is(argv[0], "pmp-sram"))
        return cmd_pmp_sram(argc, argv, out);
#endif
#if defined(PMP_M5C) && !defined(RELEASE)
    if (is(argv[0], "pmp-m5c"))
        return cmd_pmp_m5c(m, argc, argv, out, now);
#endif
#ifdef AGX_PWRPROBE
    if (is(argv[0], "agxpwr"))
        return cmd_agxpwr(m, argc, out);
#endif
#ifdef SMC_TELEM
    if (is(argv[0], "power"))
        return cmd_power(m, argc, out, now);
#endif
#ifdef CPUPERF_GUARD
    if (is(argv[0], "cpuperf"))
        return cmd_cpuperf(m, argc, argv, out);
#endif
    if (is(argv[0], "prof"))
        return cmd_prof(m, argc, argv, out);
    if (is(argv[0], "wdt"))
        return cmd_wdt(m, out);
    if (is(argv[0], "reboot"))
        return cmd_reboot(m, argc, argv, out, now);
    put(out, "unknown command (monitor help)\n");
    return MON_ERR;
}

int mon_poll(struct dbg_mon *m, struct dbg_mon_out *out, u64 now)
{
    char text[sizeof ((struct dbg_mbox *)0)->rsp_text]; /* the whole reply, `sysregs` is over 1 KiB */
    s32 status;
    u64 ret[2];
    int rc;

    run_action(m, now);
    note_ctx(m, now);
    if (m->wait_what) { /* a `wait` is out: it ends on its milestone, a parked main core or its timeout */
        if ((s64)(now - m->wait_next) < 0 && (s64)(now - m->wait_until) < 0)
            return MON_PENDING;
        m->wait_next = now + WAIT_EVERY_MS * dbg_ticks_per_ms();
        rc = wait_check(m, out, now);
        if (rc != MON_PENDING)
            m->wait_what = WAIT_NONE;
        return rc;
    }
    if (!m->mb.outstanding)
        return MON_OK;
    rc = dbg_mbox_check(&m->mb, m->env.mbox, now, &status, ret, text, sizeof text);
    if (rc == 0)
        return MON_PENDING;
    if (rc < 0) {
        m->pending_cmd = 0;
        put(out, "main core not responding (stage %s, heartbeat age %u ms)\n",
            dbg_stage_name(m->env.mbox->main_stage), age_ms(now, m->env.stall->hb_changed_at));
        return MON_ERR;
    }
    put(out, "%s\n", text);
#ifdef AGX_FWBOOT
    /* the agxfw answer line is followed by the log text the main core wrote for this call: ret[0] its address, ret[1] its length
     * (agx_fwboot_hw.c); read guarded, cut to the reply's room */
    /* up to the last agxfw command: kern / recover / render / pwrsrc / dvfs carry log text too (pwrsrc's detail lines were lost before, hwq4-7a) */
    if (m->pending_cmd >= DBG_CMD_AGXFW_BOOT && m->pending_cmd <= DBG_CMD_AGXFW_RESTART && ret[0] && ret[1])
        agxfw_print_log(out, ret[0], ret[1]);
#endif
#ifdef TSO_GUEST
    /* the H2a status line is followed by the per-core D0 rows the answer's ret[0] points at */
    if (m->pending_cmd == DBG_CMD_TSOH2A && !status && ret[0])
        tsoh2a_print_rows(m, out, ret[0]);
#endif
    m->pending_cmd = 0;
    if (!status && m->launching && m->env.inline_mode)
        put(out, "DBG_INLINE: the link ends at the jump\n");
    return status ? MON_ERR : MON_OK;
}

/* The request of a command nobody waits for any more must not run later (an abandoned `uefi launch` would still fire): while the main core
 * has not taken it, it becomes a no-op. One it already took runs on, its reply is dropped. */
void mon_cancel(struct dbg_mon *m)
{
    volatile struct dbg_mbox *mb = m->env.mbox;

    if (m->mb.outstanding && mb && mb->req_seq == m->mb.outstanding)
        mb->req_cmd = DBG_CMD_NONE;
    dbg_mbox_cancel(&m->mb);
    m->wait_what = 0; /* a `wait` nobody listens to any more */
}
