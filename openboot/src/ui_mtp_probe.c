/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* P5 S1-S3: read-only probes of the MTP coprocessor / DockChannel. Driven one step at a time from the host
 * (a removed host tool, host request 0x2020) so a hang costs one step, not the whole run.
 *
 * The raw EL2 build installs MMU mappings and owns the DART directly.
 * Register reads are limited to registers that OpenBoot documents itself (src/asc.c,
 * host/openboot/hw/dockchannel.py). Never reads RX/TX data registers (reading pops the FIFO),
 * never writes a device register. Results also go to the Logs page.
 */

#include "ui.h"
#include "ui_mtp.h"
#include "utils.h"
#include "adt.h"
#include "dart.h"
#include "memory.h"
#include "pmgr.h"
#include "string.h"

#include "dapf.h"
#include "ui_mtfw.h"
#include "input_status.h"
#include "mtfw_load.h"
#include "mtfw_src.h"
#include "input_ring.h"
#include "sideload_rec.h"
#include "dbg/dbg_park.h"
#include "dbg/dbg_prepare.h"
#include "dbg/dbg_util.h"
#include "log_verbose.h"
#include "dbg/dbg_config.h" /* SMC_INIT_PROBE comes from build/dbg_cfg.h */
#ifdef SMC_INIT_PROBE
#include "ui_mtp_smc.h"
#endif

#define UI_STATIC static UI_BX

#define NOT_MAPPED 0xDEADBEEFDEADBEEFULL
#define VA_SMC_MBOX 0xB4000
#define VA_SMC_SRAM 0xB8000
#define VA_SMC_ASC 0xBC000
#define VA_PWM 0xC4000 /* slot 8: FPWM block pwm0 (keyboard backlight channel 0) */
#define PA_PWM0 0x505040000ULL
#define VA_PMGR_A 0xC8000 /* slot 9: PMGR group 0 page 0x280600000 (FAB0_PIOGW PS register at +0x1d8, read only) */
#define VA_PMGR_B 0xCC000 /* slot 10: PMGR group 1 page 0x280900000 (FAB8_SOC +0x288, SIO +0x290 read only; FPWM0 +0x2a8) */
#define PA_PMGR_A 0x280600000ULL
#define PA_PMGR_B 0x280900000ULL
#define VA_SMC_SHM 0xC0000 /* slot 7: the SMC shared-memory window page (DRAM inside the SMC firmware region) */
#define SMC_REGION_PA 0x28de00000ULL /* iop-smc-nub region-base */
#define SMC_REGION_SZ 0x140000ULL    /* iop-smc-nub region-size */

static dart_dev_t *raw_dart;

enum { VA_ASC = 0xA0000, VA_MBOX = 0xA4000, VA_DC_IRQ = 0xA8000, VA_DC_DATA = 0xAC000, VA_DC_CFG = 0xB0000 };

static u32 g_mapped; /* bit per VA slot */
static u32 g_hw_touched; /* the host (probe/DART steps) or the driver already did the mapping/DART setup: never repeat it */
#ifdef SMC_INIT_PROBE
/* Latched once by ui_mtp_smc_claim (boot core only, design.md section 21.3 item 7): from then on cpuperf owns the SMC mailbox and
 * af_start, smc_tick (the host SMC client a debug host started with debug-host control 0x400, which a non-EL1 launch that returns to the UI
 * keeps ticking through ui_mtp_tick), afe_tick, afe_finish, smc_ctl 0x400-0x40f and ui_mtp_wr slots 5 and 7 return at their top
 * without touching the SMC. */
static bool g_smc_taken;
#endif

UI_STATIC u64 to_pa(void *va)
{
    u64 addr = (u64)va, par;
    if (in_el2())
        asm volatile("at s1e2r, %1\n\tmrs %0, par_el1" : "=r"(par) : "r"(addr) : "memory");
    else
        asm volatile("at s1e1r, %1\n\tmrs %0, par_el1" : "=r"(par) : "r"(addr) : "memory");
    if (par & 1)
        return 0;
    return (par & 0x000ffffffffff000ULL) | (addr & 0x3fff);
}

UI_STATIC u32 rd32(u64 va)
{
    asm volatile("dsb sy" ::: "memory");
    u32 v = *(volatile u32 *)va;
    asm volatile("dsb sy" ::: "memory");
    return v;
}

UI_STATIC char *hex32(char *o, u32 v)
{
    *o++ = '0';
    *o++ = 'x';
    for (int s = 28; s >= 0; s -= 4)
        *o++ = "0123456789abcdef"[(v >> s) & 15];
    return o;
}

UI_STATIC char *cat(char *o, const char *s)
{
    while (*s)
        *o++ = *s++;
    return o;
}

/* Quiet mode (ui_mtp_set_quiet, one-way): the input core runs this driver on a second core while the guest runs, and EL2 must not print
 * then. Every printf goes through MPRINTF, every ui_log through dlog, and the one ui_event_push below is gated: tests/dbg_host/check_mtp_quiet.sh. */
static bool g_quiet;
#define MPRINTF(...) do { if (!g_quiet) printf(__VA_ARGS__); } while (0)
/* A normal successful boot prints milestones (mlog/dlog) and errors only. The per-event, periodic and per-message traces below are MVPRINTF: they print while
 * `log verbose mtp on` is set (log_verbose.h, a plain load of a global), and the bring-up's failure dumps (RTKit timeout, DIAG, crash log) print always. */
#define MVPRINTF(...) do { if (lv_on(LV_MTP)) MPRINTF(__VA_ARGS__); } while (0)

/* Every driver line also goes to the boot log (printf -> lifeline ring -> KIS console), not only to the UI Logs page. */
UI_STATIC void dlog(enum ui_level lv, const char *src, const char *msg)
{
    MPRINTF("%s: %s\n", src, msg);
    if (!g_quiet) ui_log(lv, src, msg);
}

UI_STATIC void mlog(enum ui_level lv, const char *msg)
{
    dlog(lv, "mtp", msg);
}

UI_STATIC u64 map_page(int slot, u64 va, u64 pa, const char *what)
{
    mmu_add_mapping(va, pa, 0x4000, MAIR_IDX_DEVICE_nGnRnE, PERM_RW);
    u64 r = 0;
    char m[80];
    char *o = cat(m, "step: MAP_PAGE ");
    o = cat(o, what);
    o = cat(o, r == 0 ? " ok" : " REFUSED");
    *o = 0;
    if (r != 0 || lv_on(LV_MTP)) /* a step that went as expected is not a line */
        mlog(r == 0 ? UIL_INFO : UIL_ERROR, m);
    if (r == 0)
        g_mapped |= 1u << slot;
    return r;
}

UI_STATIC u64 read2(int slot, u64 va, u32 off_a, u32 off_b, const char *la, const char *lb)
{
    if (!(g_mapped & (1u << slot))) {
        mlog(UIL_WARN, "read skipped: page not mapped");
        return NOT_MAPPED;
    }
    u32 a = rd32(va + off_a), b = rd32(va + off_b);
    char m[96];
    char *o = cat(m, la);
    *o++ = '=';
    o = hex32(o, a);
    *o++ = ' ';
    o = cat(o, lb);
    *o++ = '=';
    o = hex32(o, b);
    *o = 0;
    mlog(UIL_INFO, m);
    return (u64)a | ((u64)b << 32);
}

UI_BX u64 ui_mtp_probe(u32 step)
{
    switch (step) {
        case 1: return map_page(0, VA_ASC, 0x294600000ULL, "ASC regs");
        case 2: return read2(0, VA_ASC, 0x44, 0x48, "CPU_CONTROL", "CPU_STATUS");
        case 3: return map_page(1, VA_MBOX, MTP_MBOX_PA, "mailbox");
        case 4: return read2(1, VA_MBOX, 0x110, 0x114, "A2I_CONTROL", "I2A_CONTROL");
        case 5: return map_page(2, VA_DC_IRQ, 0x294b14000ULL, "DockChannel IRQ");
        case 6: return read2(2, VA_DC_IRQ, 0x0, 0x4, "IRQ_MASK", "IRQ_FLAG");
        case 7: return map_page(3, VA_DC_DATA, MTP_DC_DATA_PA, "DockChannel data");
        case 8: return read2(3, VA_DC_DATA, 0x14, 0x2c, "TX_FREE", "RX_COUNT"); /* never RX_8..RX_32 */
        case 9: return map_page(4, VA_DC_CFG, 0x294b30000ULL, "DockChannel config");
        case 10: return read2(4, VA_DC_CFG, 0x0, 0x4, "TX_THRESH", "RX_THRESH");
    }
    return NOT_MAPPED;
}

/* ---- S4: raw dart-mtp bring-up ---- */

#define DART_VM_BASE 0x10000004000ULL /* dart-mtp ADT vm-base */

#define POOL_PAGES 16 /* crashlog 2 + ioreport 1 + syslog 1 + oslog 2 + spare (16K DART pages) */
#define POOL_BYTES ((u64)POOL_PAGES * 0x4000)
/* The pool in use: it lies in the DBG region (DBG_MTP_OFF: the region is withheld from the guest, the heap and the new image's clear, so it survives a sideload; the IOP keeps
 * pointers into its log buffers and finds the same bytes at the same pages). There is no copy of it in the image's .bss (256 KiB that the WRITE link could not spare): a boot
 * without the region does not start the MTP (D_DART, FAILED 11). Set by D_POOL. */
static u8 *g_pp;

UI_STATIC void clean(const void *p, u64 len)
{
    for (u64 a = (u64)p & ~63ULL; a < (u64)p + len; a += 64)
        asm volatile("dc civac, %0" ::"r"(a) : "memory");
    asm volatile("dsb sy" ::: "memory");
}

struct mtp_segment_range {
    u64 pa;
    u64 iova;
    u32 pa32;
    u32 flags;
    u64 size_flags;
} PACKED;

UI_STATIC char *hex64(char *o, u64 v)
{
    *o++ = '0';
    *o++ = 'x';
    for (int s = 60; s >= 0; s -= 4)
        *o++ = "0123456789abcdef"[(v >> s) & 15];
    return o;
}

UI_STATIC int mtp_map_firmware(void)
{
    int node = adt_path_offset(adt, "/arm-io/mtp");
    u32 length = 0;
    const struct mtp_segment_range *ranges = adt_getprop(adt, node, "segment-ranges", &length);
    if (!ranges || !length || length % sizeof(*ranges) || length / sizeof(*ranges) > 8) {
        mlog(UIL_ERROR, "firmware: invalid segment-ranges property");
        return -1;
    }
    u32 count = length / sizeof(*ranges);
    for (u32 i = 0; i < count; i++) {
        u64 pa = ranges[i].pa;
        u64 iova = ranges[i].iova;
        u64 size = ranges[i].size_flags & 0xffffffff;
        /* merge segments that are contiguous in BOTH pa and iova */
        while (i + 1 < count && ranges[i + 1].pa == pa + size &&
               ranges[i + 1].iova == iova + size) {
            i++;
            size += ranges[i].size_flags & 0xffffffff;
        }
        if ((pa | iova) & (SZ_16K - 1)) {
            char m[112];
            char *o = cat(m, "firmware: skip unaligned range pa=");
            o = hex64(o, pa);
            o = cat(o, " iova=");
            o = hex64(o, iova);
            *o = 0;
            mlog(UIL_WARN, m);
            continue;
        }
        /* Segment sizes are not 16K-multiples (e.g. 0x55000+0x6c000+0x3000), so
         * dart_map(size) fails its alignment check.  Map page by page; the tail
         * page may collide with the next segment's slot (iova stays contiguous
         * while pa jumps) - in that case the tail is simply left unmapped.
         * Pages iBoot already mapped (kept tables) are skipped. */
        u64 off = 0;
        while (off < size) {
            u64 chunk = size - off;
            if (chunk > SZ_16K)
                chunk = SZ_16K;
            if (dart_translate_silent(raw_dart, iova + off) != NULL) {
                off += chunk;
                continue; /* already present (iBoot's table or a previous segment's tail) */
            }
            if (dart_map(raw_dart, iova + off, (void *)(pa + off), SZ_16K) < 0) {
                if (chunk < SZ_16K) {
                    char m[96];
                    char *o = cat(m, "firmware: tail unmapped iova=");
                    o = hex64(o, iova + off);
                    *o = 0;
                    mlog(UIL_WARN, m);
                    break;
                }
                char m[112];
                char *o = cat(m, "firmware: map failed pa=");
                o = hex64(o, pa + off);
                o = cat(o, " iova=");
                o = hex64(o, iova + off);
                *o = 0;
                mlog(UIL_ERROR, m);
                return -1;
            }
            off += chunk;
        }
    }
    return 0;
}

UI_STATIC u64 mtp_dart_map(u32 sid, u64 iova, u32 npages)
{
    if (npages == 0 || npages > POOL_PAGES)
        return 0xE2;
    if (sid != 0 || !raw_dart)
        return 0xE3;
    clean(g_pp, (u64)npages * 0x4000);
    if (dart_map(raw_dart, iova, g_pp, (u64)npages * 0x4000) < 0)
        return 0xE3;
    return to_pa(g_pp); /* PA of pool page 0, for host-side checks */
}

