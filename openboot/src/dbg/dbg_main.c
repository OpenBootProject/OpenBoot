/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The main core's side of the debug link (spec 5.9). Main-core code: the boundary check exempts it. */

#include "dbg/dbg_main.h"
#include "dbg/dbg_config.h"
#ifdef AGX_FWBOOT
#include "agx_fwboot_hw.h"
#endif
#include "dbg/dbg_core.h"
#include "dbg/dbg_hw.h"
#include "dbg/dbg_prepare.h"
#include "dbg/dbg_region.h"
#include "dbg/dbg_sysregs.h"
#include "dbg/dbg_util.h"
#include "el1_probe.h"
#include "bootmac.h"
#include "cpuperf_boot.h"
#include "boot_policy.h"
#include "errno.h"
#include "ich_probe.h"
#include "s2probe.h"
#include "exception.h"
#include "iodev.h"
#include "lifeline.h"
#include "malloc.h"
#include "native_kis.h"
#include "nvme_s1.h"
#include "hold_ondemand.h"
#include "hpm_arm.h"
#ifdef MON_DOCKCHANNEL
#include "dockchannel_uart.h"
#endif
#include "ob_settings.h"
#include "ob_settings_write.h"
#include "memory.h"
#include "adt.h"
#include "pmgr.h"
#include "soc/t6050/pmp_m5b_main.h"
#include "soc/t6050/pmp_m5c.h"
#include "wlan_up.h"
#ifdef TB_MON
#include "tbsvc/tbmon_glue.h"
#endif

#if defined(PMP_M5B) && !defined(RELEASE)
/* the IO seams of pmp_m5b_main_run (pmp_m5b_main.h): raw main-core reads and the witness wait */
/* macOS powers the PMP's two PMGR devices before the start (RTBuddy::powerOn -> enablePower: the node's
 * clock-gates/power-gates <0x1b 0x1c>); the M5B design never did. The states are printed before and after. */
static void pmp_power_main(void)
{
    pmgr_adt_power_report("/arm-io/pmp0", "pmp0 before");
    printf("pmp: pmgr_adt_power_enable(/arm-io/pmp0) = %d\n", pmgr_adt_power_enable("/arm-io/pmp0"));
    pmgr_adt_power_report("/arm-io/pmp0", "pmp0 after");
}

static u32 pmp_m5b_rd32_main(void *ctx, u64 pa)
{
    (void)ctx;
    /* the PTD dashboard answers 64-bit reads only: run pmp-m5c1-vote read PMP-STATUS/DVFS-STATE meta as 0 through
     * 32-bit reads while `rd64` of the same slots showed the firmware's timestamps */
    if (pa >= 0x284240000ULL && pa < 0x284244000ULL) {
        /* one 64-bit read per slot word: the two halves the caller asks for come from the same read (run
         * pmp-m5c1-final: a second read of the same word returned a zero low half) */
        static u64 last_pa = ~0ULL, last_val;
        u64 q = pa & ~7ULL;

        if (q != last_pa) {
            last_val = read64(q);
            last_pa = q;
        } else {
            last_pa = ~0ULL; /* the pair is complete: the next sample reads afresh */
        }
        return (u32)(last_val >> ((pa & 4) * 8));
    }
    return read32(pa);
}

static void pmp_m5b_wait_main(void *ctx, u32 ms)
{
    (void)ctx;
    mdelay(ms);
}
#endif

#if defined(PMP_M5C) && !defined(RELEASE)
/* the IO seams of the M5C1 pump (pmp_m5c.h); io->ctx is the struct pmp_m5b_devs pmp_m5c_main_run hands over
 * after the M5B preparation. The empty property fixture: every Advertise gets the size-0 reply. */
/* The standing PMP service (maintainer 2026-11-16): once `pmp-m5c` has served its pump, a vCPU's tick keeps answering the
 * firmware for as long as the image runs, the guest included: the system endpoints (ioreport, syslog, analytics)
 * through rtkit_recv and endpoint 0x20 through the same pump step. Gate, try-lock, bounded, no heap, no DART write
 * and no print in the tick: the buffers a runtime MEM_ALLOC gets come from a pool mapped at the start on the main
 * core, and the state goes out as one status line into the lifeline ring every PMP_SVC_STATUS_MS, with the
 * DVFS-STATE/PMP-STATUS dashboard slots and the DCS/SOC/CLPC-floor words read at that moment.
 * EXIT PATH: pmp_svc_stop() clears the gate and the tick does nothing more; a crashed or faulting session clears it
 * itself. The PMP keeps running until the machine resets (nothing here stops its CPU). The service is temporary:
 * the target is a guest PMP driver, and then the gate stays closed and the guest owns the mailbox. */
#define PMP_SVC_POOL 16u
#define PMP_SVC_BUF 0x4000u
#define PMP_SVC_STATUS_MS 2000u
#define PMP_SVC_BATCH 64u
static struct {
    u32 live, lock, dead;
    struct pmp_m5b_devs devs;
    struct pmp_m5c_state st;
    struct {
        u64 pa, dva;
        u8 used;
    } pool[PMP_SVC_POOL];
    u64 n_tick, n_app, n_refused, n_alloc, n_alloc_fail, n_free, n_adv;
    u64 due_ms;
} pmp_svc;

static int pmp_m5c_recv_main(void *ctx, u64 *msg, u32 timeout_ms)
{
    struct pmp_m5b_devs *d = ctx;
    u64 deadline = timeout_calculate(timeout_ms * 1000);
    struct rtkit_message m;

    while (!timeout_expired(deadline)) {
        int rc = rtkit_recv(d->rtk, &m);

        if (rc < 0)
            return -1; /* the IOP crashed */
        if (rc == 1 && m.ep == 0x20) {
            *msg = m.msg;
            return 1;
        }
        udelay(100);
    }
    return 0;
}

static int pmp_m5c_send_main(void *ctx, u64 msg)
{
    struct pmp_m5b_devs *d = ctx;
    struct rtkit_message m = {.ep = 0x20, .msg = msg};

    return rtkit_send(d->rtk, &m) ? 0 : -1;
}

