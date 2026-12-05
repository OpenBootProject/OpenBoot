// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avdkmd core: guard, log, common step plumbing, identity (T3.2 step 2 + T4 S5) and init (T3.2 steps 3, 5, 7, 8, 10). */
#include "avd_core.h"

#define MS 1000u

void avd_dev_init(struct avd_dev *d, const struct avd_ops *ops)
{
    u8 *p = (u8 *)d;
    u32 i;
    for (i = 0; i < sizeof(*d); i++)
        p[i] = 0;
    d->ops = *ops;
    d->state = AVD_S_NEW;
}

/* ---- result / log ---- */

void avd_begin(struct avd_dev *d, struct avd_result *res)
{
    u8 *p = (u8 *)res;
    u32 i;
    for (i = 0; i < sizeof(*res); i++)
        p[i] = 0;
    res->version = 1;
    d->res = res;
}

void avd_msg(struct avd_dev *d, const char *msg)
{
    u32 i;
    for (i = 0; i + 1 < AVD_MSG_MAX && msg[i]; i++)
        d->res->msg[i] = msg[i];
    d->res->msg[i] = 0;
}

void avd_log(struct avd_dev *d, u32 kind, u64 pa, u32 val)
{
    struct avd_result *r = d->res;
    if (r->nlog >= AVD_LOG_MAX) {
        r->dropped++;
        return;
    }
    r->log[r->nlog].pa = pa;
    r->log[r->nlog].val = val;
    r->log[r->nlog].kind = kind;
    r->nlog++;
}

u32 avd_finish(struct avd_dev *d, u32 status)
{
    struct avd_result *r = d->res;
    r->status = status;
    r->state = (u32)d->state;
    r->violations = d->violations;
    if (d->have_fab0 || d->have_ps0)
        r->flags |= AVD_FL_POWERED_BY_US;
    return status;
}

u32 avd_refuse(struct avd_dev *d, u32 status, const char *msg)
{
    avd_msg(d, msg);
    return avd_finish(d, status);
}

/* ---- guarded access (R1, R2) ---- */

static int pa_pmgr(u64 pa) { return pa == PMGR_FAB1_SOC || pa == PMGR_AVD_SYS; }
static int pa_avd(u64 pa)
{
    return (pa >= AVD_B && pa + 4 <= AVD_B + AVD_SPAN) || (pa >= AVD_DKEY && pa + 4 <= AVD_DKEY + AVD_DKEY_SPAN);
}

static int access_ok(struct avd_dev *d, u64 pa)
{
    if (pa & 3) {
        d->violations++;
        return 0;
    }
    if (pa_pmgr(pa))
        return 1;
    if (pa_avd(pa) && d->avd_ok)
        return 1;
    d->violations++;
    return 0;
}

static u32 rd_q(struct avd_dev *d, u64 pa)
{
    return access_ok(d, pa) ? d->ops.rd32(d->ops.ctx, pa) : 0;
}

static void wr_q(struct avd_dev *d, u64 pa, u32 v)
{
    if (access_ok(d, pa))
        d->ops.wr32(d->ops.ctx, pa, v);
}

u32 avd_rd(struct avd_dev *d, u64 pa)
{
    u32 v = rd_q(d, pa);
    if (d->res)
        avd_log(d, AVD_LK_READ, pa, v);
    return v;
}

void avd_wr(struct avd_dev *d, u64 pa, u32 v)
{
    wr_q(d, pa, v);
    if (d->res)
        avd_log(d, AVD_LK_WRITE, pa, v);
}

void avd_delay(struct avd_dev *d, u32 us)
{
    d->slept_us += us;
    d->ops.delay_us(d->ops.ctx, us);
}

u64 avd_now_us(struct avd_dev *d) { return d->ops.now_us ? d->ops.now_us(d->ops.ctx) : d->slept_us; }

int avd_poll(struct avd_dev *d, u64 pa, u32 mask, u32 want, u32 iters, u32 step_us, u32 *last)
{
    u32 i, v = 0;
    for (i = 0; i < iters; i++) {
        v = rd_q(d, pa);
        if ((v & mask) == want) {
            if (last)
                *last = v;
            avd_log(d, AVD_LK_READ, pa, v);
            avd_log(d, AVD_LK_INFO, AVD_INFO_ATTEMPTS, i + 1);
            return 1;
        }
        avd_delay(d, step_us);
    }
    if (last)
        *last = v;
    avd_log(d, AVD_LK_READ, pa, v);
    avd_log(d, AVD_LK_INFO, AVD_INFO_ATTEMPTS, iters);
    return 0;
}