UI_STATIC __maybe_unused void log_hex(const char *what, u64 v)
{
    char m[64];
    char *o = cat(m, what);
    o = cat(o, " -> ");
    o = hex32(o, (u32)v);
    *o = 0;
    mlog(v ? UIL_WARN : UIL_INFO, m);
}

UI_STATIC u64 daif_isr(void)
{
    u64 daif, isr;
    asm volatile("mrs %0, daif" : "=r"(daif));
    asm volatile("mrs %0, isr_el1" : "=r"(isr));
    char m[48];
    char *o = cat(m, "DAIF=");
    o = hex32(o, (u32)daif);
    o = cat(o, " ISR=");
    o = hex32(o, (u32)isr);
    *o = 0;
    mlog(UIL_INFO, m);
    return (daif & 0xFFFFFFFFULL) | (isr << 32);
}

UI_BX u64 ui_mtp_step(u32 step, u64 a1, u64 a2, u64 a3)
{
    (void)a2;
    (void)a3;
    if ((step & 1 && step <= 9) || (step >= 11 && step <= 15))
        g_hw_touched = 1; /* map or DART-changing step */
    if (step <= 10)
        return ui_mtp_probe(step);
    switch (step) {
        case 16: /* mask Debug/SError/IRQ/FIQ, then report DAIF | ISR_EL1 << 32 (pending SError/IRQ/FIQ) */
            asm volatile("msr daifset, #0xf\n\tisb" ::: "memory");
            return daif_isr();
        case 17: return daif_isr();
        case 19: /* map the SMC shared-memory window page (PA from SMC_INITIALIZE) into slot 7; SMC firmware region only */
            if (a1 & 0x3fff || a1 < SMC_REGION_PA || a1 + 0x4000 > SMC_REGION_PA + SMC_REGION_SZ)
                return 0xE3;
            if (g_mapped & (1u << 7))
                return 0;
            return map_page(7, VA_SMC_SHM, a1, "SMC shmem");
        case 18: /* mask IRQ+FIQ only: SError stays unmasked so the global exception handler can catch it */
            asm volatile("msr daifset, #3\n\tisb" ::: "memory");
            return daif_isr();
    }
    return NOT_MAPPED;
}

/* ---- S5: allow-listed register access for the host-side RTKit/DockChannel driver (tools/ui_mtp_boot.py) ---- */


/* slots 5/6 = SMC mailbox / SMC SRAM (mapped by smc_ctl 0x400/0x404/0x405), host rd via P_RD, wr allow-listed below */
UI_STATIC u64 slot_va(u32 slot)
{
    static const u64 va[11] = {VA_ASC, VA_MBOX, VA_DC_IRQ, VA_DC_DATA, VA_DC_CFG, VA_SMC_MBOX, VA_SMC_SRAM, VA_SMC_SHM, VA_PWM, VA_PMGR_A, VA_PMGR_B};
    return slot < 11 && (g_mapped & (1u << slot)) ? va[slot] : 0;
}

UI_BX u64 ui_mtp_rd(u32 slot, u32 off, u32 size)
{
    u64 va = slot_va(slot);
    if (!va || off >= 0x4000 || (size != 4 && size != 8) || (off & (size - 1)))
        return NOT_MAPPED;
    asm volatile("dsb sy" ::: "memory");
    u64 v = size == 8 ? *(volatile u64 *)(va + off) : *(volatile u32 *)(va + off);
    asm volatile("dsb sy" ::: "memory");
    return v;
}

/* The only registers ever written: what macOS's own drivers write (CPU_CONTROL, mailbox send, DockChannel TX + thresholds).
 * Must match _WRITE_OK in tools/ui_mtp_boot.py. */
UI_STATIC bool write_ok(u32 slot, u32 off)
{
    switch (slot) {
        case 0: return off == 0x44;
        case 1: return off == 0x800 || off == 0x808;
        case 2: return off == 0x0 || off == 0x4;
        case 3: return off == 0x4 || off == 0x8 || off == 0xc || off == 0x10;
        case 4: return off == 0x0 || off == 0x4;
        case 5: return off == 0x800 || off == 0x808; /* SMC mailbox A2I_SEND0/SEND1: RTKit messages only */
        case 7: return off < 0x4000; /* SMC shared-memory window: key values for WRITE_KEY */
        case 10: return off == 0x2a8; /* PMGR: the PS register of FPWM0 only (read-modify-write, like ApplePMGR) */
        case 8: return off == 0x0 || off == 0x18 || off == 0x1c; /* PWM0: control, off cycles, on cycles (Asahi pwm-apple layout; checked against analysis/pwm) */
    }
    return false;
}

UI_BX u64 ui_mtp_wr(u32 slot, u32 off, u32 size, u64 val)
{
#ifdef SMC_INIT_PROBE
    if (g_smc_taken && (slot == 5 || slot == 7)) /* SMC mailbox and SMC window: cpuperf's after the claim */
        return 0xBAD0;
#endif
    u64 va = slot_va(slot);
    if (!va)
        return NOT_MAPPED;
    if (!write_ok(slot, off) || (size != 4 && size != 8) || (off & (size - 1)))
        return 0xBAD0;
    asm volatile("dsb sy" ::: "memory");
    if (size == 8)
        *(volatile u64 *)(va + off) = val;
    else
        *(volatile u32 *)(va + off) = (u32)val;
    asm volatile("dsb sy" ::: "memory");
    return 0;
}

/* ---- S6: the driver itself. A state machine run from ui_tick(), non-blocking except the 50 ms watch right after RUN; the
 * same bring-up order the host proved on the real M5: map pages -> DART (SID 0, ASC still
 * stopped) -> pool map -> start the ASC -> RTKit boot -> InitMsg for the keyboard -> DeviceEnable -> HID reports ->
 * ui_event_push. ---- */

#ifndef UI_MTP_AUTOSTART
#define UI_MTP_AUTOSTART 0 /* 1: begin ~5 s after the first ui_tick without a host (test images only) */
#endif
#define MTP_SID 0
#define MTP_POOL_PAGES 16
#define A2I_CTRL 0x110
#define I2A_CTRL 0x114
#define A2I_SEND0 0x800
#define A2I_SEND1 0x808
#define I2A_RECV0 0x830
#define I2A_RECV1 0x838
#define MBOX_EMPTY (1u << 17)
#define DC_TX_32 0x10
#define DC_TX_FREE 0x14
#define DC_RX_32 0x28
#define DC_RX_COUNT 0x2c

enum { D_OFF, D_HOLD, D_MAP, D_DART, D_POOL, D_START, D_RUN, D_FAIL };

static u8 g_dstate = D_OFF;
/* A sideloaded image: the previous image left the IOP in this SL_MTP_* state (ui_mtp_inherit) */
static u32 g_inherit_mtp, g_inherit_abi, g_inherit_st_off, g_inherit_st_size, g_st_len;
static bool g_inherited, g_inherit_pool, g_dart_arena_ok;
/* The last RTKit mailbox messages each way and how many came, for the failure line on screen (mtp_diag) */
static u32 g_last_rx_ep, g_last_tx_ep, g_rx_count, g_tx_count;
static u64 g_last_rx, g_last_tx;
static u32 g_t_start, g_seq, g_fail_what, g_desync, g_events, g_t_counts, g_counts;
static struct mtp_rtkit g_rk;
static struct mtp_dc g_dc;
static bool g_touch_5a; /* this board's trackpad sends 0x5a frames (ui_mtp_set_touch_5a) */
static u64 g_kbd_ready_ticks; /* get_ticks() when "built-in keyboard ready" was logged, 0 before */
static u8 g_rx[MTP_MAX_PAYLOAD + 16] __attribute__((aligned(8)));
/* The input status page (raw report rings, driver state, firmware verdict): written by this driver, read by the debug monitor. */
static struct input_status g_in;

UI_STATIC const char *mtp_adopt(u32 now_ms);
UI_STATIC bool mtp_state_save(u32 now_ms, u32 *len);

UI_STATIC void w32(u64 va, u32 v)
{
    asm volatile("dsb sy" ::: "memory");
    *(volatile u32 *)va = v;
    asm volatile("dsb sy" ::: "memory");
}

UI_STATIC void w64(u64 va, u64 v)
{
    asm volatile("dsb sy" ::: "memory");
    *(volatile u64 *)va = v;
    asm volatile("dsb sy" ::: "memory");
}

UI_STATIC u64 r64(u64 va)
{
    asm volatile("dsb sy" ::: "memory");
    u64 v = *(volatile u64 *)va;
    asm volatile("dsb sy" ::: "memory");
    return v;
}

enum { TP_OFF, TP_AFE, TP_WATCH, TP_DONE, TP_GIVEUP };
static u8 g_tp;
UI_STATIC void tp_finish(u32 load);

/* A driver failure also ends the trackpad bring-up while it is still running: the load line is printed at once.
 * Every caller runs after ui_mtp_tick's input_status_init, so the page is set up and the result is not erased. */
UI_STATIC void mtp_diag(u32 what, const char *msg);

UI_STATIC void drv_fail(u32 what, const char *msg)
{
    dart_table_arena(NULL, 0); /* a failed bring-up must not leave the arena set for another DART */
    g_dstate = D_FAIL;
    g_fail_what = what;
    mlog(UIL_ERROR, msg);
    mtp_diag(what, msg);
    if (g_tp != TP_DONE && g_tp != TP_GIVEUP)
        tp_finish(INPUT_LOAD_DRIVER_FAILED);
}

UI_STATIC void asc_state(const char *when, bool force)
{
    if (force || lv_on(LV_MTP))
        MPRINTF("mtp: asc %s: CPU_CONTROL %x CPU_STATUS %x A2I_CTRL %x I2A_CTRL %x\n", when, rd32(VA_ASC + 0x44),
           rd32(VA_ASC + 0x48), rd32(VA_MBOX + A2I_CTRL), rd32(VA_MBOX + I2A_CTRL));
}

static u32 g_ctl = ~0u, g_st = ~0u, g_e0 = ~0u, g_e2 = ~0u;
static struct mtp_budget g_asc_budget, g_counts_budget;
static u64 g_dart_base; /* set by mtp_dart_dump once the SID 0 block at +0x8000 is known to exist */

/* CPU_CONTROL, CPU_STATUS and the SID 0 words at dart-mtp +0x8000/+0x8008: every change until RTKit is up. After that the
 * running IOP toggles CPU_STATUS between 4c, 4d, 6c and 6d on its own and the console feeds the 64 KiB lifeline ring, so only
 * a CPU_CONTROL change or an odd CPU_STATUS is printed (16 lines, then one a minute) and the dart-mtp words are not read any
 * more. The ASC kext never reads CPU_STATUS; iBoot leaves the halted IOP at 0x6a. Returns true when it printed a line. */
UI_STATIC bool asc_watch(u32 t, const char *unit)
{
    u32 c = rd32(VA_ASC + 0x44), s = rd32(VA_ASC + 0x48);
    if (g_rk.booted) {
        if (!mtp_asc_notable(g_ctl, g_st, c, s)) {
            g_st = s;
            return false;
        }
        if (!mtp_budget_take(&g_asc_budget, t, 16, 60000))
            return false;
        g_ctl = c;
        g_st = s;
        MVPRINTF("mtp: asc +%u %s: CPU_CONTROL %x CPU_STATUS %x\n", t, unit, c, s);
        return true;
    }
    u64 b = g_dart_base + 0x8000 + 0x40 * MTP_SID;
    u32 e0 = g_dart_base ? read32(b) : 0, e2 = g_dart_base ? read32(b + 0x8) : 0;
    if (c != g_ctl || s != g_st || e0 != g_e0 || e2 != g_e2) {
        g_ctl = c;
        g_st = s;
        g_e0 = e0;
        g_e2 = e2;
        MVPRINTF("mtp: asc +%u %s: CPU_CONTROL %x CPU_STATUS %x, dart-mtp +8000 %x +8008 %x\n", t, unit, c, s, e0, e2);
        return true;
    }
    return false;
}

UI_STATIC int adt_reg(const char *path, int idx, u64 *base, u64 *size)
{
    int p[8];
    if (adt_path_offset_trace(adt, path, p) < 0)
        return -1;
    return adt_get_reg(adt, p, "reg", idx, base, size);
}

/* dart-mtp registers as the observation names them (AppleT8110DART): version 0x8, WRITE_DISABLE 0x200, WRITE_DISABLE_LOCK 0x208,
 * SID_VALID 0xc00, SID_CONFIG 0x1000 + 4 * sid, TTBR 0x1400 + 4 * sid. The SID's block at 0x8000 + 0x40 * sid (version
 * 0x202 on) is the error block in _dartCaptureRegs, but after RUN, in the runs that stalled (no DAPF), its +0x8 word held
 * 0x28830c000, the start of dapf-instance-0 record 0: printed as plain words. */