static u64 pmp_m5c_dva_to_pa_main(void *ctx, u64 dva)
{
    struct pmp_m5b_devs *d = ctx;
    void *p = dart_translate(d->dart, dva);

    return p ? (u64)p : ~0ULL;
}

static int pmp_m5c_read_main(void *ctx, u64 pa, void *dst, u32 len)
{
    (void)ctx;
    memcpy(dst, (void *)pa, len);
    return 0;
}

static int pmp_m5c_write_main(void *ctx, u64 pa, const void *src, u32 len)
{
    (void)ctx;
    memcpy((void *)pa, src, len);
    return 0;
}

static u64 pmp_m5c_alloc_main(void *ctx, u32 size, u64 *dva)
{
    struct pmp_m5b_devs *d = ctx;
    struct rtkit_buffer bfr;

    if (__atomic_load_n(&pmp_svc.live, __ATOMIC_RELAXED)) {
        /* the standing service runs in a vCPU's tick: no heap, no DART write, a slot of the pool mapped at its start */
        for (u32 i = 0; i < PMP_SVC_POOL; i++)
            if (!pmp_svc.pool[i].used && size <= PMP_SVC_BUF) {
                pmp_svc.pool[i].used = 1;
                pmp_svc.n_alloc++;
                *dva = pmp_svc.pool[i].dva;
                return pmp_svc.pool[i].pa;
            }
        pmp_svc.n_alloc_fail++;
        return 0;
    }
    if (!rtkit_alloc_buffer(d->rtk, &bfr, size ? size : 1))
        return 0;
    *dva = bfr.dva;
    return (u64)bfr.bfr; /* the mapping is retained, MEM_FREE never unmaps */
}

static bool pmp_m5c_prop_main(void *ctx, const char *name, u32 nlen, const void **data, u32 *size)
{
    /* The firmware pulls its configuration by name; macOS answers from the nub's registry, which is the ADT node
     * /arm-io/pmp0/iop-pmp0-nub. Run pmp-m5c1-crash2: with every Advertise answered size 0 the PMP crashed right
     * after "pm-ptd-ranges", a property the node carries. The name is NUL-terminated (the pump checked). */
    int node = adt_path_offset(adt, "/arm-io/pmp0/iop-pmp0-nub");
    u32 len = 0;
    const void *val = node < 0 ? NULL : adt_getprop(adt, node, name, &len);

    (void)ctx;
    if (__atomic_load_n(&pmp_svc.live, __ATOMIC_RELAXED))
        pmp_svc.n_adv++; /* the tick prints nothing */
    else
        printf("adv %.*s %s%u\n", (int)nlen, name, val ? "" : "absent ", val ? len : 0); /* short: 400-odd lines */
    if (!val || !len)
        return false; /* unknown property: a size-0 Advertise reply */
    *data = val;
    *size = len;
    return true;
}

static u64 pmp_m5c_now_main(void *ctx)
{
    (void)ctx;
    return ticks_to_msecs(mrs(CNTPCT_EL0));
}

static void pmp_m5c_release_main(void *ctx, u64 dva)
{
    (void)ctx;
    for (u32 i = 0; i < PMP_SVC_POOL; i++)
        if (pmp_svc.pool[i].used && pmp_svc.pool[i].dva == dva) {
            pmp_svc.pool[i].used = 0;
            pmp_svc.n_free++;
        }
}

static struct pmp_m5c_io pmp_m5c_io_main = {.recv = pmp_m5c_recv_main,
                                            .send = pmp_m5c_send_main,
                                            .dva_to_pa = pmp_m5c_dva_to_pa_main,
                                            .read = pmp_m5c_read_main,
                                            .write = pmp_m5c_write_main,
                                            .alloc = pmp_m5c_alloc_main,
                                            .prop = pmp_m5c_prop_main,
                                            .now_ms = pmp_m5c_now_main,
                                            .ctx = NULL,
                                            .release = pmp_m5c_release_main};

/* Main core, after a `pmp-m5c` that served its pump and before the launch: the pool is mapped here, with the heap and
 * the DART the tick must not touch, the session goes quiet, and the gate opens. */
static void pmp_svc_start(void)
{
    const struct pmp_m5c_handover *h = pmp_m5c_last();
    u32 n = 0;

    if (!h->ok || __atomic_load_n(&pmp_svc.live, __ATOMIC_RELAXED))
        return;
    pmp_svc.devs = h->devs;
    pmp_svc.st = h->st;
    for (u32 i = 0; i < PMP_SVC_POOL; i++) {
        struct rtkit_buffer bfr;

        if (!rtkit_alloc_buffer(pmp_svc.devs.rtk, &bfr, PMP_SVC_BUF))
            break;
        pmp_svc.pool[i].pa = (u64)bfr.bfr;
        pmp_svc.pool[i].dva = bfr.dva;
        pmp_svc.pool[i].used = 0;
        n++;
    }
    for (u32 i = n; i < PMP_SVC_POOL; i++)
        pmp_svc.pool[i].used = 1; /* never handed out */
    pmp_m5c_io_main.ctx = &pmp_svc.devs;
    printf("pmp: standing service starts (pool %u x 0x%x, index %u); the tick answers from here on\n", n, PMP_SVC_BUF,
           pmp_svc.st.index);
    rtkit_set_quiet(pmp_svc.devs.rtk, true);
    __atomic_store_n(&pmp_svc.live, 1, __ATOMIC_RELEASE);
}

/* The exit path: the gate closes, the tick does nothing more. Safe from any core. */
void pmp_svc_stop(void)
{
    __atomic_store_n(&pmp_svc.live, 0, __ATOMIC_RELEASE);
}

/* the status line through the debug formatter (this unit's rule: no libc snprintf) */
static int __attribute__((format(printf, 3, 4))) pmp_svc_fmt(char *buf, u32 cap, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = dbg_vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return n;
}

