/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See wlan_msi.h. */
#include "wlan_msi.h"

#define EV_TYPE_HW 1u

static bool spi_in(const struct wlan_msi_frame *fr, u32 v)
{
    return v >= fr->spi_base && v - fr->spi_base < fr->spi_count;
}

u32 wlan_msi_frame_read(const struct wlan_msi_frame *fr, u32 off)
{
    if (off == WLAN_MSI_TYPER)
        return (fr->spi_base & 0x3ffu) << 16 | (fr->spi_count & 0x3ffu);
    return 0;
}

u32 wlan_msi_frame_write(const struct wlan_msi_frame *fr, u32 off, u32 val)
{
    return off == WLAN_MSI_SETSPI && spi_in(fr, val) ? val : 0;
}

u32 wlan_msi_route(const struct wlan_msi_frame *fr, bool enable, u64 addr, u32 data)
{
    return enable && addr == fr->base + WLAN_MSI_SETSPI && spi_in(fr, data) ? data : 0;
}

int wlan_msi_frame_report(const struct wlan_msi_frame *fr, u64 rep, u32 *fw_base, u32 *fw_count)
{
    *fw_base = *fw_count = 0;
    if ((rep & 0xffffffff00000000ull) != WLAN_MSI_FRAME_TAG)
        return WLAN_MSI_REP_UNTAGGED;
    *fw_base = (u32)(rep >> 16) & 0xffffu;
    *fw_count = (u32)rep & 0xffffu;
    return *fw_base == fr->spi_base && *fw_count == fr->spi_count ? WLAN_MSI_REP_OK : WLAN_MSI_REP_MISMATCH;
}

bool wlan_msi_event_is(u32 event, u32 vector, u32 irqs_per_die)
{
    u32 die = event >> 24, type = (event >> 16) & 0xffu, num = event & 0xffffu;

    return type == EV_TYPE_HW && irqs_per_die && num < irqs_per_die && die * irqs_per_die + num == vector;
}

static bool pow2(u32 v)
{
    return v && !(v & (v - 1));
}

bool wlan_msi_fn_ok(const struct wlan_msi_fn *f, u32 pool_count)
{
    return pow2(f->dev_count) && f->dev_count <= 32 && pow2(f->guest_count) && f->guest_count <= f->dev_count && !(f->pool % f->dev_count) &&
           f->pool < pool_count && f->dev_count <= pool_count - f->pool;
}

u32 wlan_msi_fn_spi(const struct wlan_msi_frame *fr, const struct wlan_msi_fn *f, u32 n)
{
    u32 spi;

    if (!f->spi || !pow2(f->guest_count) || n >= f->dev_count)
        return 0;
    spi = (f->spi & ~(f->guest_count - 1)) | (n & (f->guest_count - 1));
    return spi_in(fr, spi) ? spi : 0;
}

int wlan_msi_event_pool(u32 event, u32 vec0, u32 pool_count, u32 irqs_per_die)
{
    u32 die = event >> 24, type = (event >> 16) & 0xffu, num = event & 0xffffu, v;

    if (type != EV_TYPE_HW || !irqs_per_die || num >= irqs_per_die)
        return -1;
    v = die * irqs_per_die + num;
    return v >= vec0 && v - vec0 < pool_count ? (int)(v - vec0) : -1;
}

u32 wlan_msi_route_n(const struct wlan_msi_frame *fr, bool enable, u64 addr, u32 data, u32 mme)
{
    u32 n = mme <= 5 ? 1u << mme : 0;

    if (!enable || !n || addr != fr->base + WLAN_MSI_SETSPI || (data & (n - 1)) || !spi_in(fr, data) || !spi_in(fr, data + n - 1))
        return 0;
    return data;
}

void wlan_msi_trial_init(struct wlan_msi_trial *t, bool checks_ok)
{
    *t = (struct wlan_msi_trial){.state = checks_ok ? WLAN_MSI_T_CAUSE : WLAN_MSI_T_OFF};
}

static int trial_start(struct wlan_msi_trial *t, u64 now_ms)
{
    t->state = WLAN_MSI_T_TRIAL;
    t->t0 = now_ms;
    t->trials++;
    return WLAN_MSI_ACT_VALID;
}

int wlan_msi_trial_cause(struct wlan_msi_trial *t, u64 now_ms)
{
    if (t->state == WLAN_MSI_T_CAUSE)
        return trial_start(t, now_ms);
    if (t->state != WLAN_MSI_T_WATCH)
        return WLAN_MSI_ACT_NONE; /* in a trial or after it: an MSI whose data has no valid entry */
    if (now_ms - t->t0 < WLAN_MSI_TRIAL_MS && ++t->strikes >= WLAN_MSI_STRIKES) {
        t->state = WLAN_MSI_T_OFF;
        return WLAN_MSI_ACT_NONE; /* the entries are cleared already */
    }
    return trial_start(t, now_ms);
}

int wlan_msi_trial_vector(struct wlan_msi_trial *t, u64 now_ms)
{
    bool was = wlan_msi_trial_valid(t);

    (void)now_ms;
    if (t->state == WLAN_MSI_T_OFF || t->state == WLAN_MSI_T_OK)
        return WLAN_MSI_ACT_NONE;
    t->state = WLAN_MSI_T_OK; /* also from WATCH: an MSI that was under way when the entries were cleared */
    return was ? WLAN_MSI_ACT_NONE : WLAN_MSI_ACT_VALID;
}

int wlan_msi_trial_tick(struct wlan_msi_trial *t, u64 now_ms)
{
    if (t->state != WLAN_MSI_T_TRIAL || now_ms - t->t0 < WLAN_MSI_TRIAL_MS)
        return WLAN_MSI_ACT_NONE;
    t->state = WLAN_MSI_T_WATCH;
    t->t0 = now_ms;
    return WLAN_MSI_ACT_CLEARED;
}