UI_STATIC void mtp_dart_dump(const char *when, bool force)
{
    u64 base, size;
    if (adt_reg("/arm-io/dart-mtp", 0, &base, &size) < 0) {
        MPRINTF("mtp: dart-mtp %s: no reg in the ADT\n", when);
        return;
    }
    u32 ver = read32(base + 0x8);
    if (force || lv_on(LV_MTP))
        MPRINTF("mtp: dart-mtp %s: base %lx size %lx version %x WRITE_DISABLE %x LOCK %x SID_VALID0 %x SID_CONFIG %x TTBR %x\n",
           when, base, size, ver, read32(base + 0x200), read32(base + 0x208), read32(base + 0xc00),
           read32(base + 0x1000 + 4 * MTP_SID), read32(base + 0x1400 + 4 * MTP_SID));
    u64 b = base + 0x8000 + 0x40 * MTP_SID;
    if ((ver & 0xffff) < 0x202 || b + 0x40 > base + size)
        return;
    g_dart_base = base;
    if (force || lv_on(LV_MTP))
        MPRINTF("mtp: dart-mtp %s: EXCEPTION0 %x, +%x: %x %x %x%08x %x%08x %x\n", when, read32(base + 0x4000),
           (u32)(b - base), read32(b), read32(b + 0x4), read32(b + 0xc), read32(b + 0x8), read32(b + 0x14),
           read32(b + 0x10), read32(b + 0x20));
}

/* Both senders refuse to write when the queue stays full: a lost RTKit message or a half frame is worse than stopping. */
UI_STATIC bool mbox_send(u32 ep, u64 msg)
{
    u32 spin = 0;
    while ((rd32(VA_MBOX + A2I_CTRL) & (1u << 16)) && spin++ < 64) /* FULL */
        ;
    if (spin >= 64)
        return false;
    if (!g_rk.booted) /* RTKit traffic up to boot complete */
        MVPRINTF("mtp: tx ep %u %lx\n", ep, msg);
    g_last_tx_ep = ep;
    g_last_tx = msg;
    g_tx_count++;
    w64(VA_MBOX + A2I_SEND0, msg);
    w64(VA_MBOX + A2I_SEND1, ep);
    return true;
}

UI_STATIC bool dc_send(const u8 *buf, u32 len)
{
    for (u32 i = 0; i < len; i += 4) {
        u32 spin = 0;
        while (rd32(VA_DC_DATA + DC_TX_FREE) < 4 && spin++ < 64)
            ;
        if (spin >= 64)
            return false;
        w32(VA_DC_DATA + DC_TX_32, (u32)buf[i] | ((u32)buf[i + 1] << 8) | ((u32)buf[i + 2] << 16) | ((u32)buf[i + 3] << 24));
    }
    return true;
}

/* Stream bytes out of the RX FIFO a word at a time, waiting for each word (the FIFO is only 2 KB, a whole frame may not fit).
 * dst == 0 discards. false = the FIFO ran dry mid-frame (resync needed). */
UI_STATIC bool dc_read(u8 *dst, u32 bytes)
{
    for (u32 i = 0; i < bytes; i += 4) {
        u32 spin = 0;
        while (rd32(VA_DC_DATA + DC_RX_COUNT) < 4 && spin++ < 64)
            ;
        if (spin >= 64)
            return false;
        u32 w = rd32(VA_DC_DATA + DC_RX_32);
        if (dst) {
            dst[i] = (u8)w; dst[i + 1] = (u8)(w >> 8); dst[i + 2] = (u8)(w >> 16); dst[i + 3] = (u8)(w >> 24);
        }
    }
    return true;
}

UI_STATIC void dc_resync(const char *why)
{
    g_in.desync++;
    for (u32 i = 0; i < 64 && rd32(VA_DC_DATA + DC_RX_COUNT) >= 4; i++) /* bounded work per UI tick */
        (void)rd32(VA_DC_DATA + DC_RX_32);
    if (++g_desync <= 3)
        mlog(UIL_WARN, why);
    if (g_desync >= 8)
        drv_fail(5, "driver: dockchannel keeps desyncing");
}

void ui_mtp_set_touch_5a(void) { g_touch_5a = true; }

UI_STATIC void drv_frames(void)
{
    u32 rx = rd32(VA_DC_DATA + DC_RX_COUNT); /* read once per call, kept as the high-water mark of the 2 KB FIFO */
    if (rx > g_in.rx_max)
        g_in.rx_max = rx;
    for (int n = 0; n < 2 && g_dstate == D_RUN && (n ? rd32(VA_DC_DATA + DC_RX_COUNT) : rx) >= 8; n++) {
        struct mtp_frame f;
        if (!dc_read(g_rx, 8))
            return dc_resync("dockchannel header truncated");
        int rc = mtp_frame_hdr(g_rx, &f);
        if (rc == -1)
            return dc_resync("dockchannel desync");
        u32 padded = (f.size + 3) & ~3u;
        if (rc == -2) { /* oversize: swallow payload + checksum to stay in sync (bounded by the 16-bit size field) */
            g_in.ignored++; /* an oversize frame never reaches input_capture: counted here, in the same counter as the iface drops */
            if (!dc_read(0, padded + 4))
                return dc_resync("dockchannel oversize frame truncated");
            continue;
        }
        u8 cs[4];
        if (!dc_read(g_rx + 8, padded) || !dc_read(cs, 4))
            return dc_resync("dockchannel frame truncated");
        u32 want = (u32)cs[0] | ((u32)cs[1] << 8) | ((u32)cs[2] << 16) | ((u32)cs[3] << 24);
        if (mtp_csum(g_rx, 8 + padded) != want) {
            g_in.bad_csum++;
            mlog(UIL_WARN, "dockchannel bad checksum");
            continue;
        }
        g_desync = 0;
        struct ui_event ev[6];
        u32 nev = 0;
        g_dc.now_ms = ui_clock_ms();
        g_in.frames++;
        if (g_touch_5a)
            f.size = mtp_touch_fix(f.iface, g_rx + 8, f.size, sizeof(g_rx) - 8); /* the M5 Max's touch format -> the M5 Pro's */
        input_capture(&g_in, f.iface, g_rx + 8, f.size, g_dc.now_ms); /* the raw message, before the decoder sees it */
        u32 act = mtp_dc_rx(&g_dc, f.iface, g_rx + 8, f.size, ev, 6, &nev);
        for (u32 i = 0; i < nev; i++) {
            if (g_events++ < 64)
                MVPRINTF("mtp: event type %u key %u mods %x dx %d dy %d buttons %x\n", ev[i].type, ev[i].key, ev[i].mods,
                       ev[i].dx, ev[i].dy, ev[i].buttons);
            if (!g_quiet) ui_event_push(&ev[i]);
        }
        u8 tx[24];
        if (act & MTP_ACT_ENABLE_KBD) {
            mlog(UIL_INFO, "keyboard announced; enabling");
            if (!dc_send(tx, mtp_build_enable(tx, g_seq++, MTP_KEYBOARD)))
                return drv_fail(6, "driver: dockchannel TX stuck");
        }
        if (act & MTP_ACT_ENABLE_TOUCH) {
            mlog(UIL_INFO, "multi-touch announced; enabling (raw capture)");
            if (!dc_send(tx, mtp_build_enable(tx, g_seq++, MTP_TOUCH)))
                return drv_fail(6, "driver: dockchannel TX stuck");
        }
        if (g_dc.touch_new && g_dc.touch_reports <= 12) { /* first reports as hex, to learn the real layout */
            char m[146];
            char *o = cat(m, "touch report: ");
            for (u32 i = 0; i < 40 && i < g_dc.touch_len; i++) {
                *o++ = "0123456789abcdef"[g_dc.touch_raw[i] >> 4];
                *o++ = "0123456789abcdef"[g_dc.touch_raw[i] & 15];
            }
            *o = 0;
            if (lv_on(LV_MTP)) /* the layout probe of the first reports: a trace, not a milestone */
                mlog(UIL_DEBUG, m);
        }
        g_dc.touch_new = 0;
        if (g_dc.kbd_ready == 1) {
            g_dc.kbd_ready = 2; /* log once */
            g_kbd_ready_ticks = get_ticks() | 1; /* never 0 once set */
            mlog(UIL_INFO, "built-in keyboard ready");
        }
    }
}

/* The failure of the MTP coprocessor's bring-up, said on screen in the diagnostics band (ui.h) and on the console: which coprocessor, ASC CPU_CONTROL and CPU_STATUS now, whether
 * HELLO came, the last mailbox message each way, whether the IOP was found running at the start (a sideloaded image) and what the handover record says. Not from the input core. */
UI_STATIC const char *mtp_rec_short(void)
{
    return !g_inherited                      ? "none"
           : g_inherit_mtp == SL_MTP_NOT_RUN ? "never started"
           : g_inherit_mtp == SL_MTP_LIVE    ? "live"
           : g_inherit_mtp == SL_MTP_QUIESCED ? "quiesced"
           : g_inherit_mtp == SL_MTP_AP_ONLY ? "AP acked only"
                                             : "no IOP ack";
}

UI_STATIC void mtp_diag(u32 what, const char *msg)
{
    char t[UI_DIAG_LEN];

    if (g_quiet)
        return;
    dbg_snprintf(t, sizeof t,
                 "MTP (ASC /arm-io/mtp) FAILED %u: %s | CTRL %x STAT %x hello %u | rx ep%u %lx (%u) tx ep%u %lx (%u) | rec %s",
                 what, msg, rd32(VA_ASC + 0x44), rd32(VA_ASC + 0x48), g_rk.hello, g_last_rx_ep, g_last_rx, g_rx_count, g_last_tx_ep, g_last_tx, g_tx_count,
                 mtp_rec_short());
    MPRINTF("mtp: DIAG %s\n", t);
    ui_diag_set(3, t);
}

/* HID traffic, every 2 s while it changes: 16 lines, then one a minute (the ring must keep the boot log) */
UI_STATIC void dc_counts(u32 now_ms)
{
    u32 sum = g_dc.reports + g_dc.touch_reports + g_dc.oth_n + g_dc.gpio_reqs + g_dc.acks;
    if (now_ms - g_t_counts < 2000 || sum == g_counts)
        return;
    if (!mtp_budget_take(&g_counts_budget, now_ms, 16, 60000))
        return;
    g_t_counts = now_ms;
    g_counts = sum;
    MVPRINTF("mtp: hid: keyboard reports %u touch reports %u other %u gpio %u acks %u frames if0 %u if1 %u if2 %u\n",
           g_dc.reports, g_dc.touch_reports, g_dc.oth_n, g_dc.gpio_reqs, g_dc.acks, g_dc.ifcnt[0], g_dc.ifcnt[1],
           g_dc.ifcnt[2]);
}

/* The IOP's crash report (ui_mtp.h, crashed): the log lies in the pool, a 32-byte header {type 'CLHE', ver, total_size, flags, 16 bytes} and then entries {type, pad, flags, len,
 * payload} up to the closing CLHE (m1n1 rtkit_crashed, crash.py). The four-character types are stored byte-reversed ('CLHE' reads "EHLC" in memory, hardware run sl-c26: the first
 * version compared them the wrong way round), so a type is the big-endian value of its characters. Printed: the first 0x400 bytes as words (a safety net, before anything is parsed),
 * then the strings (Cstr, Cver), the mailbox history (Cmbx, from payload+28: endpoint, message, time, 24 bytes each) and the payload of every entry as 64-bit words, six to a line
 * (`crash <type> <offset in the entry>: ...`, all-zero lines left out): Crg8 has x0..x30 from entry offset 24, sp 272, pc 280, psr 288, far 832, esr 848; Ccst the call stack. The first Cstr is the failure line on the screen. */
#define FCC(a, b, c, d) ((u32)(a) << 24 | (u32)(b) << 16 | (u32)(c) << 8 | (u32)(d))

UI_STATIC u64 u64_at(const u8 *p)
{
    u64 v;

    memcpy(&v, p, 8);
    return v;
}

UI_STATIC void crash_words(const char *t, const u8 *e, u32 len, u32 o, u32 cnt)
{
    for (u32 i = 0; i < cnt; i += 6, o += 48) {
        u64 w[6] = {0}, any = 0;

        for (u32 j = 0; j < 6; j++)
            if (i + j < cnt && o + 8 * j + 8 <= len)
                any |= w[j] = u64_at(e + o + 8 * j);
        if (any)
            MPRINTF("crash %s %x: %lx %lx %lx %lx %lx %lx\n", t, o, w[0], w[1], w[2], w[3], w[4], w[5]);
    }
}