/* Any vCPU, in its tick (el2_work.c). */
void pmp_svc_tick(u64 now_ms)
{
    struct rtkit_message m;
    char scratch[160];
    u64 due;

    if (!__atomic_load_n(&pmp_svc.live, __ATOMIC_ACQUIRE))
        return;
    if (__atomic_exchange_n(&pmp_svc.lock, 1, __ATOMIC_ACQUIRE))
        return; /* another vCPU is in it: never waited for */
    pmp_svc.n_tick++;
    for (u32 n = 0; n < PMP_SVC_BATCH; n++) {
        int rc = rtkit_recv(pmp_svc.devs.rtk, &m); /* answers the system endpoints itself */

        if (rc < 0) { /* the firmware crashed or a system message could not be handled: the service ends */
            pmp_svc.dead = 1;
            __atomic_store_n(&pmp_svc.live, 0, __ATOMIC_RELEASE);
            break;
        }
        if (rc == 0)
            break;
        if (m.ep != 0x20)
            continue;
        pmp_svc.n_app++;
        if (pmp_m5c_step(&pmp_m5c_io_main, m.msg, scratch, sizeof scratch, &pmp_svc.st) < 0)
            pmp_svc.n_refused++;
    }
    due = pmp_svc.due_ms;
    if (now_ms >= due) {
        char line[300];
        int n;

        pmp_svc.due_ms = now_ms + PMP_SVC_STATUS_MS;
        n = pmp_svc_fmt(line, sizeof line - 1,
                     "pmp: svc t=%lu live=%u dead=%u ticks=%lu app=%lu refused=%lu alloc=%lu/%lu fail=%lu adv=%lu idx=%u "
                     "status=0x%lx/0x%lx dvfs=0x%lx/0x%lx dcs=0x%08x soc=0x%08x floor=0x%08x",
                     now_ms, __atomic_load_n(&pmp_svc.live, __ATOMIC_RELAXED), pmp_svc.dead, pmp_svc.n_tick,
                     pmp_svc.n_app, pmp_svc.n_refused, pmp_svc.n_alloc, pmp_svc.n_free, pmp_svc.n_alloc_fail,
                     pmp_svc.n_adv, pmp_svc.st.index, read64(0x284240010ULL), read64(0x284240018ULL),
                     read64(0x284240080ULL), read64(0x284240088ULL), read32(0x280210400ULL), read32(0x280210000ULL),
                     read32(0x286704000ULL));
        if (n > 0 && n < (int)sizeof line - 1) {
            line[n] = '\n';
            if (iodev_console_trylock()) { /* the ring is written under the console lock; the tick never waits */
                lifeline_log_write(line, (size_t)n + 1);
                iodev_console_unlock();
            }
        }
    }
    __atomic_store_n(&pmp_svc.lock, 0, __ATOMIC_RELEASE);
}
#endif
#include "openboot_usb_handover.h"
#include "openboot_usb_manager.h"
#include "pmu_errcount.h"
#include "sideload_gate.h"
#include "sideload_main.h"
#include "smp.h"
#include "tso_actlr_try.h"
#include "tso_h2a.h"
#include "uefi_launch.h"
#include "ui.h"
#include "usb_ev.h"
#include "usb_diag.h"
#include "usb_watch.h"
#include "utils.h"

/* Until dbg_prepare accepts the region it may overlap live memory: no mailbox access before that. */
volatile struct dbg_mbox *dbg_main_mbox(void)
{
    return dbg_region_accepted ? dbg_mbox() : NULL;
}

void dbg_main_heartbeat(void)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    if (mb)
        mb->main_hb++;
}

void dbg_main_set_stage(u32 stage)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    if (mb)
        mb->main_stage = stage;
}

void dbg_main_set_guest_off(void)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    if (mb)
        mb->guest_off = 1;
}

bool dbg_main_gts_enabled(void)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    if (mb)
        return __atomic_load_n(&mb->gts_enable, __ATOMIC_ACQUIRE) != 0;
#ifdef CPUPERF_GTS_AUTO
    return true;
#else
    return false;
#endif
}

bool dbg_main_greq_words(u64 **req, u64 **ack)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    if (!mb)
        return false;
    *req = (u64 *)&mb->guard_req; /* the mailbox is a volatile struct; the host reads and writes these words only through __atomic builtins */
    *ack = (u64 *)&mb->guard_ack;
    return true;
}

void dbg_main_gts_host(u32 host)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    if (mb)
        __atomic_store_n(&mb->gts_host, host, __ATOMIC_RELEASE);
}

void dbg_main_wdt_redisarm_tick(void)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    if (mb)
        __atomic_fetch_add(&mb->wdt_redisarm_tick, 1, __ATOMIC_RELAXED);
}

/* Not inlined: lr is then the call site in the loop, and pc points into this function. */
void __attribute__((noinline)) main_checkpoint(void)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    u64 pc, sp, fp, lr;

    if (!mb)
        return;
    asm volatile("adr %0, .\n\tmov %1, sp\n\tmov %2, x29\n\tmov %3, x30"
                 : "=r"(pc), "=r"(sp), "=r"(fp), "=r"(lr));
    static u32 seen_sessions;

    if (mb->host_sessions != seen_sessions) { /* where in the boot the host attached, for a log that stops there */
        seen_sessions = mb->host_sessions;
        printf("dbg: host session %u hb %u\n", seen_sessions, mb->main_hb);
    }
    mb->main_ctx.kind = DBG_CTX_CHECKPOINT;
    mb->main_ctx.pc = pc;
    mb->main_ctx.sp = sp;
    mb->main_ctx.x[29] = fp;
    mb->main_ctx.x[30] = lr;
    __atomic_store_n(&mb->main_ctx_seq, mb->main_ctx_seq + 1, __ATOMIC_RELEASE);
    mb->main_hb++;
}

void dbg_main_fault_park(struct exc_info *ctx)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    if (mb) {
        volatile struct dbg_ctx *f = &mb->main_ctx;

        for (int i = 0; i < 31; i++)
            f->x[i] = ctx->regs[i];
        /* the handler entered on SP_EL2 at the faulting sp, unless the fault was taken on SP_EL0 */
        f->sp = (ctx->spsr & 1) ? (u64)ctx + SIZEOF_EXC_INFO : mrs(SP_EL0);
        f->pc = ctx->elr;
        f->elr = ctx->elr;
        f->cpsr = (u32)ctx->spsr;
        f->spsr = ctx->spsr;
        f->esr = ctx->esr;
        f->far = ctx->far;
        f->t = mrs(CNTPCT_EL0);
        f->kind = DBG_CTX_FAULT;
        __atomic_store_n(&mb->main_ctx_seq, mb->main_ctx_seq + 1, __ATOMIC_RELEASE);
        mb->main_stage = DBG_STAGE_PARKED;
    }
    for (;;)
        sysop("wfe");
}