/* R1: re-read the AVD_SYS word (the PMGR window is always on) and only then allow AVD accesses */
int avd_live_power_check(struct avd_dev *d)
{
    u32 ps = avd_rd(d, PMGR_AVD_SYS);
    d->avd_ok = PS_ACTUAL(ps) == 0xf;
    return d->avd_ok;
}

/* ---- R3 cleanup ---- */

void avd_halt_m3(struct avd_dev *d)
{
    if (!d->m3_touched)
        return;
    if (avd_live_power_check(d)) {
        avd_wr(d, R_MCPU_CTL, 0xe);
        avd_wr(d, R_INT_B, 0);
    }
    d->m3_touched = 0;
}

u32 avd_fail(struct avd_dev *d, u32 status, u32 step, const char *msg)
{
    avd_msg(d, msg);
    d->res->step = step;
    avd_halt_m3(d);
    if (d->have_fab0 || d->have_ps0) {
        avd_power_restore_words(d);
        d->res->flags |= AVD_FL_RESTORED;
        d->avd_ok = 0;
        d->state = AVD_S_NEW;
    } else {
        d->state = avd_live_power_check(d) ? (d->state > AVD_S_POWERED ? AVD_S_POWERED : d->state) : AVD_S_SEEN_OFF;
    }
    return avd_finish(d, status);
}

/* ---- identity ---- */

static const u64 s5_reads[] = {
    AVD_B + 0x1104114, /* default version register */
    R_ADS_STATUS, R_ADS_RTC_LO, R_ADS_RTC_HI,
    AVD_B + 0x1400014, AVD_B + 0x1400018, AVD_B + 0x1400050, /* WRAPCTRL IDLE, CLOCKGATEENABLE, global-time idle */
    R_MCPU_CTL, R_INT_B, R_INBOX0, R_OUTBOX, R_INBOX1, R_M3_READY,
    M3_CODE, M3_CODE + 4,
    AVD_B + 0x1100008, /* AVD_MCTLCONFIG_MODE */
    AVD_B + 0x1020200, AVD_B + 0x1020c00, /* dart-avd0 PROTECT, ENABLE_STREAMS */
    AVD_B + 0x1021000, AVD_B + 0x1021004, AVD_B + 0x1021008, /* TCR sid0..2 */
    AVD_B + 0x1021400, /* TTBR sid0 */
};

u32 avd_identity(struct avd_dev *d, struct avd_result *res)
{
    u32 v, i;
    avd_begin(d, res);
    if (d->state < AVD_S_POWERED)
        return avd_refuse(d, AVD_ST_ORDER, "refused: POWER_READ must show AVD_SYS actual 0xf first");
    if (!avd_live_power_check(d))
        return avd_fail(d, AVD_ST_POWER, 1, "AVD_SYS is no longer on (live PS read)");
    v = avd_rd(d, R_VERSION);
    if ((v >> 16) != 4 || (v & 0xff) != 0x20)
        return avd_fail(d, AVD_ST_IDENT, 2, "version register is not 0x0004xx20: wrong chip, no more AVD reads");
    if (v != AVD_VERSION_EXPECT) {
        res->flags |= AVD_FL_WARN;
        avd_msg(d, "version is 0x0004xx20 but not 0x00040020");
    }
    for (i = 0; i < sizeof(s5_reads) / sizeof(s5_reads[0]); i++)
        avd_rd(d, s5_reads[i]);
    if (d->state < AVD_S_IDENT)
        d->state = AVD_S_IDENT;
    if (!(res->flags & AVD_FL_WARN))
        avd_msg(d, "identity ok (0x00040020)");
    return avd_finish(d, AVD_ST_OK);
}

/* ---- init: steps 3, 5, 7, 8, 10 ---- */

static void m3_halt_writes(struct avd_dev *d)
{
    avd_wr(d, R_MCPU_CTL, 0xe);
    avd_wr(d, R_HALT_AUX, 1);
    avd_wr(d, R_INT_A, 0);
    avd_wr(d, R_INT_B, 0);
}

void avd_m3_halt_writes(struct avd_dev *d) { m3_halt_writes(d); }
u32 avd_rd_quiet(struct avd_dev *d, u64 pa) { return rd_q(d, pa); }
void avd_wr_quiet(struct avd_dev *d, u64 pa, u32 v) { wr_q(d, pa, v); }