UI_STATIC void mtp_crashed(u64 m)
{
    static char msg[80];
    u64 iova = m & ((1ULL << 44) - 1), size = ((m >> 44) & 0xFF) * 0x1000;
    const u8 *p = g_pp;
    u32 pos = 32, len = 0, type, total;

    msg[0] = 0;
    if (iova < DART_VM_BASE || iova - DART_VM_BASE + size > POOL_BYTES)
        size = 0;
    else
        p += iova - DART_VM_BASE;
    MPRINTF("mtp: IOP CRASH, report %lx, log at IOVA %lx:\n", m, iova);
    clean(p, size);
    for (u32 o = 0; o < 0x400 && o + 4 <= size; o += 64) { /* the safety net: 16 words a line */
        char l[16 * 9 + 1];
        u32 k = 0;

        for (u32 j = 0; j < 16 && o + 4 * j + 4 <= size; j++) {
            u32 v;

            memcpy(&v, p + o + 4 * j, 4);
            for (int sh = 28; sh >= 0; sh -= 4)
                l[k++] = "0123456789abcdef"[(v >> sh) & 15];
            l[k++] = ' ';
        }
        l[k] = 0;
        MPRINTF("crash +%x %s\n", o, l);
    }
    memcpy(&type, p, 4);
    memcpy(&total, p + 8, 4);
    if (size < 48 || type != FCC('C', 'L', 'H', 'E'))
        size = 0;
    else if (total >= 48 && total < size)
        size = total;
    for (u32 n = 0; n < 48 && pos + 16 <= size; n++, pos += len) {
        const u8 *e = p + pos;
        char t[5] = {e[3], e[2], e[1], e[0], 0}, s[96];

        memcpy(&type, e, 4);
        memcpy(&len, e + 12, 4);
        if (type == FCC('C', 'L', 'H', 'E') || len < 16 || pos + len > size)
            break;
        if (type == FCC('C', 's', 't', 'r') || type == FCC('C', 'v', 'e', 'r')) {
            u32 o = type == FCC('C', 'v', 'e', 'r') ? 32 : 20, i = 0;

            for (; o + i < len && i < sizeof s - 1 && e[o + i]; i++)
                s[i] = e[o + i];
            s[i] = 0;
            MPRINTF("crash %s: %s\n", t, s);
            if (type == FCC('C', 's', 't', 'r') && !msg[0])
                dbg_snprintf(msg, sizeof msg, "IOP crashed: %s", s);
        } else {
            if (type == FCC('C', 'm', 'b', 'x'))
                for (u32 o = 44; o + 24 <= len; o += 24) {
                    u32 ts;

                    memcpy(&ts, e + o + 16, 4);
                    MPRINTF("crash mbx %lx %lx %x\n", u64_at(e + o), u64_at(e + o + 8), ts);
                }
            crash_words(t, e, len, 16, type == FCC('C', 'r', 'g', '8') ? 128 : type == FCC('C', 'c', 's', 't') ? 32 : type == FCC('C', 'm', 'b', 'x') ? 4 : 16);
        }
    }
    drv_fail(8, msg[0] ? msg : "IOP crashed");
}

UI_STATIC void drv_mailbox(void)
{
    for (int n = 0; n < 2 && g_dstate == D_RUN && !(rd32(VA_MBOX + I2A_CTRL) & MBOX_EMPTY); n++) {
        u64 m = r64(VA_MBOX + I2A_RECV0);
        u32 ep = (u32)(r64(VA_MBOX + I2A_RECV1) & 0xFF);
        g_last_rx_ep = ep;
        g_last_rx = m;
        g_rx_count++;
        if (!g_rk.booted)
            MVPRINTF("mtp: rx ep %u %lx\n", ep, m);
        struct mtp_msg out[MTP_MAX_OUT];
        u32 cnt = mtp_rtkit_handle(&g_rk, ep, m, out);
        if (g_rk.crashed)
            return mtp_crashed(g_rk.crash_msg);
        for (u32 i = 0; i < cnt; i++)
            if (!mbox_send(out[i].ep, out[i].msg))
                return drv_fail(4, "driver: mailbox send stuck");
        if (g_rk.pool_fail)
            return drv_fail(3, "driver: pool exhausted");
        if (g_rk.booted == 1) {
            g_rk.booted = 2;
            mlog(UIL_INFO, "RTKit boot complete");
        }
    }
}

UI_STATIC void drv_step(u32 now_ms)
{
    switch (g_dstate) {
        case D_OFF:
            /* no delay: the UI is up (we are in its tick), the hardware is not touched by anything else */
            if (g_hw_touched) {
                g_dstate = D_HOLD;
                mlog(UIL_WARN, "driver: host already set up MTP hardware; not starting");
            } else {
                g_dstate = D_MAP;
            }
            return;
        case D_MAP: {
            u64 r = 0;
            if (!(g_mapped & 1u))
                r |= map_page(0, VA_ASC, 0x294600000ULL, "ASC regs");
            if (!(g_mapped & 2u))
                r |= map_page(1, VA_MBOX, MTP_MBOX_PA, "mailbox");
            if (!(g_mapped & 8u))
                r |= map_page(3, VA_DC_DATA, MTP_DC_DATA_PA, "DockChannel data");
            if (r)
                return drv_fail(1, "driver: MAP_PAGE refused");
            g_hw_touched = 1;
            asc_state("as iBoot left it", false);
            mtp_dart_dump("as iBoot left it", false);
            g_dstate = D_DART;
            return;
        }
        case D_DART: {
            /* iBoot leaves dart-mtp SID 0 invalid (TTBR 0): dart_init_adt builds the tables and mtp_map_firmware maps the
             * firmware segments. dart-mtp has no clock/power gates (always on). */
            if (!dbg_region_accepted) /* the pool and the tables have no other place; nothing of the hardware is touched yet */
                return drv_fail(11, "driver: no DBG region for the MTP pool, MTP not started");
            dart_table_arena((void *)(DBG_REGION_BASE + DBG_MTP_DART_OFF), DBG_MTP_DART_SIZE); /* the tables go where a sideloaded image finds them again */
            raw_dart = dart_init_adt("/arm-io/dart-mtp", 0, MTP_SID, true);
            if (!raw_dart)
                return drv_fail(2, "driver: cannot initialize raw dart-mtp");
            dart_enable_translation(raw_dart);
            mlog(UIL_INFO, "driver: dart-mtp enabled (sid 0)");
            mtp_dart_dump("after programming", false);
            /* iBoot leaves the dart-mtp DAPF windows unprogrammed, and without them the IOP stalls before RTKit; m1n1 writes
             * them from the ADT before it starts Linux (kboot_boot -> dapf_init_all) */
            if (dapf_init("/arm-io/dart-mtp", 1) < 0)
                return drv_fail(2, "driver: cannot program the dart-mtp DAPF windows");
            mlog(UIL_INFO, "driver: dart-mtp DAPF windows programmed from the ADT");
            g_dstate = D_POOL;
            return;
        }
        case D_POOL: {
            if (mtp_map_firmware() < 0)
                return drv_fail(2, "driver: cannot map preloaded MTP firmware");
            g_pp = (u8 *)(DBG_REGION_BASE + DBG_MTP_OFF); /* the DBG region, which a sideload leaves alone; zeroed for a session started here */
            memset(g_pp, 0, POOL_BYTES);
            MVPRINTF("mtp: pool at 0x%lx (DBG region)\n", (u64)g_pp);
            u64 pa = mtp_dart_map(MTP_SID, DART_VM_BASE, MTP_POOL_PAGES); /* PA of pool page 0 */
            if (pa == 0xE1 || pa == 0xE2 || pa == 0xE3 || !pa)
                return drv_fail(2, "driver: pool page has no PA");
            g_dart_arena_ok = !dart_table_fallbacks(); /* every table in the DBG region: the session can be left running */
            clean((void *)(DBG_REGION_BASE + DBG_MTP_DART_OFF), DBG_MTP_DART_SIZE);
            dart_table_arena(NULL, 0);
            mtp_rtkit_init(&g_rk, DART_VM_BASE, MTP_POOL_PAGES);
            g_dc.kbd_init = g_dc.enable_sent = g_dc.kbd_ready = g_dc.reports = g_dc.gpio_reqs = g_dc.acks = 0;
            g_dc.touch_enable_sent = g_dc.touch_ready = g_dc.touch_reports = g_dc.touch_new = g_dc.touch_len = g_dc.trace_n = 0;
            g_dc.t_mode = g_dc.t_ax = g_dc.t_ay = g_dc.t_remx = g_dc.t_remy = g_dc.t_buttons = 0;
            g_dc.oth_n = g_dc.oth_len = 0;
            for (int i = 0; i < 8; i++)
                g_dc.prev[i] = 0;
            mlog(UIL_INFO, "driver: pool mapped");
            g_dstate = D_START;
            return;
        }
        case D_START: {
            /* m1n1 asc_cpu_start() and Asahi's rtkit-helper just set RUN: never stop the IOP first - a stopped IOP does not restart without a power cycle (same lesson as the SMP cores). */
            /* An IOP that already runs was started by the image that sideloaded this one, and no state block of it was adopted (D_ADOPT): its RTKit session, buffers and DART tables
             * belong to a driver that is gone. Restarting its handshake crashes it (hardware runs sl-c15 to sl-c29), so it is not touched: the screen says why, input stays dead. */
            if (rd32(VA_ASC + 0x44) & 0x10)
                return drv_fail(10, "IOP already running, no state block to adopt (the previous image's record: see rec)");
            w32(VA_ASC + 0x44, 0x10); /* CPU_CONTROL.RUN */
            g_t_start = now_ms ? now_ms : 1;
            if (!mbox_send(0, (6ULL << 52) | 0x220)) /* IOP_PWR_STATE, as m1n1's rtkit_boot() sends it first */
                return drv_fail(4, "driver: mailbox send stuck");
            mlog(UIL_INFO, "driver: ASC started");
            /* 50 ms of blocking watch, as proven (HELLO comes about 60 ms after RUN); at most 16 lines, whatever the IOP toggles */
            u64 deadline = timeout_calculate(50000), t0 = get_ticks();
            for (u32 lines = 0; !timeout_expired(deadline);) {
                if (lines < 16 && asc_watch((u32)ticks_to_usecs(get_ticks() - t0), "us"))
                    lines++;
                udelay(100);
            }
            g_dstate = D_RUN;
            return;
        }
        case D_RUN:
            asc_watch(now_ms - g_t_start, "ms");
            drv_mailbox();
            if (g_dstate == D_RUN && g_rk.booted) {
                drv_frames();
                dc_counts(now_ms);
            } else if (g_dstate == D_RUN && now_ms - g_t_start > 8000) {
                asc_state("at the RTKit timeout", true);
                mtp_dart_dump("at the RTKit timeout", true);
                drv_fail(7, "driver: RTKit boot timed out");
            }
            return;
        default:
            return;
    }
}

static struct mtfw_sel g_mtfw; /* the image the load uploads: the slot's, or the embedded blob (mtfw_select) */
static u8 g_tp_try;
static u32 g_tp_t;
static u64 g_tp_iova;
_Static_assert(D_RUN == MTP_D_RUN && D_FAIL == MTP_D_FAIL && D_HOLD == MTP_D_HOLD && TP_DONE == MTP_TP_DONE && TP_GIVEUP == MTP_TP_GIVEUP,
               "input_status.h mirrors the driver states");

/* The one terminal transition of the trackpad bring-up: the state, the load verdict in the page and the console line a hardware gate reads. */
UI_STATIC void tp_finish(u32 load)
{
    g_tp = load == INPUT_LOAD_OK ? TP_DONE : TP_GIVEUP;
    g_in.load = load;
    g_in.tp_state = g_tp;
    if (load == INPUT_LOAD_OK)
        MPRINTF("mtfw: load ok src=%s (%u touch reports, %u ms after upload)\n", mtfw_src_name(g_mtfw.src), g_dc.touch_reports, ui_clock_ms() - g_tp_t);
    else
        MPRINTF("mtfw: load FAILED (%s)\n", input_load_name(load));
}

UI_STATIC void smc_tick(u32 now_ms);
UI_STATIC void afe_tick(u32 now_ms);
UI_STATIC void tp_tick(u32 now_ms);
UI_STATIC void kbl_tick(u32 now_ms);

UI_STATIC void input_mirror(void)
{
    g_in.mtp_state = g_dstate;
    g_in.tp_state = g_tp;
    g_in.kbd_ready = g_dc.kbd_ready ? 1 : 0;
}