static void __attribute__((format(printf, 5, 6)))
reply(u32 seq, s32 status, u64 r0, u64 r1, const char *fmt, ...)
{
    char text[256];
    va_list ap;

    va_start(ap, fmt);
    dbg_vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    dbg_mbox_answer(dbg_mbox(), seq, status, r0, r1, text);
}

static u64 or_default(u64 v, u64 def)
{
    return v ? v : def;
}

_Static_assert(DBG_UEFI_FLAG_ZC_OFF == UEFI_FLAG_ZC_OFF, "the monitor's zc=0 bit is the launcher's");
_Static_assert(DBG_UEFI_FLAG_SECBOOT == UEFI_FLAG_SECBOOT, "the monitor's ob.secureboot bit is the launcher's");

/* arg: fd, fd size, entry (0: the one the staged FD names), fv, fv size, mode (UEFI_MODE_*, plus UEFI_FLAG_* above
 * the low byte); 0 selects the bring-up default, EL1 for the mode, and for the fv the one at the same offset from fd */
static void cmd_uefi(const struct dbg_mbox_req *r, bool launch)
{
    u64 fd = or_default(r->arg[0], OB_FD_BASE);
    u64 fd_size = or_default(r->arg[1], UEFI_FD_SIZE_DEFAULT);
    u64 fv = or_default(r->arg[3], fd + UEFI_FV_OFF_DEFAULT);
    u64 fv_size = or_default(r->arg[4], UEFI_FV_SIZE_DEFAULT);
    /* the low byte is the mode, the flags above it ride through to uefi_prepare and uefi_launch unchanged */
    int mode = or_default(r->arg[5] & UEFI_MODE_MASK, UEFI_MODE_EL1) | (int)(r->arg[5] & ~(u64)UEFI_MODE_MASK);
    u64 entry = 0;
    const char *why = uefi_entry_for(r->arg[2], fd, fd_size, fv, fv_size, &entry);
    struct boot_launch_policy policy;
    const char *bad = r->text[0] ? boot_launch_parse(r->text, &policy) : NULL;
    int rc;
    u64 handoff;

    if (bad) {
        reply(r->seq, -EINVAL, 0, 0, "%s: nothing prepared, nothing launched", bad);
        return;
    }
    if (why) {
        reply(r->seq, -1, 0, 0, "no entry: %s", why);
        return;
    }
#ifdef RELEASE
    if (r->text[0] && policy.dbg_give) {
        reply(r->seq, -EINVAL, 0, 0, "dbgcore=give is for test builds, not RELEASE: nothing prepared, nothing launched");
        return;
    }
#endif
    uefi_set_give_dbg_core(launch && r->text[0] && policy.dbg_give);
    /* the record of this command only: set before the handoff is built, dropped when the command is over (a launch that comes back was refused) */
    uefi_set_monitor_policy(r->text[0] && policy.has_target ? &policy : NULL);
    rc = uefi_prepare(fd, fd_size, entry, fv, fv_size, mode);
    handoff = rc < 0 ? 0 : uefi_last_handoff();

    if (rc < 0 || !launch) {
        uefi_set_give_dbg_core(false);
        uefi_set_monitor_policy(NULL);
        reply(r->seq, rc < 0 ? rc : 0, handoff, rc < 0 ? 0 : rc,
              "prepare rc=%d handoff=0x%lx TotalSize=%u", rc < 0 ? rc : 0, handoff,
              rc < 0 ? 0 : rc);
        return;
    }
    /* LAUNCHING before the reply: a post landing after it is refused, not accepted and never
     * answered. The reply goes out before the jump: the debug core must not wait on a core that
     * is leaving. */
    dbg_main_set_stage(DBG_STAGE_LAUNCHING);
    reply(r->seq, 0, entry, handoff, "launching entry=0x%lx handoff=0x%lx", entry, handoff);
    uefi_launch(fd, fd_size, entry, fv, fv_size, mode);
    uefi_set_give_dbg_core(false);
    uefi_set_monitor_policy(NULL);
    dbg_main_set_stage(DBG_STAGE_MAINLOOP);
}

#define SYSREG_READER(name, enc, f0, f1) \
    static u64 rd_##enc(void)            \
    {                                    \
        return mrs(enc);                 \
    }
DBG_SYSREGS(SYSREG_READER)

#define SYSREG_ROW(name, enc, f0, f1) {name, #enc, rd_##enc, {f0, f1}},
static const struct dbg_sysreg sysregs[] = {DBG_SYSREGS(SYSREG_ROW)};

/* the several-line replies of nvram, bootvol, altboot and obset: the text goes to the mailbox as it is, not through reply() */
static char mon_text[1900]; /* below rsp_text */

static void cmd_bootmac(const struct dbg_mbox_req *r)
{
    int rc = r->cmd == DBG_CMD_NVRAM    ? bootmac_cmd_nvram(mon_text, sizeof mon_text)
             : r->cmd == DBG_CMD_ALTBOOT ? bootmac_cmd_altboot(r->arg[0], mon_text, sizeof mon_text)
                                         : bootmac_cmd_bootvol(mon_text, sizeof mon_text);

    dbg_mbox_answer(dbg_mbox(), r->seq, rc, 0, 0, mon_text);
}

/* obset with no text: the settings of the ADT copy, several lines like nvram (read only). With the text "<name> <value or -d>" the settings
 * writer: arg[0] 0 plans and prints the token, the plan's token writes (-d deletes the variable). */