u32 avd_init(struct avd_dev *d, struct avd_result *res)
{
    u32 i, last = 0, nmis = 0, nver = 0;
    int ads_ok;
    avd_begin(d, res);
    if (d->state != AVD_S_IDENT && d->state != AVD_S_INIT)
        return avd_refuse(d, AVD_ST_ORDER, "refused: INIT needs IDENTITY passed and no firmware loaded yet (restore to start over)");
    if (!avd_live_power_check(d))
        return avd_fail(d, AVD_ST_POWER, 1, "AVD_SYS is no longer on (live PS read)");

    /* step 3: triggerDKey */
    avd_wr(d, AVD_DKEY_CFG, 1);
    avd_rd(d, AVD_DKEY_CFG);

    /* step 5: wrapper DeviceInit */
    avd_wr(d, R_WRAP_CGE, 1);
    avd_wr(d, R_PIODMA_CFG, 0);
    avd_wr(d, R_CFG_1CC, 0x20);
    avd_wr(d, AVD_B + 0x110e6d0, 0xffffffffu);
    avd_wr(d, AVD_B + 0x110e6d4, 0xffffffffu);
    avd_wr(d, AVD_B + 0x110e710, 0xffffffffu);
    avd_wr(d, AVD_B + 0x110e714, 0xffffffffu);

    /* step 7: ADS wait, 500 x 10 ms, then the RTC; a timeout is a warning (macOS only logs) */
    ads_ok = avd_poll(d, R_ADS_STATUS, AVD_ADS_MASK, AVD_ADS_MASK, 500, 10 * MS, &last);
    if (ads_ok) {
        for (i = 0; i < 500; i++) {
            u32 lo = avd_rd(d, R_ADS_RTC_LO), hi = avd_rd(d, R_ADS_RTC_HI);
            if (lo | hi)
                break;
            avd_delay(d, 10 * MS);
        }
        if (i == 500)
            ads_ok = 0;
    }
    if (!ads_ok) {
        res->flags |= AVD_FL_WARN;
        avd_msg(d, "ADS wait timed out (warning, continuing as macOS does)");
    }

    /* step 8: M3 halt + clear data SRAM */
    d->m3_touched = 1;
    m3_halt_writes(d);
    for (i = 0; i < M3_SRAM_WORDS; i++)
        wr_q(d, M3_DATA + 4ull * i, 0);

    /* step 10: tunables, idx 2 (RMW; tables avd, wrap_ctrl, piodma, mcw_s are verified) */
    for (i = 0; i < avd_tunables_count; i++) {
        const struct avd_tun *t = &avd_tunables[i];
        u64 pa = AVD_B + t->off;
        u32 old = rd_q(d, pa);
        u32 nv = (old & ~t->mask) | (t->value & t->mask);
        wr_q(d, pa, nv);
        if (t->verify) {
            u32 rb = rd_q(d, pa);
            nver++;
            if ((rb & t->mask) != (t->value & t->mask)) {
                nmis++;
                if (nmis <= 24) {
                    avd_log(d, AVD_LK_MISMATCH, pa, rb);
                    avd_log(d, AVD_LK_INFO, AVD_INFO_EXPECTED, t->value & t->mask);
                }
            }
        }
    }
    avd_log(d, AVD_LK_INFO, AVD_INFO_TUN_WRITTEN, avd_tunables_count);
    avd_log(d, AVD_LK_INFO, AVD_INFO_TUN_VERIFIED, nver);
    avd_log(d, AVD_LK_INFO, AVD_INFO_TUN_MISMATCH, nmis);
    if (nmis) {
        res->flags |= AVD_FL_WARN;
        avd_msg(d, "tunable read-back mismatches (warning, see log)");
    }
    if (!avd_poll(d, R_AXI2AF_UP0, 0x80000000u, 0, 101, 10, &last) || !avd_poll(d, R_AXI2AF_DN0, 0x80000000u, 0, 101, 10, &last)) {
        res->flags |= AVD_FL_WARN;
        avd_msg(d, "AXI2AF update bit 31 did not clear (warning)");
    }
    d->state = AVD_S_INIT;
    if (!(res->flags & AVD_FL_WARN))
        avd_msg(d, "init ok");
    return avd_finish(d, AVD_ST_OK);
}