UI_BX void ui_mtp_tick(u32 now_ms)
{
    static bool inited;
    if (!inited) {
        inited = true;
#ifdef OB_RELEASE_PROFILE
        /* the release profile carries no trackpad firmware (installer plan 5.1): the slot's blob or none, never an embedded fallback */
        mtfw_select(&g_mtfw, mtfw_slot_view(), NULL, 0, 0);
#else
        mtfw_select(&g_mtfw, mtfw_slot_view(), ui_mtfw_blob, ui_mtfw_blob_len, ui_mtfw_blob_crc32);
#endif
        if (g_mtfw.rejected)
            MPRINTF("mtfw: slot blob rejected %s\n", g_mtfw.rejected); /* never loaded; any embedded blob below is what stays */
#ifdef OB_RELEASE_PROFILE
        u32 v = g_mtfw.src == MTFW_SRC_SLOT ? MTFW_OK : MTFW_NONE;
#else
        u32 v = g_mtfw.src == MTFW_SRC_SLOT ? MTFW_OK : mtfw_verdict(ui_mtfw_blob, ui_mtfw_blob_len, ui_mtfw_blob_crc32);
#endif
        input_status_init(&g_in, v, g_mtfw.len, g_mtfw.crc32);
        if (g_mtfw.src == MTFW_SRC_SLOT)
            MPRINTF("mtfw: blob %u bytes crc32 %08x src=slot ok\n", g_mtfw.len, g_mtfw.crc32);
#ifdef OB_RELEASE_PROFILE
        else
            MPRINTF("mtfw: blob none (no slot blob)\n");
#else
        else if (v == MTFW_OK)
            MPRINTF("mtfw: blob %u bytes crc32 %08x sha256 %s ok\n", ui_mtfw_blob_len, ui_mtfw_blob_crc32, ui_mtfw_blob_sha256);
        else if (v == MTFW_CORRUPT)
            MPRINTF("mtfw: blob %u bytes crc32 %08x expected %08x CORRUPT\n", ui_mtfw_blob_len,
                    dbg_crc32(0, ui_mtfw_blob, ui_mtfw_blob_len), ui_mtfw_blob_crc32);
        else
            MPRINTF("mtfw: blob none (MTFW_NONE=1 build)\n");
#endif
    }
    if (g_quiet) /* the single owner after the hand-over is ui_mtp_service on the input core */
        return;
    if (g_dstate == D_FAIL)
        return;
    if (g_dstate == D_OFF && g_inherited && g_inherit_mtp == SL_MTP_LIVE) { /* the previous image left its session running: take it over before any tick of the bring-up machines runs */
        const char *why = mtp_adopt(now_ms);

        if (why)
            drv_fail(9, why); /* the IOP is left as it is: input stays dead, the screen says why */
        return;
    }
    smc_tick(now_ms);
    afe_tick(now_ms);
    tp_tick(now_ms);
    kbl_tick(now_ms);
    drv_step(now_ms);
    input_mirror();
}

/* The input core's entry (a second core, after the launch): the RTKit mailbox and the DockChannel frames only. Nothing here sends to the
 * SMC or starts anything; the bring-up steps (smc_tick, afe_tick, tp_tick, kbl_tick) and the mapping stay with ui_mtp_tick. */
UI_BX void ui_mtp_service(u32 now_ms)
{
    (void)now_ms;
    if (!g_quiet || g_dstate != D_RUN)
        return;
    drv_mailbox();
    if (g_rk.booted)
        drv_frames();
    input_mirror();
}

UI_BX void ui_mtp_set_quiet(void)
{
    g_quiet = true;
}

UI_BX void ui_mtp_inherit(u32 sl_mtp, bool pool_kept, u32 st_abi, u32 st_off, u32 st_size)
{
    g_inherit_mtp = sl_mtp;
    g_inherited = true;
    g_inherit_pool = pool_kept;
    g_inherit_abi = st_abi;
    g_inherit_st_off = st_off;
    g_inherit_st_size = st_size;
}

UI_BX u32 ui_mtp_state_len(void)
{
    return g_st_len;
}

UI_BX bool ui_mtp_pool_kept(void)
{
    return g_pp ? g_t_start != 0 : g_inherit_pool; /* a driver that never got to its pool left the previous image's pool as it was */
}

/* The old image's side of `sideload image` for the MTP coprocessor (docs/debug-channel.md, "Sideloading"). A session this driver started and booted is not shut down: the IOP keeps its
 * RTKit state, its buffers (the pool) and its DART tables (the dart.c arena) where they are, in the DBG region, the driver's state is saved in a block there, and the new image takes
 * the session over (mtp_adopt). Hardware run sl-c29: an IOP quiesced through the RTKit power states and started over crashes inside its own oslog re-initialisation, whatever the AP
 * answers, so that handshake is gone. Anything else (not started here, or not in a state that can be saved) is left alone and said in the record. Returns SL_MTP_*. */
UI_BX u32 ui_mtp_handover(void)
{
    u32 len = 0;

    if (!g_t_start) { /* RUN was never written: iBoot's state */
        MPRINTF("sideload: mtp: not started by this image\n");
        return SL_MTP_NOT_RUN;
    }
    if (g_dstate == D_RUN && g_rk.booted && g_dart_arena_ok && !g_quiet) {
        for (u32 i = 0; i < 8 && g_dstate == D_RUN; i++)
            drv_mailbox(); /* what the IOP posted meanwhile is answered now: the new image takes a while to start */
        if (g_dstate == D_RUN && mtp_state_save(ui_clock_ms(), &len)) {
            g_st_len = len;
            MPRINTF("sideload: mtp: session left running, state block %u bytes (abi %u), pool and DART tables in the DBG region\n", len, SL_MTP_STATE_ABI);
            g_dstate = D_HOLD; /* nothing of this driver runs again in this image */
            return SL_MTP_LIVE;
        }
    }
    MPRINTF("sideload: mtp: the session cannot be saved (driver state %u): left running, the next image will not touch it\n", g_dstate);
    return SL_MTP_NO_ACK;
}

UI_STATIC void afe_finish(void);

UI_BX void ui_mtp_launch_cut(void)
{
    afe_finish();
    if (g_tp != TP_DONE && g_tp != TP_GIVEUP)
        tp_finish(INPUT_LOAD_NOT_AT_LAUNCH);
    input_mirror();
}

UI_BX void ui_mtp_snapshot(struct mtp_snapshot *s)
{
    s->dstate = g_dstate;
    s->tp = g_tp;
    s->kbd_ready = g_dc.kbd_ready ? 1 : 0;
    s->booted = g_rk.booted;
    s->load = g_in.load;
}

UI_BX struct input_status *ui_mtp_input(void)
{
    return &g_in;
}

/* The two windows the guest's obhid gets (P:T13). Only while the driver runs (D_RUN: the ASC was started and the mailbox and DockChannel
 * are the ones mapped above); any other state is -1 and the guest gets no MTP records. D_RUN begins before RTKit boots and the settle can
 * end at its limit still without RTKit or the keyboard, so D_RUN alone says neither: uefi_add_mtp_records also requires
 * el2_obhid_mtp_records (input_mtp_up: RTKit booted and the keyboard ready, C8-S1). */
UI_BX int ui_mtp_windows(u64 base[2], u64 size[2])
{
    if (g_dstate != D_RUN)
        return -1;
    base[0] = MTP_MBOX_PA;
    size[0] = MTP_MBOX_SZ;
    base[1] = MTP_DC_DATA_PA;
    size[1] = MTP_DC_DATA_SZ;
    return 0;
}

/* host request 0x2023: 0 = state word, 1 = start now, 2 = hold (only before a start), 3 = length of the latest multi-touch report,
 * 16+i = bytes 8i..8i+7 of it (raw capture, little-endian u64). Starting is refused once the host
 * has driven MTP hardware itself (probe/DART steps): repeating the mapping/DART setup is refused. */
UI_STATIC u64 smc_ctl(u32 cmd);

UI_BX u64 ui_mtp_ctl(u32 cmd)
{
    if ((cmd >= 0x400 && cmd < 0x410) || cmd == 0x600 || cmd == 0x601)
        return smc_ctl(cmd);
    if (cmd == 3)
        return ((u64)g_dc.touch_reports << 32) | g_dc.touch_len;
    if (cmd == 4)
        return g_dc.trace_n;
    if (cmd == 0x700)
        return g_dc.ev_n;
    if (cmd >= 0x1800 && cmd < 0x1800 + 128) { /* event log entry (cmd - 0x1800) / 2, word (cmd - 0x1800) % 2 */
        u32 i = (cmd - 0x1800) / 2, w = (cmd - 0x1800) % 2;
        u64 v = 0;
        for (u32 b = 0; b < 8; b++)
            v |= (u64)g_dc.ev[i][w * 8 + b] << (8 * b);
        return v;
    }
    if (cmd >= 0x701 && cmd < 0x709)
        return g_dc.ifcnt[cmd - 0x701];
    if (cmd == 0x500)
        return ((u64)g_dc.oth_n << 32) | g_dc.oth_len;
    if (cmd == 0x501 || cmd == 0x502) {
        u64 v = 0;
        for (u32 b = 0; b < 8; b++)
            v |= (u64)g_dc.oth_raw[(cmd - 0x501) * 8 + b] << (8 * b);
        return v;
    }
    if (cmd == 5)
        return g_rk.next; /* next free IOVA in the mapped pool */
    if (cmd == 6)
        return g_rk.free16; /* free 16K pages left */
    if (cmd >= 0x300 && cmd < 0x309)
        return g_rk.buf_iova[cmd - 0x300]; /* IOVA of the buffer the endpoint was given (1 crashlog, 2 syslog, 4 ioreport, 8 oslog) */
    if (cmd >= 0x340 && cmd < 0x349)
        return g_rk.buf_pages[cmd - 0x340];
    if (cmd >= 0x100 && cmd < 0x200 && g_dstate == D_RUN)
        return mtp_pool_take(&g_rk, cmd - 0x100); /* allocate N 16K pages for the host from the mapped pool; returns the IOVA (0 = none) */
    if (cmd >= 0x2000 && cmd < 0x2008)
        return g_dc.desc_len[cmd - 0x2000];
    if (cmd >= 0x1000 && cmd < 0x1200) { /* 8 bytes of the stored InitMsg descriptor: 0x1000 | dev << 6 | word */
        u32 dev = (cmd >> 6) & 7, w = cmd & 63;
        u64 v = 0;
        for (u32 b = 0; b < 8; b++)
            v |= (u64)g_dc.desc[dev][w * 8 + b] << (8 * b);
        return v;
    }
    if (cmd >= 32 && cmd < 64) { /* 8 bytes of the trace ring */
        u64 v = 0;
        for (u32 b = 0; b < 8; b++)
            v |= (u64)g_dc.trace[(cmd - 32) * 8 + b] << (8 * b);
        return v;
    }
    if (cmd >= 16 && cmd < 32) {
        u64 v = 0;
        for (u32 b = 0; b < 8; b++)
            v |= (u64)g_dc.touch_raw[(cmd - 16) * 8 + b] << (8 * b);
        return v;
    }
    if (cmd == 1 && (g_dstate == D_OFF || g_dstate == D_HOLD)) {
        if (g_hw_touched)
            g_fail_what = 9;
        else
            g_dstate = D_MAP;
    } else if (cmd == 2 && (g_dstate == D_OFF)) {
        g_dstate = D_HOLD;
    }
    return (u64)g_dstate | ((u64)(g_dc.reports & 0xFFFFFF) << 8) | ((u64)g_dc.touch_reports << 32 & 0xFF00000000ULL) | ((u64)g_dc.kbd_ready << 40) | ((u64)g_rk.booted << 48) | ((u64)g_fail_what << 56);
}

/* host request 0x2024: send one DockChannel message from the host (experiments: firmware/reset messages for the trackpad).
 * a1 = flags | body_len << 16 (len <= 16), body = b0,b1 little-endian. Only while the driver is running. */
UI_BX u64 ui_mtp_tx(u32 iface, u64 a1, u64 b0, u64 b1)
{
    if (g_dstate != D_RUN)
        return 0xBAD1;
    u32 blen = (u32)(a1 >> 16) & 0xFFFF;
    if (blen > 16 || iface > 15)
        return 0xBAD2;
    u8 body[16], tx[8 + 8 + 16 + 4 + 4];
    for (u32 i = 0; i < 8; i++) {
        body[i] = (u8)(b0 >> (8 * i));
        body[8 + i] = (u8)(b1 >> (8 * i));
    }
    return dc_send(tx, mtp_build_frame(tx, g_seq++, iface, (u32)a1 & 0xFFFF, body, blen)) ? 0 : 0xBAD3;
}

u64 ui_mtp_kbd_ready_ticks(void)
{
    return g_kbd_ready_ticks;
}

UI_BX u32 ui_mtp_info(u32 sel)
{
    if (sel == 0)
        return g_dstate == D_OFF ? 1 : g_dstate; /* D_OFF (waiting to start) reads as "not started" like HOLD */
    if (sel == 1)
        return g_dc.kbd_ready;
    if (sel == 2)
        return g_dc.touch_reports;
    return 0;
}

/* host request 0x2025: host access to the DART-mapped pool (firmware blob upload, reading the IOP's syslog buffer).
 * op 0 = write u64 at pool offset, 1 = read u64 (cache-coherent: invalidated first), 2 = clean+invalidate [off, off+val). */
UI_BX u64 ui_mtp_pool(u32 op, u64 off, u64 val)
{
    u64 size = POOL_BYTES;
    if (g_dstate != D_RUN)
        return 0xBAD1;
    if (op == 2) {
        if (off >= size || val > size - off)
            return 0xBAD2;
        clean(g_pp + off, val);
        return 0;
    }
    if (off + 8 > size || (off & 7))
        return 0xBAD2;
    volatile u64 *q = (volatile u64 *)(g_pp + off);
    if (op == 0) {
        *q = val;
        return 0;
    }
    if (op == 1) {
        asm volatile("dc civac, %0\n\tdsb sy" ::"r"(q) : "memory");
        return *q;
    }
    return 0xBAD3;
}

/* ---- Stage B: SMC client (AFE reset pin for the trackpad). SMC is an RTKit coprocessor with no DART/SART (buffers are the
 * IOP's own SRAM), endpoint 0x20 carries the key protocol (openboot smc.c). Everything is host-triggered through ctl 0x400..0x403
 * and advances from ui_tick; nothing here runs unless the host asks. The only SMC key ever written is 'pcIO' (the AFE reset
 * pin, 8 bytes), the same sequence macOS uses. ---- */