static void cmd_obset(const struct dbg_mbox_req *r)
{
    static const u8 guid[16] = OB_NV_GUID;
    char text[sizeof r->text];
    struct nvb_var v = {guid, text, NULL};
    u32 i = 0;
    int rc;

    if (!r->text[0]) {
        ob_settings_show(ob_settings_boot(), mon_text, sizeof mon_text);
        dbg_mbox_answer(dbg_mbox(), r->seq, 0, 0, 0, mon_text);
        return;
    }
    dbg_memmove(text, r->text, sizeof text);
    text[sizeof text - 1] = 0;
    while (text[i] && text[i] != ' ')
        i++;
    if (text[i])
        text[i++] = 0;
    v.value = text + i;
    if (!v.value[0]) {
        dbg_mbox_answer(dbg_mbox(), r->seq, -1, 0, 0, "obset: name and value (or -d) needed\n");
        return;
    }
    if (v.value[0] == '-' && v.value[1] == 'd' && !v.value[2])
        v.value = NULL;
    rc = ob_settings_commit(&v, 1, r->arg[0], false, mon_text, sizeof mon_text);
    dbg_mbox_answer(dbg_mbox(), r->seq, rc < 0 ? rc : 0, 0, 0, mon_text);
}

/* The TADFU interface (the mailbox's sl_ready, dbg_sideload.h) is shown only while the main core has nothing to bring up for the debug loop (sideload_gate.h): a push
 * that overlapped the boot-time bring-up of usb-drd2, the MTP coprocessor or the menu's first paint died on hardware (runs sl-b, sl-c30, sl-c33). */
static struct sl_gate sl_gate;

/* A command that runs a bring-up back to back (usb2 start, usb2 tick) withdraws the interface before it starts; the loop shows it again once it is through. */
static void sl_gate_withdraw(void)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    sl_gate_close(&sl_gate);
    if (mb)
        mb->sl_ready = 0;
}

static void sl_gate_poll(volatile struct dbg_mbox *mb)
{
    const char *usb = "not started", *mtp = "off (no ui)";
    struct sl_gate_in in;
    bool ui = ui_enable && ui_ok; /* without a UI the loop's ui_tick returns at once: nothing starts there, nothing is flushed */

    in.usb_settled = openboot_usb_settled(&usb);
    in.mtp_settled = !ui || ui_mtp_settled(&mtp);
    in.policy_decided = uefi_autoboot_decided();
    in.ui_idle = !ui || !ui_dirty_pending();
    in.bringup_running = openboot_usb_bringup_running();
    switch (sl_gate_step(&sl_gate, &in)) {
        case SL_GATE_OPENED:
            mb->sl_ready = 1; /* the TADFU target answers its doorbell from here */
            printf("sideload: TADFU ready (usb-drd2 %s, mtp %s)\n", usb, mtp);
            break;
        case SL_GATE_SHUT:
            if (mb->sl_ready) /* a bring-up began (a re-plug init): written on the change only, the debug core reads this line */
                mb->sl_ready = 0;
            break;
        default:
            break;
    }
}

void dbg_mbox_service(void)
{
    static u32 last_served;
    struct dbg_mbox_req r;
    u64 x0;
    void *p;
    int rc;

    if (!dbg_main_mbox() || !dbg_mbox_take(dbg_mbox(), &last_served, &r))
        return;

    switch (r.cmd) {
        case DBG_CMD_LOG_CLEAR:
            lifeline_log_clear();
            reply(r.seq, 0, 0, 0, "log cleared");
            break;
        case DBG_CMD_LOG_SYNC:
            /* a non-zero epoch also calibrates the log clock */
#ifdef NVME_NO_WRITE
            /* no write path in this image: only the clock calibration runs, nothing touches the disk */
            lifeline_disk_sync(r.arg[0]);
            reply(r.seq, -1, 0, 0, "log-sync: write path compiled out");
#else
            if (lifeline_disk_sync(r.arg[0]))
                reply(r.seq, 0, 0, 0, "log sync ok");
            else
                reply(r.seq, -1, 0, 0, "log sync failed");
#endif
            break;
        case DBG_CMD_UEFI_PREPARE:
            cmd_uefi(&r, false);
            break;
        case DBG_CMD_UEFI_LAUNCH:
#ifdef AGX_FWBOOT
            /* `agxfw boot` leaves the gfx-ASC firmware running on EL2-owned buffers: no guest in the same boot */
            if (agx_fwboot_attempted()) {
                reply(r.seq, -1, 0, 0, "uefi launch: refused: agxfw boot ran in this boot (GPU firmware live on EL2 memory); reset first");
                break;
            }
#endif
            cmd_uefi(&r, true);
            break;
        case DBG_CMD_CALL:
            /* EL2's identity map of RAM is execute-never outside the image (EL2_DRAM_XN): code the host left in RAM runs
             * through its REGION_RX_EL1 view. */
            if (!mmu_exec_call_ok(r.arg[0])) {
                reply(r.seq, -EFAULT, 0, 0, "call: 0x%lx is outside the exec pool and the image (see execpool)", r.arg[0]);
                break;
            }
            mmu_exec_prepare(r.arg[0]);
            x0 = ((u64(*)(u64, u64, u64, u64, u64))mmu_exec_addr(r.arg[0]))(r.arg[1], r.arg[2], r.arg[3], r.arg[4],
                                                                          r.arg[5]);
            reply(r.seq, 0, x0, 0, "x0=0x%lx", x0);
            break;
        case DBG_CMD_ALLOC:
            p = memalign(r.arg[1] ? r.arg[1] : 64, r.arg[0]);
            if (p)
                reply(r.seq, 0, (u64)p, 0, "0x%lx", (u64)p);
            else
                reply(r.seq, -ENOMEM, 0, 0, "alloc failed");
            break;
        case DBG_CMD_FREE:
            free((void *)r.arg[0]);
            reply(r.seq, 0, 0, 0, "freed");
            break;
        case DBG_CMD_SMP_START:
            smp_start_secondaries();
            reply(r.seq, 0, smp_online_count(), smp_cpu_count(), "online %u/%u", smp_online_count(),
                  smp_cpu_count());
            break;
        case DBG_CMD_USB2_START:
            /* every step is in the boot log before it runs; no reply if the SoC wedges in one */
            sl_gate_withdraw();
            rc = openboot_usb2_start();
            reply(r.seq, rc, rc, 0, "usb2 start rc=%d (steps in the boot log)", rc);
            break;
        case DBG_CMD_USB2_TICK:
            sl_gate_withdraw();
            rc = openboot_usb2_tick();
            reply(r.seq, rc < 0 ? rc : 0, rc, 0, "usb2 tick rc=%d", rc);
            break;
        case DBG_CMD_SYSREGS: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            dbg_sysregs_format(text, sizeof text, sysregs, sizeof sysregs / sizeof sysregs[0]);
            dbg_mbox_answer(dbg_mbox(), r.seq, 0, 0, 0, text);
            break;
        }
        case DBG_CMD_EL1PROBE:
        case DBG_CMD_EL1PROBE_RESET: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            rc = el1_probe_run(text, sizeof text, r.cmd == DBG_CMD_EL1PROBE_RESET);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, text);
            break;
        }
        case DBG_CMD_EL1PROBE_HACR: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            rc = el1_probe_hacr(text, sizeof text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, text);
            break;
        }
        case DBG_CMD_ICHPROBE: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            rc = ich_probe_run(text, sizeof text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, text);
            break;
        }
        case DBG_CMD_ICHPROBE_SMP: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            rc = ich_probe_smp(r.arg[1] ? (int)(r.arg[0] < 255 ? r.arg[0] : 255) : -1, text, sizeof text); /* arg[1]: a cpu was named */
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, text);
            break;
        }
        case DBG_CMD_CPUSCAN: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            rc = cpuscan_run(r.arg[0] < MAX_CPUS ? (int)r.arg[0] : -1, text, sizeof text); /* no truncation to a valid cpu */
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, text);
            break;
        }
        case DBG_CMD_CPUSCAN_PROD: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            rc = cpuscan_prod_run(r.arg[0] < MAX_CPUS ? (int)r.arg[0] : -1, text, sizeof text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, text);
            break;
        }