/* VA_SMC_* are defined next to slot_va (host-visible slots 5/6) */
#define SMC_PA_ASC 0x28c600000ULL
#define SMC_PA_MBOX 0x28c608000ULL
#define SMC_PA_SRAM 0x28c050000ULL
#define SMC_KEY_PCIO 0x7063494FU /* 'pcIO' */

enum { SM_OFF, SM_HELLO, SM_BOOT, SM_INIT, SM_READY, SM_FAIL };
enum { OP_NONE, OP_INFO, OP_HIGH, OP_WAIT, OP_LOW, OP_DONE };

static u8 g_sm, g_smop, g_sm_init_sent, g_sm_wait;
static u32 g_sm_t, g_sm_id, g_sm_res, g_sm_resval;
static u64 g_shmem;
static struct mtp_rtkit g_srk;

UI_STATIC void smc_fail(const char *m)
{
    g_sm = SM_FAIL;
    dlog(UIL_ERROR, "smc", m);
}

UI_STATIC bool smc_send(u32 ep, u64 msg)
{
    u32 spin = 0;
    while ((rd32(VA_SMC_MBOX + A2I_CTRL) & (1u << 16)) && spin++ < 64)
        ;
    if (spin >= 64)
        return false;
    w64(VA_SMC_MBOX + A2I_SEND0, msg);
    w64(VA_SMC_MBOX + A2I_SEND1, ep);
    return true;
}

UI_STATIC void smc_write_value(const u8 *v, u32 n)
{
    volatile u8 *d = (volatile u8 *)(VA_SMC_SRAM + (g_shmem - SMC_PA_SRAM));
    for (u32 i = 0; i < n; i++)
        d[i] = v[i];
    asm volatile("dsb sy" ::: "memory");
}

UI_STATIC void smc_issue_write(bool high)
{
    static const u8 hi[8] = {0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x1c, 0x01};
    static const u8 lo[8] = {0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x1c, 0x01};
    smc_write_value(high ? hi : lo, 8);
    g_sm_wait = 1;
    if (!smc_send(0x20, smc_msg_write_key(g_sm_id++, SMC_KEY_PCIO, 8)))
        smc_fail("mailbox send stuck");
}

UI_STATIC void smc_log_result(const char *what, u64 msg)
{
    u32 id, size, val, res = smc_result(msg, &id, &size, &val);
    char m[96];
    char *o = cat(m, what);
    o = cat(o, " result=");
    o = hex32(o, res);
    o = cat(o, " size=");
    o = hex32(o, size);
    *o = 0;
    dlog(res ? UIL_WARN : UIL_INFO, "smc", m);
}

UI_STATIC void smc_tick(u32 now_ms)
{
#ifdef SMC_INIT_PROBE
    if (g_smc_taken)
        return;
#endif
    if (g_sm == SM_OFF || g_sm == SM_FAIL)
        return;
    for (int n = 0; n < 2 && !(rd32(VA_SMC_MBOX + I2A_CTRL) & MBOX_EMPTY); n++) {
        u64 m = r64(VA_SMC_MBOX + I2A_RECV0);
        u32 ep = (u32)(r64(VA_SMC_MBOX + I2A_RECV1) & 0xFF);
        if (ep == 0x20) {
            if (!g_shmem) {
                g_shmem = m; /* reply to SMC_INITIALIZE: physical address of the shared window */
                if (g_shmem < SMC_PA_SRAM || g_shmem + 64 > SMC_PA_SRAM + 0x4000)
                    return smc_fail("shared window outside the mapped SRAM page");
                char t[64];
                char *o = cat(t, "shared window at ");
                o = hex32(o, (u32)g_shmem);
                *o = 0;
                dlog(UIL_INFO, "smc", t);
                g_sm = SM_READY;
            } else if ((u8)m == 0x18) {
                /* SMC_NOTIFICATION: ignore */
            } else {
                g_sm_res = (u32)m & 0xFF;
                g_sm_resval = (u32)(m >> 32);
                g_sm_wait = 0;
                smc_log_result(g_smop == OP_INFO ? "get key info pcIO" : "write pcIO", m);
                if (g_smop == OP_INFO) {
                    volatile u8 *d = (volatile u8 *)(VA_SMC_SRAM + (g_shmem - SMC_PA_SRAM));
                    char t[64];
                    char *o = cat(t, "key info bytes ");
                    for (int i = 0; i < 6; i++) {
                        *o++ = "0123456789abcdef"[d[i] >> 4];
                        *o++ = "0123456789abcdef"[d[i] & 15];
                    }
                    *o = 0;
                    dlog(UIL_INFO, "smc", t);
                    g_smop = OP_DONE;
                }
            }
            continue;
        }
        struct mtp_msg out[MTP_MAX_OUT];
        u32 cnt = mtp_rtkit_handle(&g_srk, ep, m, out);
        for (u32 i = 0; i < cnt; i++)
            if (!smc_send(out[i].ep, out[i].msg))
                return smc_fail("mailbox send stuck");
        if (g_sm == SM_HELLO && g_srk.hello)
            g_sm = SM_BOOT;
    }
    if (g_sm == SM_BOOT && g_srk.started && !g_sm_init_sent) {
        g_sm_init_sent = 1;
        g_sm = SM_INIT;
        if (!smc_send(0x20, smc_msg_initialize(g_sm_id++)))
            return smc_fail("mailbox send stuck");
        dlog(UIL_INFO, "smc", "RTKit up, SMC_INITIALIZE sent");
    }
    if ((g_sm == SM_HELLO || g_sm == SM_BOOT || g_sm == SM_INIT) && now_ms - g_sm_t > 3000) {
        char t[110];
        char *o = cat(t, "SMC CPU_STATUS=");
        o = hex32(o, 0xDEADBEEF);
        o = cat(o, " A2I=");
        o = hex32(o, rd32(VA_SMC_MBOX + A2I_CTRL));
        o = cat(o, " I2A=");
        o = hex32(o, rd32(VA_SMC_MBOX + I2A_CTRL));
        *o = 0;
        dlog(UIL_WARN, "smc", t);
        return smc_fail(g_sm == SM_INIT ? "timeout waiting for the INITIALIZE reply" : "timeout during SMC bring-up");
    }
    if (g_sm == SM_READY) {
        if (g_smop == OP_INFO && !g_sm_wait && g_sm_t == 0) {
            g_sm_t = 1; /* first pass: issue the key info request */
            g_sm_wait = 1;
            if (!smc_send(0x20, smc_msg_key_info(g_sm_id++, SMC_KEY_PCIO)))
                smc_fail("mailbox send stuck");
        } else if (g_smop == OP_HIGH && !g_sm_wait) {
            g_smop = OP_WAIT;
            g_sm_t = now_ms ? now_ms : 1;
        } else if (g_smop == OP_WAIT && now_ms - g_sm_t >= 50) {
            g_smop = OP_LOW;
            smc_issue_write(false);
        } else if (g_smop == OP_LOW && !g_sm_wait) {
            g_smop = OP_DONE;
            dlog(UIL_INFO, "smc", "AFE reset pulse done (high 50 ms, low)");
        }
    }
}

/* ctl 0x400 start the SMC client, 0x401 read pcIO key info, 0x402 pulse the AFE reset pin, 0x403 state */
UI_STATIC u64 smc_ctl(u32 cmd)
{
#ifdef SMC_INIT_PROBE
    if (g_smc_taken && cmd >= 0x400 && cmd <= 0x40f) /* the host SMC client: refused after the claim */
        return 0x100;
#endif
    if (cmd == 0x601) { /* map the two PMGR pages holding the power-state registers of FPWM0 and its parents */
        u64 r = 0;
        if (!(g_mapped & (1u << 9)))
            r |= map_page(9, VA_PMGR_A, PA_PMGR_A, "PMGR group 0");
        if (!(g_mapped & (1u << 10)))
            r |= map_page(10, VA_PMGR_B, PA_PMGR_B, "PMGR group 1");
        return r ? 0x100 : 0;
    }
    if (cmd == 0x600) { /* map the pwm0 register page (keyboard backlight); reads/writes go through P_RD/P_WR slot 8 */
        if (g_mapped & (1u << 8))
            return 0;
        u64 r = map_page(8, VA_PWM, PA_PWM0, "PWM0 (keyboard backlight)");
        return r ? 0x100 : 0;
    }
    if (cmd == 0x405) {
        /* host-driven mode: just map the SMC mailbox + SRAM pages (slots 5/6); the host sends/reads
         * every RTKit message itself through P_WR/P_RD, so wake variants can be tried one at a time. */
        u64 r = 0;
        if (!(g_mapped & (1u << 5)))
            r |= map_page(5, VA_SMC_MBOX, SMC_PA_MBOX, "SMC mailbox");
        if (!(g_mapped & (1u << 6)))
            r |= map_page(6, VA_SMC_SRAM, SMC_PA_SRAM, "SMC SRAM");
        dlog(r ? UIL_ERROR : UIL_INFO, "smc", r ? "MAP_PAGE refused (host mode)" : "SMC pages mapped for host-driven RTKit");
        return r ? 0x100 : 0;
    }
    if ((cmd == 0x400 || cmd == 0x404) && g_sm == SM_OFF) {
        u64 r = 0;
        if (!(g_mapped & (1u << 5)))
            r |= map_page(5, VA_SMC_MBOX, SMC_PA_MBOX, "SMC mailbox");
        if (!(g_mapped & (1u << 6)))
            r |= map_page(6, VA_SMC_SRAM, SMC_PA_SRAM, "SMC SRAM");
        /* NOTE: mapping the SMC ASC register page (0x28c600000) hung the machine (SPTM-protected CPU control page): never map it */
        if (r) {
            smc_fail("MAP_PAGE refused");
            return 0x100;
        }
        mtp_rtkit_init(&g_srk, 0, 0);
        mtp_rtkit_want_ep(&g_srk, 0x20);
        g_shmem = 0;
        g_sm_init_sent = g_sm_wait = 0;
        g_sm_id = 0;
        g_sm_t = ui_clock_ms();
        g_sm = SM_HELLO;
        if (cmd == 0x404) {
            /* iBoot may have finished the RTKit handshake already (nub says 'running'): talk to endpoint 0x20 directly */
            g_srk.started = 1;
            g_sm_init_sent = 1;
            g_sm = SM_INIT;
            /* the first INITIALIZE alone was drained by the SMC (A2I empty) but never answered: start the endpoint explicitly first */
            if (!smc_send(0, (5ULL << 52) | (0x20ULL << 32) | 2) || !smc_send(0x20, smc_msg_initialize(g_sm_id++)))
                smc_fail("mailbox send stuck");
            else
                dlog(UIL_INFO, "smc", "direct mode: START_EP 0x20 + SMC_INITIALIZE sent without RTKit boot");
        } else if (!smc_send(0, (6ULL << 52) | 0x220)) { /* IOP_PWR_STATE init: wakes a possibly sleeping IOP, as openboot rtkit_boot does */
            smc_fail("mailbox send stuck");
        } else {
            dlog(UIL_INFO, "smc", "wake sent; waiting for HELLO");
        }
    } else if (cmd == 0x401 && g_sm == SM_READY && g_smop == OP_NONE) {
        g_smop = OP_INFO;
        g_sm_t = 0;
    } else if (cmd == 0x402 && g_sm == SM_READY && (g_smop == OP_NONE || g_smop == OP_DONE)) {
        g_smop = OP_HIGH;
        smc_issue_write(true);
    }
    return (u64)g_sm | ((u64)g_smop << 8) | ((u64)g_sm_wait << 16) | ((u64)g_sm_res << 24) | ((u64)g_sm_resval << 32);
}

/* ---- Automatic trackpad bring-up (no host needed): AFE reset through the SMC, firmware upload, power sequence.
 * Everything below was proven step by step from the M1 in the earlier images:
 * SMC: AP_PWR_STATE ON, START_EP 0x20, ~50 ms, SMC_INITIALIZE -> shared window (DRAM inside the SMC firmware region), then
 * WRITE_KEY 'pcIO' high / 50 ms / low; MTP: 0xC1 02, 0x95 firmware (IOVA of the CBOR image in the DART pool), 0x40 02 01 00,
 * 0x40 02 01 02 00, 0x40 02 01 02 01. ---- */

enum { AF_OFF, AF_APON, AF_STARTEP, AF_WAIT50, AF_WIN, AF_HIGH, AF_PULSE, AF_LOW, AF_DONE, AF_FAIL };
static u8 g_af;
static u32 g_af_t, g_af_id;
static u64 g_af_win;

UI_STATIC void af_fail(const char *m)
{
    g_af = AF_FAIL;
    dlog(UIL_ERROR, "afe", m);
}

UI_STATIC void af_write(bool high)
{
    static const u8 hi[8] = {0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x1c, 0x01};
    static const u8 lo[8] = {0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x1c, 0x01};
    volatile u8 *d = (volatile u8 *)(VA_SMC_SHM + (g_af_win & 0x3fff));
    const u8 *v = high ? hi : lo;
    for (int i = 0; i < 8; i++)
        d[i] = v[i];
    asm volatile("dsb sy" ::: "memory");
    if (!smc_send(0x20, smc_msg_write_key(g_af_id++ & 15, SMC_KEY_PCIO, 8)))
        af_fail("SMC mailbox stuck");
}

UI_STATIC void afe_tick(u32 now_ms)
{
#ifdef SMC_INIT_PROBE
    if (g_smc_taken)
        return;
#endif
    if (g_af == AF_OFF || g_af == AF_DONE || g_af == AF_FAIL)
        return;
    if (now_ms - g_af_t > 3000 && g_af != AF_PULSE)
        return af_fail("timeout talking to the SMC");
    if (g_af == AF_APON) {
        if (now_ms - g_af_t >= 20) {
            if (!smc_send(0, (5ULL << 52) | (0x20ULL << 32) | 2))
                return af_fail("SMC mailbox stuck");
            g_af = AF_STARTEP;
        }
    } else if (g_af == AF_STARTEP) {
        g_af = AF_WAIT50;
    } else if (g_af == AF_WAIT50) {
        if (now_ms - g_af_t >= 80) {
            if (!smc_send(0x20, smc_msg_initialize(g_af_id++ & 15)))
                return af_fail("SMC mailbox stuck");
            g_af = AF_WIN;
        }
    } else if (g_af == AF_WIN || g_af == AF_HIGH || g_af == AF_LOW) {
        for (int n = 0; n < 2 && !(rd32(VA_SMC_MBOX + I2A_CTRL) & MBOX_EMPTY); n++) {
            u64 m = r64(VA_SMC_MBOX + I2A_RECV0);
            u32 ep = (u32)(r64(VA_SMC_MBOX + I2A_RECV1) & 0xFF);
            if (ep != 0x20)
                continue;
            if (g_af == AF_WIN) {
                if (m < SMC_REGION_PA || m + 64 > SMC_REGION_PA + SMC_REGION_SZ || ((m & 0x3fff) + 64) > 0x4000)
                    return af_fail("SMC shared window is outside the SMC firmware region");
                g_af_win = m;
                if (!(g_mapped & (1u << 7)) && map_page(7, VA_SMC_SHM, m & ~0x3fffULL, "SMC shmem"))
                    return af_fail("MAP_PAGE refused for the SMC window");
                g_af = AF_HIGH;
                g_af_t = now_ms;
                af_write(true);
            } else if ((u8)m == 0x18) {
                continue; /* notification */
            } else if ((u8)m != 0) {
                return af_fail("SMC refused the pcIO write");
            } else if (g_af == AF_HIGH) {
                g_af = AF_PULSE;
                g_af_t = now_ms;
            } else {
                g_af = AF_DONE;
                dlog(UIL_INFO, "afe", "AFE reset pulse done (pcIO high 50 ms, low)");
            }
            break;
        }
    } else if (g_af == AF_PULSE && now_ms - g_af_t >= 50) {
        g_af = AF_LOW;
        g_af_t = now_ms;
        af_write(false);
    }
}

/* The launch cut lets an AFE reset pulse that has begun (pcIO written high) finish, so the trackpad is not left in reset for the guest session:
 * only the driver's own pulse steps (afe_tick: the low write after 50 ms, the SMC replies), at most AF_FINISH_MS, nothing new to the device. */
#define AF_FINISH_MS 500

UI_STATIC void afe_finish(void)
{
#ifdef SMC_INIT_PROBE
    if (g_smc_taken)
        return;
#endif
    if (g_af != AF_HIGH && g_af != AF_PULSE && g_af != AF_LOW)
        return;
    u32 t0 = ui_clock_ms();
    for (u32 now = t0; now - t0 < AF_FINISH_MS && g_af != AF_DONE && g_af != AF_FAIL; now = ui_clock_ms()) {
        afe_tick(now);
        if (g_dstate == D_RUN) {
            drv_mailbox();
            if (g_rk.booted)
                drv_frames();
        }
        udelay(1000);
    }
}

UI_STATIC void af_start(u32 now_ms)
{
#ifdef SMC_INIT_PROBE
    if (g_smc_taken) { /* cpuperf owns the SMC: no map, no send; tp_tick then tries the firmware without the AFE pulse */
        g_af = AF_FAIL;
        return;
    }
#endif
    if (!(g_mapped & (1u << 5)) && map_page(5, VA_SMC_MBOX, SMC_PA_MBOX, "SMC mailbox"))
        return af_fail("MAP_PAGE refused for the SMC mailbox");
    g_hw_touched = 1;
    if (!smc_send(0, (0xBULL << 52) | 0x20)) /* AP_PWR_STATE ON: iBoot left the AP side of the SMC quiesced */
        return af_fail("SMC mailbox stuck");
    g_af = AF_APON;
    g_af_t = now_ms ? now_ms : 1;
}
#ifdef SMC_INIT_PROBE
/* Read-only snapshot of the AFE path's SMC session for the cpuperf session source (smc_sess_begin). No side effect; callable any
 * number of times. AF_OFF -> SMC_AFE_OFF, AF_DONE -> SMC_AFE_DONE, AF_FAIL -> SMC_AFE_FAIL, every other AF_* -> SMC_AFE_BUSY;
 * next_id is the AFE's next message ID (4 bits), win the shared window it took from the INITIALIZE reply (0 before that). */
UI_BX bool ui_mtp_smc_peek(struct smc_afe_snap *out)
{
    if (!out)
        return false;
    out->state = g_af == AF_OFF ? SMC_AFE_OFF : g_af == AF_DONE ? SMC_AFE_DONE : g_af == AF_FAIL ? SMC_AFE_FAIL : SMC_AFE_BUSY;
    out->next_id = (u8)(g_af_id & 15);
    out->win = g_af_win;
    return true;
}

/* The ownership rule (design.md section 21.3 items 1-2 and 7): the SMC mailbox has one owner at a time. Owners in time order on one
 * boot: nobody until the first af_start; the AFE path (boot core) until this claim; cpuperf on the boot core from the claim until its
 * release hand-over to the service core; the service core after it. The debug core, the input core and the guest never own it.
 * The claim is one-way and happens at most once: it is refused while the AFE path is between AF_APON and AF_LOW (a session in flight)
 * and after AF_FAIL, and once it returned true, af_start sets AF_FAIL and returns, smc_tick, afe_tick and afe_finish return, smc_ctl
 * refuses 0x400-0x40f and ui_mtp_wr refuses slots 5 and 7 for the rest of the boot; none of them touches the SMC or prints. g_af and
 * g_smc_taken are written and read on the boot core only, so no barrier is needed. The only caller is the smc.c session glue on the
 * boot core after ui_mtp_launch_cut and input_handover, and only when the session will use the SMC (adopt, or the own recipe). */
UI_BX bool ui_mtp_smc_claim(void)
{
    if (g_smc_taken || (g_af != AF_DONE && g_af != AF_OFF))
        return false;
    g_smc_taken = true;
    return true;
}
#endif

UI_STATIC bool tp_send(const u8 *body, u32 n)
{
    u8 tx[64];
    return dc_send(tx, mtp_build_frame(tx, g_seq++, 0, 0x80, body, n));
}

/* The firmware commit: the five bodies of mtfw_commit_bodies (mtfw_load.c, byte-exact host test) in order, stopping at the first stuck send. */
UI_STATIC bool tp_commit(u32 now_ms)
{
    u8 b[MTFW_BODIES][16];
    u32 n[MTFW_BODIES];
    u32 k = mtfw_commit_bodies(g_tp_iova, g_mtfw.len, b, n);
    for (u32 i = 0; i < k; i++)
        if (!tp_send(b[i], n[i]))
            return false;
    g_tp_t = now_ms ? now_ms : 1;
    return true;
}

UI_STATIC void tp_tick(u32 now_ms)
{
    if (g_tp == TP_DONE || g_tp == TP_GIVEUP)
        return;
    if (g_tp == TP_OFF) {
        if (g_dstate != D_RUN || g_rk.booted != 2 || !g_dc.touch_enable_sent)
            return;
        if (g_in.mtfw != MTFW_OK) {
            dlog(UIL_WARN, "touch", g_in.mtfw == MTFW_NONE ? "trackpad firmware is not embedded in this image"
                                                          : "trackpad firmware blob is corrupt");
            tp_finish(g_in.mtfw == MTFW_NONE ? INPUT_LOAD_NO_BLOB : INPUT_LOAD_CORRUPT);
            return;
        }
        dlog(UIL_INFO, "touch", "trackpad bring-up: resetting the AFE");
        af_start(now_ms);
        g_tp = TP_AFE;
    } else if (g_tp == TP_AFE) {
        if (g_af != AF_DONE && g_af != AF_FAIL)
            return;
        if (g_af == AF_FAIL)
            dlog(UIL_WARN, "touch", "AFE reset failed; trying the firmware anyway");
        if (!g_tp_iova) { /* upload the CBOR image into pool pages the IOP can reach */
            u32 pages = (g_mtfw.len + 0x3fff) / 0x4000;
            g_tp_iova = mtp_pool_take(&g_rk, pages);
            if (!g_tp_iova) {
                dlog(UIL_ERROR, "touch", "no pool space for the trackpad firmware");
                tp_finish(INPUT_LOAD_NO_POOL);
                return;
            }
            u64 off = g_tp_iova - DART_VM_BASE;
            volatile u64 *d = (volatile u64 *)(g_pp + off);
            /* whole u64 words, zero past the end (mtfw_word): the embedded array is padded to 8 with zeros (ui_mtfw.h), a slot blob is not and may be unaligned */
            for (u32 i = 0; i < (g_mtfw.len + 7) / 8; i++)
                d[i] = mtfw_word(&g_mtfw, i);
            clean(g_pp + off, (u64)pages * 0x4000);
        }
        if (!tp_commit(now_ms)) {
            dlog(UIL_ERROR, "touch", "DockChannel TX stuck");
            tp_finish(INPUT_LOAD_TX_STUCK);
            return;
        }
        g_tp = TP_WATCH;
    } else if (g_tp == TP_WATCH) {
        switch (mtfw_watch(g_dc.touch_ready, g_dc.touch_reports, now_ms - g_tp_t, g_tp_try)) { /* mtfw_load.c, host-tested */
            case MTFW_W_OK:
                dlog(UIL_INFO, "touch", "trackpad is up");
                tp_finish(INPUT_LOAD_OK);
                break;
            case MTFW_W_REPULSE:
                g_tp_try++;
                dlog(UIL_WARN, "touch", "no touch reports yet: pulsing the AFE reset again");
                g_af = AF_OFF;
                af_start(now_ms);
                g_tp = TP_AFE;
                break;
            case MTFW_W_GIVEUP:
                dlog(UIL_ERROR, "touch", "trackpad did not come up");
                tp_finish(INPUT_LOAD_NO_REPORTS);
                break;
            default: /* MTFW_W_WAIT */
                break;
        }
    }
}

/* ---- Keyboard backlight: pwm0 channel 0 (FPWM at 0x505040000). Sequence proven on the real M5 (analysis/pmgr-fpwm, analysis/pwm):
 * the block is clock-gated at boot; its PMGR PS register (FPWM0, 0x2809002a8) is set to ON (read-modify-write of the target field, only
 * if the parent domains FAB0_PIOGW / FAB8_SOC / SIO are already fully on), then PWM: HIGH count 0x1c, LOW count 0x18, CTRL 0x4021 last
 * (960 counts = 25 kHz at 24 MHz); off = CTRL 0x4000. ---- */

enum { KB_OFF, KB_PS, KB_READY, KB_FAIL };
static u8 g_kb, g_kb_dirty;
static u32 g_kb_t, g_kb_pct = 0xFFFFFFFFu; /* wanted brightness, 0xFFFFFFFF = take it from the Settings model once */

UI_STATIC u32 ps_actual(u32 v) { return (v >> 4) & 0xF; }

UI_STATIC void kb_program(u32 pct)
{
    if (!(g_mapped & (1u << 8)) && map_page(8, VA_PWM, PA_PWM0, "PWM0 (keyboard backlight)")) {
        g_kb = KB_FAIL;
        dlog(UIL_ERROR, "kbl", "MAP_PAGE refused for the PWM block");
        return;
    }
    if (pct == 0) {
        w32(VA_PWM + 0x00, 0x4000);
        return;
    }
    u32 high = pct >= 100 ? 960 : pct * 960 / 100;
    w32(VA_PWM + 0x1c, high);
    w32(VA_PWM + 0x18, 960 - high);
    w32(VA_PWM + 0x00, 0x4021);
}

UI_BX void ui_kbl_apply(u32 percent)
{
    g_kb_pct = percent > 100 ? 100 : percent;
    g_kb_dirty = 1;
}