#ifdef AGX_FWBOOT
        case DBG_CMD_AGXFW_BOOT:
        case DBG_CMD_AGXFW_POLL:
        case DBG_CMD_AGXFW_STAT:
        case DBG_CMD_AGXFW_LOG:
        case DBG_CMD_AGXFW_DUMP:
        case DBG_CMD_AGXFW_DEVCTL:
        case DBG_CMD_AGXFW_DMRING:
        case DBG_CMD_AGXFW_NOP:
        case DBG_CMD_AGXFW_KICK:
        case DBG_CMD_AGXFW_GPUON:
        case DBG_CMD_AGXFW_RECOVER:
        case DBG_CMD_AGXFW_RENDER:
        case DBG_CMD_AGXFW_PWRSRC:
        case DBG_CMD_AGXFW_DVFS:
        case DBG_CMD_AGXFW_STOP:
        case DBG_CMD_AGXFW_RESTART:
        case DBG_CMD_AGXFW_KERN: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];
            u64 log_addr = 0, log_len = 0;
            u32 sub = r.cmd == DBG_CMD_AGXFW_BOOT ? AGXFW_BOOT : r.cmd == DBG_CMD_AGXFW_POLL ? AGXFW_POLL :
                      r.cmd == DBG_CMD_AGXFW_STAT ? AGXFW_STAT : r.cmd == DBG_CMD_AGXFW_DUMP ? AGXFW_DUMP : r.cmd == DBG_CMD_AGXFW_DEVCTL ? AGXFW_DEVCTL :
                      r.cmd == DBG_CMD_AGXFW_DMRING ? AGXFW_DMRING : r.cmd == DBG_CMD_AGXFW_NOP ? AGXFW_NOP : r.cmd == DBG_CMD_AGXFW_KICK ? AGXFW_KICK : r.cmd == DBG_CMD_AGXFW_GPUON ? AGXFW_GPUON : r.cmd == DBG_CMD_AGXFW_KERN ? AGXFW_KERN : r.cmd == DBG_CMD_AGXFW_RECOVER ? AGXFW_RECOVER : r.cmd == DBG_CMD_AGXFW_RENDER ? AGXFW_RENDER : r.cmd == DBG_CMD_AGXFW_PWRSRC ? AGXFW_PWRSRC : r.cmd == DBG_CMD_AGXFW_DVFS ? AGXFW_DVFS : r.cmd == DBG_CMD_AGXFW_STOP ? AGXFW_STOP : r.cmd == DBG_CMD_AGXFW_RESTART ? AGXFW_RESTART : AGXFW_LOG;

            /* the GPU belongs to the guest's driver once a launch has run: the same el2-resident gate as tsoh2a */
            if (sub != AGXFW_LOG && sub != AGXFW_DUMP && sub != AGXFW_PWRSRC && dbg_main_mbox()->el2_vcpus) {
                dbg_mbox_answer(dbg_mbox(), r.seq, -1, 0, 0,
                                "agxfw: refused: a guest launch has run (el2 resident); nothing read or written");
                break;
            }
            rc = agx_fwboot_cmd(sub, r.arg[0], r.arg[1], text, sizeof text, &log_addr, &log_len);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, log_addr, log_len, text);
            break;
        }
#endif
#ifdef TSO_GUEST
        case DBG_CMD_TSOH2A: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            /* the probe is read-only, but running rows on cores that hold a guest is not: refuse once the EL2
             * layer is resident (a uefi prepare/launch has run), the debug side gates on the same word */
            if (dbg_main_mbox()->el2_vcpus) {
                dbg_mbox_answer(dbg_mbox(), r.seq, -1, 0, 0,
                                "tsoh2a: refused: a guest launch has run (el2 resident); D0 is read-only before any launch");
                break;
            }
            rc = tso_h2a_run(text, sizeof text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, tso_h2a_rows_addr(), 0, text);
            break;
        }
        case DBG_CMD_ACTLR_TRY: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            /* the transient write-and-restore probe of this core's EL2 bank: the command is served
             * only in MAINLOOP (the hold), so no guest vCPU can be running on this core */
            rc = tso_actlr_try_run(text, sizeof text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, text);
            break;
        }
#endif
#ifdef NVME_S1_KC_START
        case DBG_CMD_NVME_S1_KC_START: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            /* the one-shot KC/arex ANS start: served only while this core is parked in the halting image's
             * wfe loop (dbg_cmd_allowed admits the command in PARKED only), so no launch machinery runs
             * concurrently; the text carries the per-stage lines */
            rc = nvme_s1_kc_run(text, sizeof text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, text);
            break;
        }
#endif
#ifdef SMC_PROBE_UI
        case DBG_CMD_CPUPERF_START: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            rc = cpuperf_probe_start(text, sizeof text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, text);
            break;
        }
#endif
#ifdef CPUPERF_FANS
        case DBG_CMD_CPUPERF_FANS_AUTO:
        case DBG_CMD_CPUPERF_FANS_CURVE:
        case DBG_CMD_CPUPERF_FANS_HYBRID:
        case DBG_CMD_CPUPERF_FANS_MAX: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            rc = cpuperf_mon_fans(r.cmd == DBG_CMD_CPUPERF_FANS_AUTO ? 0u : r.cmd == DBG_CMD_CPUPERF_FANS_CURVE ? 1u : r.cmd == DBG_CMD_CPUPERF_FANS_HYBRID ? 3u : 2u, text, sizeof text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, text);
            break;
        }
#endif
#ifdef CPUPERF_SMC_POKE
        case DBG_CMD_CPUPERF_SMC_READ: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            rc = cpuperf_mon_smc(r.text, text, sizeof text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, text);
            break;
        }
#endif
#ifdef CPUPERF_RAISE
        case DBG_CMD_CPUPERF_RAISE: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            rc = cpuperf_mon_raise(r.arg[0], r.arg[1], text, sizeof text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, text);
            break;
        }
        case DBG_CMD_CPUPERF_APSC_OFF:
        case DBG_CMD_CPUPERF_APSC_ON: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            rc = cpuperf_mon_apsc(r.arg[0], r.cmd == DBG_CMD_CPUPERF_APSC_OFF, text, sizeof text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, text);
            break;
        }
        case DBG_CMD_CPUPERF_UNLATCH: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            rc = cpuperf_mon_unlatch(text, sizeof text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, text);
            break;
        }
        case DBG_CMD_CPUPERF_BIAS: {
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            rc = cpuperf_mon_bias((s64)r.arg[0], text, sizeof text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, text);
            break;
        }
#endif
        case DBG_CMD_NVRAM:
        case DBG_CMD_BOOTVOL:
        case DBG_CMD_ALTBOOT:
            cmd_bootmac(&r);
            break;
        case DBG_CMD_PMU_ERRCOUNT:
            rc = pmu_errcount_show(mon_text, sizeof mon_text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, mon_text);
            break;
#ifdef TB_MON
        case DBG_CMD_TB:
            rc = tbmon_glue_run(r.text, mon_text, sizeof mon_text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, mon_text);
            break;
#endif
        case DBG_CMD_HPM_VDM:
            rc = hpm_arm_vdm(mon_text, sizeof mon_text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, mon_text);
            break;
        case DBG_CMD_HPM:
            rc = hpm_arm_show(mon_text, sizeof mon_text);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, mon_text);
            break;
        case DBG_CMD_OBSET:
            cmd_obset(&r);
            break;
        case DBG_CMD_BOOT_AUTO:
            if (uefi_boot_auto())
                reply(r.seq, 0, 0, 0, "boot auto: debug hold released, the stored settings policy runs after the usual delay (console: boot: policy ...)");
            else
                reply(r.seq, -EINVAL, 0, 0, "boot auto: this boot is not held (no debug verdict), nothing changed");
            break;
        case DBG_CMD_SIDELOAD_FD: {
            char msg[240];
            struct sl_fd_plan fdp;
            struct dbg_mbox_req l = r;

            rc = sideload_fd_stage(&r, msg, sizeof msg, &fdp);
            if (rc != 1) {
                reply(r.seq, rc < 0 ? rc : 0, 0, 0, "%s", msg);
                break;
            }
            /* the FD is in place: the launch machinery as `uefi launch` runs it (EL1 under the EL2 layer, the entry the FD names), the window of the
             * FD the sideload put there. arg[5] keeps the zc=0 flag. */
            l.arg[0] = fdp.fd_base;
            l.arg[1] = fdp.fd_size;
            l.arg[2] = 0;
            l.arg[3] = fdp.fv_base;
            l.arg[4] = fdp.fv_size;
            printf("%s\n", msg);
            cmd_uefi(&l, true);
            break;
        }
        case DBG_CMD_SIDELOAD_IMAGE: {
            char msg[240];

            rc = sideload_image_stage(&r, msg, sizeof msg);
            if (rc != 1) {
                reply(r.seq, rc < 0 ? rc : 0, 0, 0, "%s", msg);
                break;
            }
            /* LAUNCHING before the reply, as cmd_uefi does: a post landing after it is refused, not accepted and never answered */
            dbg_main_set_stage(DBG_STAGE_LAUNCHING);
            reply(r.seq, 0, 0, 0, "%s", msg);
            printf("%s\n", msg);
            if (!sideload_stop_debug_core()) {
                /* the core is back with a new link; the reply promised a handover that did not happen, the console says so */
                next_stage.entry = NULL;
                dbg_main_set_stage(DBG_STAGE_MAINLOOP);
                printf("sideload image: the debug core did not stop, nothing changed\n");
                break;
            }
            /* the host stack's xHCIs run on rings in this image's .bss, which the new image clears: halted last, once the handover cannot be undone */
            sideload_stage(SL_ST_XHCI);
            rc = usb_raw_quiesce_all();
            if (rc < 0)
                printf("sideload image: a host xHCI did not halt (rc %d), going on\n", rc);
            /* the MTP coprocessor's shutdown handshake and the record the new image reads (what stays running there, what was stopped) */
            sideload_handover_agents(rc);
            break;
        }
        case DBG_CMD_TEST_HANG:
            reply(r.seq, 0, 0, 0, "main core hanging");
            msr(DAIF, 0xf << 6);
            for (;;)
                ;
        case DBG_CMD_TEST_FAULT:
            reply(r.seq, 0, 0, 0, "main core faulting");
            read64(0x8);
            break;
#if defined(PMP_M5B) && !defined(RELEASE)
        case DBG_CMD_PMP_M5B_START: {
            /* the main-core half of `pmp-m5b` (src/soc/t6050/pmp_m5b_main.c): dart adoption, the sole RUN through
             * rtkit_boot_bounded and the witnesses. ASC/RTKit/DART/IOVA run here, never on the debug core. */
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];

            pmp_power_main();
            pmp_m5b_main_run(text, sizeof text, pmp_m5b_rd32_main, pmp_m5b_wait_main, NULL);
            dbg_mbox_answer(dbg_mbox(), r.seq, 0, 0, 0, text);
            break;
        }