UI_STATIC void kbl_tick(u32 now_ms)
{
    if (g_kb == KB_FAIL)
        return;
    if (g_kb == KB_OFF) {
        if (now_ms < 1500) /* let the UI come up first */
            return;
        if (g_kb_pct == 0xFFFFFFFFu) {
            static const u8 pct[4] = {0, 30, 60, 100};
            g_kb_pct = pct[ui_m.set.kbl_idx & 3];
            g_kb_dirty = 1;
        }
        if ((!(g_mapped & (1u << 9)) && map_page(9, VA_PMGR_A, PA_PMGR_A, "PMGR group 0")) ||
            (!(g_mapped & (1u << 10)) && map_page(10, VA_PMGR_B, PA_PMGR_B, "PMGR group 1"))) {
            g_kb = KB_FAIL;
            dlog(UIL_ERROR, "kbl", "MAP_PAGE refused for PMGR");
            return;
        }
        if (ps_actual(rd32(VA_PMGR_A + 0x1d8)) != 0xF || ps_actual(rd32(VA_PMGR_B + 0x288)) != 0xF ||
            ps_actual(rd32(VA_PMGR_B + 0x290)) != 0xF) {
            g_kb = KB_FAIL;
            dlog(UIL_WARN, "kbl", "a parent power domain of the PWM block is not on; backlight left alone");
            return;
        }
        u32 ps = rd32(VA_PMGR_B + 0x2a8);
        if (ps_actual(ps) != 0xF)
            w32(VA_PMGR_B + 0x2a8, (ps & ~0xFu) | 0xF);
        g_kb = KB_PS;
        g_kb_t = now_ms;
    }
    if (g_kb == KB_PS) {
        if (ps_actual(rd32(VA_PMGR_B + 0x2a8)) == 0xF) {
            g_kb = KB_READY;
            dlog(UIL_INFO, "kbl", "PWM block powered");
        } else if (now_ms - g_kb_t > 500) {
            g_kb = KB_FAIL;
            dlog(UIL_ERROR, "kbl", "the PWM block did not power up");
            return;
        } else {
            return;
        }
    }
    if (g_kb == KB_READY && g_kb_dirty) {
        g_kb_dirty = 0;
        kb_program(g_kb_pct);
    }
}

/* The boot-time bring-up the UI's tick runs for the built-in input has reached an end state (the sideload gate, sideload_gate.h): the MTP driver is running with
 * the trackpad firmware load decided (loaded or given up) and the AFE reset pulse and the keyboard backlight through, or it failed, or it was never started
 * (held, quiet). *what names the state for the console line. Reads state only: nothing is started or printed here. */
UI_BX bool ui_mtp_settled(const char **what)
{
    if (g_quiet || g_dstate == D_HOLD) {
        *what = "held";
        return true;
    }
    if (g_dstate == D_FAIL) {
        *what = "failed";
        return true;
    }
    if (g_dstate != D_RUN) /* D_OFF (the first tick has not run), D_MAP .. D_START */
        return false;
    if (g_tp != TP_DONE && g_tp != TP_GIVEUP)
        return false;
    if (g_af != AF_OFF && g_af != AF_DONE && g_af != AF_FAIL)
        return false;
    if (g_kb != KB_READY && g_kb != KB_FAIL)
        return false;
    *what = g_tp == TP_DONE ? "up" : "up, no trackpad";
    return true;
}

/* ---- Handing a running session over (hardware run sl-c29: the quiesce and restart of the IOP crashes it inside its own oslog re-initialisation). The old image saves the driver's
 * state in a block in the DBG region and leaves the IOP, its pool and its dart-mtp tables (the dart.c arena, also in the region) exactly as they are; the new image adopts them:
 * no ASC, DART, DAPF or PMGR access, no handshake, the mailbox and the DockChannel are simply read on. The block is the RTKit state of the MTP and SMC sessions, the HID decoder and
 * every scalar of the driver, with a header (magic, SL_MTP_STATE_ABI, the structure sizes, the DART TTBR, a CRC); a block that does not match is never trusted. Times are saved
 * as they were and moved by the difference of the two images' clocks, so every "now - t" is what it was. ---- */

#define MTP_STATE_MAGIC 0x3154535450544d4fULL /* "OMTPTST1" */

struct mtp_state_hdr {
    u64 magic;
    u32 abi, len; /* len: the payload behind the header */
    u32 crc;      /* CRC-32 of the payload */
    u32 now_ms;   /* ui_clock_ms() of the old image when it saved */
    u32 ttbr;     /* dart-mtp TTBR of SID 0 as the hardware held it */
    u32 sz_rk, sz_dc, sz_misc, rsvd;
};

struct mtp_misc {
    u64 kbd_ready_ticks, tp_iova, shmem, af_win;
    u32 t_start, seq, t_counts, mapped, tp_t, sm_t, sm_id, sm_res, sm_resval, af_t, af_id, kb_t, kb_pct, in_load;
    u8 tp, tp_try, sm, smop, sm_init_sent, sm_wait, af, kb, kb_dirty, rsvd[7];
};

UI_STATIC u32 mtp_dart_ttbr(void)
{
    u64 base, size;

    return adt_reg("/arm-io/dart-mtp", 0, &base, &size) < 0 ? 0 : read32(base + 0x1400 + 4 * MTP_SID);
}

/* The software mappings of the register pages the driver used (its VAs are image constants), in the new image's page tables. */
UI_STATIC void remap_slots(u32 mask, u64 shm_pa)
{
    for (u32 s = 0; s < 11; s++) {
        u64 va = 0, pa = 0;

        if (!(mask & (1u << s)) || (g_mapped & (1u << s)))
            continue;
        switch (s) {
            case 0: va = VA_ASC; pa = 0x294600000ULL; break;
            case 1: va = VA_MBOX; pa = MTP_MBOX_PA; break;
            case 2: va = VA_DC_IRQ; pa = 0x294b14000ULL; break;
            case 3: va = VA_DC_DATA; pa = MTP_DC_DATA_PA; break;
            case 4: va = VA_DC_CFG; pa = 0x294b30000ULL; break;
            case 5: va = VA_SMC_MBOX; pa = SMC_PA_MBOX; break;
            case 6: va = VA_SMC_SRAM; pa = SMC_PA_SRAM; break;
            case 7: va = VA_SMC_SHM; pa = shm_pa; break;
            case 8: va = VA_PWM; pa = PA_PWM0; break;
            case 9: va = VA_PMGR_A; pa = PA_PMGR_A; break;
            default: va = VA_PMGR_B; pa = PA_PMGR_B; break;
        }
        if (pa) {
            mmu_add_mapping(va, pa, 0x4000, MAIR_IDX_DEVICE_nGnRnE, PERM_RW);
            g_mapped |= 1u << s;
        }
    }
}

UI_STATIC bool mtp_state_save(u32 now_ms, u32 *len)
{
    u8 *b = (u8 *)(DBG_REGION_BASE + DBG_MTP_STATE_OFF), *w = b + sizeof(struct mtp_state_hdr);
    struct mtp_state_hdr h = {.magic = MTP_STATE_MAGIC, .abi = SL_MTP_STATE_ABI, .now_ms = now_ms, .ttbr = mtp_dart_ttbr(), .sz_rk = sizeof g_rk, .sz_dc = sizeof g_dc, .sz_misc = sizeof(struct mtp_misc)};
    struct mtp_misc m = {.kbd_ready_ticks = g_kbd_ready_ticks, .tp_iova = g_tp_iova, .shmem = g_shmem, .af_win = g_af_win,
                         .t_start = g_t_start, .seq = g_seq, .t_counts = g_t_counts, .mapped = g_mapped, .tp_t = g_tp_t, .sm_t = g_sm_t, .sm_id = g_sm_id, .sm_res = g_sm_res,
                         .sm_resval = g_sm_resval, .af_t = g_af_t, .af_id = g_af_id, .kb_t = g_kb_t, .kb_pct = g_kb_pct, .in_load = g_in.load,
                         .tp = g_tp, .tp_try = g_tp_try, .sm = g_sm, .smop = g_smop, .sm_init_sent = g_sm_init_sent, .sm_wait = g_sm_wait, .af = g_af, .kb = g_kb, .kb_dirty = g_kb_dirty};

    h.len = sizeof g_rk + sizeof g_srk + sizeof g_dc + sizeof m;
    if (!(h.ttbr & 1) || sizeof h + h.len > DBG_MTP_STATE_SIZE)
        return false;
    memcpy(w, &g_rk, sizeof g_rk);
    w += sizeof g_rk;
    memcpy(w, &g_srk, sizeof g_srk);
    w += sizeof g_srk;
    memcpy(w, &g_dc, sizeof g_dc);
    w += sizeof g_dc;
    memcpy(w, &m, sizeof m);
    h.crc = dbg_crc32(0, b + sizeof h, h.len);
    memcpy(b, &h, sizeof h);
    *len = (u32)sizeof h + h.len;
    /* the block, the pool and the tables reach DRAM before the next image reads them and before the IOP walks them again */
    clean(b, *len);
    clean(g_pp, POOL_BYTES);
    clean((void *)(DBG_REGION_BASE + DBG_MTP_DART_OFF), DBG_MTP_DART_SIZE);
    return true;
}

/* NULL when the session is taken over, else why it is not (the IOP is left untouched either way). */
UI_STATIC const char *mtp_adopt(u32 now_ms)
{
    const u8 *b = (const u8 *)(DBG_REGION_BASE + DBG_MTP_STATE_OFF), *r = b + sizeof(struct mtp_state_hdr);
    struct mtp_state_hdr h;
    struct mtp_misc m;
    u32 d;

    remap_slots(0xB, 0); /* the ASC, mailbox and DockChannel pages: software mappings only */
    if (!dbg_region_accepted || !g_inherit_pool)
        return "no DBG region pool";
    if (g_inherit_abi != SL_MTP_STATE_ABI || g_inherit_st_off != DBG_MTP_STATE_OFF || g_inherit_st_size < sizeof h || g_inherit_st_size > DBG_MTP_STATE_SIZE)
        return "state ABI differs";
    clean(b, DBG_MTP_STATE_SIZE);
    memcpy(&h, b, sizeof h);
    if (h.magic != MTP_STATE_MAGIC || h.abi != SL_MTP_STATE_ABI || h.sz_rk != sizeof g_rk || h.sz_dc != sizeof g_dc || h.sz_misc != sizeof m ||
        h.len != sizeof g_rk + sizeof g_srk + sizeof g_dc + sizeof m || sizeof h + h.len != g_inherit_st_size || dbg_crc32(0, r, h.len) != h.crc)
        return "state block invalid";
    if (!(rd32(VA_ASC + 0x44) & 0x10))
        return "IOP is not running";
    if (mtp_dart_ttbr() != h.ttbr || !(h.ttbr & 1) || (u64)(h.ttbr & 0x3FFFFFFCu) << 12 != DBG_REGION_BASE + DBG_MTP_DART_OFF)
        return "DART tables moved";

    memcpy(&g_rk, r, sizeof g_rk);
    r += sizeof g_rk;
    memcpy(&g_srk, r, sizeof g_srk);
    r += sizeof g_srk;
    memcpy(&g_dc, r, sizeof g_dc);
    r += sizeof g_dc;
    memcpy(&m, r, sizeof m);
    d = now_ms - h.now_ms;
#define RB(x) ((x) ? (x) + d : 0)
    g_t_start = RB(m.t_start);
    g_t_counts = RB(m.t_counts);
    g_tp_t = RB(m.tp_t);
    g_sm_t = RB(m.sm_t);
    g_af_t = RB(m.af_t);
    g_kb_t = RB(m.kb_t);
    g_dc.now_ms = RB(g_dc.now_ms);
    g_dc.t_down_ms = RB(g_dc.t_down_ms);
#undef RB
    g_seq = m.seq;
    g_kbd_ready_ticks = m.kbd_ready_ticks;
    g_tp = m.tp;
    g_tp_try = m.tp_try;
    g_tp_iova = m.tp_iova;
    g_sm = m.sm;
    g_smop = m.smop;
    g_sm_init_sent = m.sm_init_sent;
    g_sm_wait = m.sm_wait;
    g_sm_id = m.sm_id;
    g_sm_res = m.sm_res;
    g_sm_resval = m.sm_resval;
    g_shmem = m.shmem;
    g_af = m.af;
    g_af_id = m.af_id;
    g_af_win = m.af_win;
    g_kb = m.kb;
    g_kb_dirty = m.kb_dirty;
    g_kb_pct = m.kb_pct;
    g_in.load = m.in_load;
    g_in.tp_state = g_tp;
    g_rk.crashed = 0;
    remap_slots(m.mapped, (m.af_win ? m.af_win : m.shmem) & ~0x3fffULL);
    g_dart_arena_ok = true;
    g_pp = (u8 *)(DBG_REGION_BASE + DBG_MTP_OFF);
    g_hw_touched = 1;
    raw_dart = NULL; /* the tables are the old image's, in the DBG region: nothing here walks or changes them */
    /* DockChannel bytes that came while nobody read: dropped, so the first frame read starts on a frame boundary */
    d = rd32(VA_DC_DATA + DC_RX_COUNT) & ~3u;
    if (d)
        dc_read(0, d);
    g_dstate = D_RUN;
    MPRINTF("mtp: adopted the running session from the previous image (abi %u, %u bytes, RTKit booted %u, keyboard %u, trackpad %u, %u DockChannel bytes dropped)\n", h.abi, g_inherit_st_size,
            g_rk.booted, g_dc.kbd_ready, g_tp, d);
    return NULL;
}