#endif
#if defined(PMP_M5C) && !defined(RELEASE)
        case DBG_CMD_PMP_M5C_START: {
            /* the main-core half of `pmp-m5c` (src/soc/t6050/pmp_m5c.c): the M5B preparation, the sole RUN, the endpoint-0x20
             * ApplePMPv2 pump and the witnesses. ASC/RTKit/DART/IOVA run here, never on the debug core. */
            static char text[sizeof ((struct dbg_mbox *)0)->rsp_text];
            struct pmp_m5c_io *iop = &pmp_m5c_io_main;

            pmp_power_main();
            pmp_m5c_main_run(text, sizeof text, iop, pmp_m5b_rd32_main, pmp_m5b_wait_main, NULL);
            pmp_svc_start(); /* a run that served its pump leaves the firmware to the tick */
            dbg_mbox_answer(dbg_mbox(), r.seq, 0, 0, 0, text);
            break;
        }
#endif
#ifdef WLAN_UP
        case DBG_CMD_WLAN_UP:
        case DBG_CMD_WLAN_PORT:
        case DBG_CMD_WLAN_CFG:
        case DBG_CMD_WLAN_LOG:
        case DBG_CMD_WLAN_ROM:
        case DBG_CMD_WLAN_BOOT:
        case DBG_CMD_WLAN_STAT:
        case DBG_CMD_WLAN_REENUM:
        case DBG_CMD_WLAN_FN: {
            static char *text; /* heap: the image's .bss has no room for it */
            const u32 text_cap = sizeof ((struct dbg_mbox *)0)->rsp_text;

            if (!text)
                text = malloc(text_cap);
            if (!text) {
                reply(r.seq, -ENOMEM, 0, 0, "no memory");
                break;
            }
            rc = wlan_up_cmd(r.cmd - DBG_CMD_WLAN_UP, r.arg[0], r.arg[4] != 0, r.arg[4] > 1 ? r.arg[1] : 0, r.arg[4] > 2 ? r.arg[2] : 0, text, text_cap);
            dbg_mbox_answer(dbg_mbox(), r.seq, rc, 0, 0, text);
            break;
        }
#endif
        default:
            reply(r.seq, -EINVAL, 0, 0, "unknown command %u", r.cmd);
            break;
    }
}

#ifdef DBG_TEST_HANG_MAIN
static void dbg_print_heartbeat(volatile struct dbg_mbox *mb)
{
    const volatile struct dbg_crash_rec *crash = (void *)(DBG_REGION_BASE + DBG_CRASH_OFF);

    printf("dbgcore: hb=%lu state=%u crashes=%u\n", mb->dbg_hb, mb->dbg_state, crash->count);
}

/* M1.0: the debug core must keep running while the main core is stuck */
static void dbg_test_hang_main(volatile struct dbg_mbox *mb)
{
    u64 daif = mrs(DAIF);

    dbg_print_heartbeat(mb);
    printf("test: main core spinning 30 s\n");
    msr(DAIF, 0xf << 6);
    u64 timeout = timeout_calculate(30 * 1000 * 1000);
    while (!timeout_expired(timeout))
        ;
    msr(DAIF, daif);
    dbg_print_heartbeat(mb);
}
#endif

void dbg_main_loop(void)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    u32 sessions = 0;
    bool first_pass = true;

    if (mb) {
        dbg_main_set_stage(DBG_STAGE_MAINLOOP);
        mb->main_hb++;
        /* sl_ready stays 0 here: the loop below sets it once the boot-time bring-up is through (sl_gate_poll). An earlier push raced the boot and wedged the link (hw runs sl-b, sl-c30, sl-c33) */
#ifdef DBG_TEST_HANG_MAIN
        dbg_test_hang_main(mb);
#endif
    }

    for (;;) {
        ui_tick();
        dbg_mbox_service();
        if (next_stage.entry) /* `sideload image` armed the handover and the debug core is off: the next-stage tail of openboot_main runs */
            return;
        uefi_autoboot_poll();
        uefi_ans_service(); /* a refused start leaves S1 up, and the menu can stay for minutes before the next one */
        main_checkpoint();
        hpm_arm_poll(); /* hpm0's port state at HPM_POLL_MS: a change is logged, a port stuck CC-only is armed again (hpm_arm.h) */
        hold_ondemand_service(); /* a debugusb record the poll found in a dark boot: the debug core starts now, outside the poll (hold_ondemand.h) */
        if (!mb)
            continue;
#if DBG_GADGET
        usb_watch_poll(); /* the debug core's USB counters, on the console when one changes */
#endif
#ifdef MON_DOCKCHANNEL
        dockchannel_uart_diag_poll(); /* the monitor transport on the FIFO: its registers and counters, one line a second (dockch_diag_core.h) */
#endif
        native_kis_report(); /* the native service's published/failed/withdrawn, once each, from the debug core's mailbox fields */
#if DBG_GADGET
        usb_diag_poll();  /* the link's vital signs, one line a second when they changed (the debug core's heartbeat, the OUT endpoint, the controller): the screen shows them with the link dead */
        usb_ev_poll();    /* the link's events (disconnect, reset, restart and who asked, command failures, session open and close) on the screen and the console */
#endif
#ifdef DBG_INLINE
        dbg_poll_once(dbg_now());
#endif
#ifdef TB_DP_VIDEO
        tbmon_glue_idle(); /* an attached dcpext0 session (tb dpx) is served between commands: syslog / ioreport acks, AFK rings, port calls */
#endif
        /* the debug hold is up (dbg_prepare started the debug core: a dark boot leaves it stopped) and the loop has been through once. Not at entry: an
         * object that dies in its first pass must still reach iBoot's recovery fallback (pmu_errcount.h) */
        if (first_pass && dbg_mbox_core_up(mb))
            pmu_errcount_stable(PMU_EC_HOLD_UP);
        first_pass = false;
        sl_gate_poll(mb);
        u32 now_sessions = mb->host_sessions;
        if (!sessions && now_sessions)
            ui_host_contact();
        sessions = now_sessions;
    }
}
