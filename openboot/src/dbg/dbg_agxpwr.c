/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See dbg_agxpwr.h. The only stores are the PS-word writes in ps_write(), each checked by agxpwr_write_allowed(); every other access
 * is a read through io->rd. Nothing is powered off, the firmware is not started, the ASC CPU_CONTROL and the fault-select word
 * 0x230000d800 are never written, and no DRAM is read (every row is a register of the GPU window). */
#include "dbg/dbg_agxpwr.h"
#include "dbg/dbg_util.h"
#include <stdarg.h>

/* AFR, GPX, GFX: ApplePMGR's parent walk for GFX 362 (w1 = 0x01670168, index 0 = AFR 360, index 1 = GPX 359), parents before the
 * device (_updateDeviceStatus <kext address> lines 176-188 [PROVEN], recon-unk-Q5.md 3.3); agx_power.c agx_pmgr_gfx_domains[0..2] */
const struct agxpwr_domain agxpwr_domains[AGXPWR_NDOMAINS] = {
    {"afr", AGXPWR_PS_AFR},
    {"gpx", AGXPWR_PS_GPX},
    {"gfx", AGXPWR_PS_GFX},
};

/* read before and after the domain step, never written; die words: observation AppleT6050PMGR regmap 0x82 +0x100000/+0x108000/+0x110000 and
 * regmap 0x7b +0x4000 (recon-unk-Q5.md 4.1 [PROVEN addresses]) */
const struct agxpwr_word agxpwr_words[AGXPWR_NWORDS] = {
    {"ps_gfx", AGXPWR_PS_GFX},
    {"ps_gpx", AGXPWR_PS_GPX},
    {"ps_afr", AGXPWR_PS_AFR},
    {"ps_cs", AGXPWR_PS_CS},
    {"ps_die_700000", 0x2380700000ULL},
    {"ps_die_708000", 0x2380708000ULL},
    {"ps_die_710000", 0x2380710000ULL},
    {"ps_die_f04000", 0x2300f04000ULL},
};

/* Rows 0..17: win/gpu/agxkmd/core/agx_probe.c agx_probe_reads[] with the offsets of agx_regs.h (CHIP_INFO_0..5 0xd04000, 08, 10, 14, 18,
 * 1c; UAT 0xd08000, 04, 08, 14, 18, 2c; gfx-asc 0x2600000 + 0x44, 0x8000, 0x8114; RVBAR 0x2050000; fault 0xd8c0). Rows 18..21: the
 * A8-HWQ section of hw-queue.md (fault_addr with correction C-1; chip_info_04 / _0c of Q-A3; sgx_d14000 of Q-A2), last because
 * nothing in the local material says what sits at those words. */
const struct agxpwr_row agxpwr_rows[AGXPWR_NROWS] = {
    {"ps_gfx", 0xe80110, 32},
    {"chip_info_0", 0xd04000, 32},
    {"chip_info_1", 0xd04008, 32},
    {"chip_info_2", 0xd04010, 32},
    {"chip_info_3", 0xd04014, 32},
    {"chip_info_4", 0xd04018, 32},
    {"chip_info_5", 0xd0401c, 32},
    {"uat_enable", 0xd08000, 32},
    {"uat_cfg_j", 0xd08004, 32},
    {"uat_cfg_i", 0xd08008, 32},
    {"uat_cfg_a", 0xd08014, 32},
    {"uat_cfg_b", 0xd08018, 32},
    {"uat_ttba", 0xd0802c, 32},
    {"asc_cpu_control", 0x2600044, 32},
    {"asc_idle", 0x2608000, 32},
    {"asc_outbox_ctrl", 0x2608114, 32},
    {"rvbar", 0x2050000, 64},
    {"fault", 0xd8c0, 64},
    {"fault_addr", 0xd8c8, 64},
    {"chip_info_04", 0xd04004, 32},
    {"chip_info_0c", 0xd0400c, 32},
    {"sgx_d14000", 0xd14000, 32},
};

bool agxpwr_write_allowed(u64 pa)
{
    return pa == AGXPWR_PS_AFR || pa == AGXPWR_PS_GPX || pa == AGXPWR_PS_GFX;
}

struct out {
    char *buf;
    size_t cap, len;
};

static void __attribute__((format(printf, 2, 3))) add(struct out *o, const char *fmt, ...)
{
    va_list ap;
    size_t left = o->cap - o->len;
    int n;

    if (left <= 1)
        return;
    va_start(ap, fmt);
    n = dbg_vsnprintf(o->buf + o->len, (u32)left, fmt, ap);
    va_end(ap);
    o->len += (size_t)n < left ? (size_t)n : left - 1;
}

/* a cut text still ends in a newline */
static size_t finish(struct out *o)
{
    if (o->cap < 2) {
        o->buf[0] = 0;
        return 0;
    }
    if (o->len == 0 || o->buf[o->len - 1] != '\n') {
        if (o->len == o->cap - 1)
            o->len--;
        o->buf[o->len++] = '\n';
    }
    o->buf[o->len] = 0;
    return o->len;
}

static u32 actual(u32 v)
{
    return (v & AGXPWR_PS_ACTUAL) >> 4;
}

struct step {
    const struct agxpwr_io *io;
    struct out *o;
    int end;
};

/* one 32-bit read; on a fault or an SError the line `agxpwr [<what> ]<name> 0x<pa> fault esr=0x<esr>|serror` and s->end set */
static bool rd32(struct step *s, const char *what, const char *name, u64 pa, u32 *v)
{
    u64 x = 0, esr = 0;
    int rc = s->io->rd(s->io->ctx, pa, 4, &x, &esr);

    if (rc == 0) {
        *v = (u32)x;
        return true;
    }
    if (rc == 2) {
        add(s->o, "agxpwr %s%s%s 0x%lx serror\n", what, *what ? " " : "", name, (unsigned long)pa);
        s->end = AGXPWR_END_SERROR;
    } else {
        add(s->o, "agxpwr %s%s%s 0x%lx fault esr=0x%lx\n", what, *what ? " " : "", name, (unsigned long)pa, (unsigned long)esr);
        s->end = AGXPWR_END_FAULT;
    }
    return false;
}

static bool read_words(struct step *s, const char *what)
{
    for (u32 i = 0; i < AGXPWR_NWORDS; i++) {
        u32 v;

        if (!rd32(s, what, agxpwr_words[i].name, agxpwr_words[i].pa, &v))
            return false;
        add(s->o, "agxpwr %s %s 0x%lx = 0x%08x\n", what, agxpwr_words[i].name, (unsigned long)agxpwr_words[i].pa, v);
    }
    return true;
}

/* The PS write, refused for any address but the three PS words (unreachable: every caller passes agxpwr_domains[i].ps) */
static bool ps_write(struct step *s, const struct agxpwr_domain *d, u32 old, u32 nw, const char *what)
{
    u64 esr = 0;
    int rc;

    if (!agxpwr_write_allowed(d->ps)) {
        add(s->o, "agxpwr %s 0x%lx write refused: not a GFX parent-chain PS word\n", d->name, (unsigned long)d->ps);
        s->end = AGXPWR_END_BAD_IO;
        return false;
    }
    add(s->o, "agxpwr %s 0x%lx write 0x%08x -> 0x%08x%s\n", d->name, (unsigned long)d->ps, old, nw, what);
    rc = s->io->wr32(s->io->ctx, d->ps, nw, &esr);
    if (rc == 2) {
        add(s->o, "agxpwr %s 0x%lx write serror\n", d->name, (unsigned long)d->ps);
        s->end = AGXPWR_END_SERROR;
        return false;
    }
    if (rc) {
        add(s->o, "agxpwr %s 0x%lx write fault esr=0x%lx\n", d->name, (unsigned long)d->ps, (unsigned long)esr);
        s->end = AGXPWR_END_FAULT;
        return false;
    }
    return true;
}

/* ApplePMGR::waitReg32's wait (mask 0xf0, value 0xf0, 8 ms) as agx_power.c ps_wait_actual does it: up to 800 polls 10 us apart, then
 * one more read decides */
static bool ps_wait_on(struct step *s, const struct agxpwr_domain *d)
{
    u32 v = 0, i;

    for (i = 0; i <= AGXPWR_WAIT_US / AGXPWR_POLL_US; i++) {
        if (!rd32(s, "", d->name, d->ps, &v))
            return false;
        if (actual(v) == AGXPWR_PS_ON) {
            add(s->o, "agxpwr %s on after %u us = 0x%08x\n", d->name, i * AGXPWR_POLL_US, v);
            return true;
        }
        if (i < AGXPWR_WAIT_US / AGXPWR_POLL_US)
            s->io->udelay(s->io->ctx, AGXPWR_POLL_US);
    }
    add(s->o, "agxpwr %s 0x%lx not on after %u us = 0x%08x\n", d->name, (unsigned long)d->ps, AGXPWR_WAIT_US, v);
    s->end = AGXPWR_END_TIMEOUT;
    return false;
}

/* agx_power_domain_set(dev, d, true) (agx_power.c:152-190) with every decision printed */
static bool domain_on(struct step *s, const struct agxpwr_domain *d)
{
    u32 old, a;

    if (!rd32(s, "", d->name, d->ps, &old))
        return false;
    if ((old & AGXPWR_PS_TARGET) == AGXPWR_PS_ON && actual(old) == AGXPWR_PS_ON && (old & AGXPWR_PS_BUSY) == 0) {
        add(s->o, "agxpwr %s 0x%lx = 0x%08x on, not written\n", d->name, (unsigned long)d->ps, old);
        return true;
    }
    if (old & AGXPWR_PS_AUTO_PM) {
        if ((old & AGXPWR_PS_TARGET) != AGXPWR_PS_ON) {
            add(s->o, "agxpwr %s 0x%lx = 0x%08x: auto-PM bit 28 set with target 0x%x, no PROVEN write sequence (ApplePMGR panics), "
                      "UNRESOLVED; %s and the domains after it not switched\n",
                d->name, (unsigned long)d->ps, old, old & AGXPWR_PS_TARGET, d->name);
            s->end = AGXPWR_END_UNRESOLVED;
            return false;
        }
        /* WRITE A clears bit 28 and bits 9:8 and keeps the target 0xf, wait; WRITE B is the plain rule applied to A, wait */
        a = old & AGXPWR_PS_CLEAR_APM;
        if (!ps_write(s, d, old, a, " (bit 28 cleared, WRITE A)") || !ps_wait_on(s, d))
            return false;
        return ps_write(s, d, a, (a & AGXPWR_PS_KEEP) | AGXPWR_PS_ON, " (WRITE B)") && ps_wait_on(s, d);
    }
    return ps_write(s, d, old, (old & AGXPWR_PS_KEEP) | AGXPWR_PS_ON, "") && ps_wait_on(s, d);
}

static const char *why(int end)
{
    return end == AGXPWR_END_TIMEOUT ? "did not come on" : end == AGXPWR_END_UNRESOLVED ? "is in a state with no PROVEN write sequence"
                                                                                       : "access failed";
}

size_t dbg_agxpwr_run(const struct agxpwr_io *io, char *buf, size_t cap, int *end)
{
    struct out o = {buf, cap, 0};
    struct step s = {io, &o, AGXPWR_DONE};
    u32 gfx = 0, i;

    if (!buf || cap == 0) {
        if (end)
            *end = AGXPWR_END_BAD_IO;
        return 0;
    }
    if (!io || !io->rd || !io->wr32 || !io->udelay) {
        add(&o, "agxpwr: no io\n");
        s.end = AGXPWR_END_BAD_IO;
        goto out;
    }
    if (cap < AGXPWR_MIN_CAP) {
        add(&o, "agxpwr: reply room %u < %u, nothing read or written\n", (u32)cap, AGXPWR_MIN_CAP);
        s.end = AGXPWR_END_BAD_IO;
        goto out;
    }
    add(&o, "agxpwr: GFX power step: domains afr gpx gfx on in that order, never off; writes only 0x%lx 0x%lx 0x%lx\n",
        (unsigned long)AGXPWR_PS_AFR, (unsigned long)AGXPWR_PS_GPX, (unsigned long)AGXPWR_PS_GFX);
    if (!read_words(&s, "before")) {
        add(&o, "agxpwr: stop, a power word did not read; nothing written\n");
        goto out;
    }
    for (i = 0; i < AGXPWR_NDOMAINS; i++)
        if (!domain_on(&s, &agxpwr_domains[i])) {
            add(&o, "agxpwr: stop, %s %s; nothing after it written, no GPU window read, domains left as they are\n", agxpwr_domains[i].name,
                why(s.end));
            goto out;
        }
    /* the sgx gates 0x268 (616) and 0x267 (615): no PS word of their own, enable = the parent walk above, then one IODelay(10)
     *; the GFX-die group words are not on that path (26.1) and are not written */
    add(&o, "agxpwr sgx gates 616/615: no PS word, nothing written, %u us delay; gfx-die group words not switched (not on the sgx gate path)\n",
        AGXPWR_SGX_DELAY_US);
    io->udelay(io->ctx, AGXPWR_SGX_DELAY_US);
    if (!read_words(&s, "after")) {
        add(&o, "agxpwr: stop, a power word did not read after the domain step; no GPU window read, domains left on\n");
        goto out;
    }
    /* the gate of every GPU-window row: the ps_gfx of the after words, not an earlier read */
    if (!rd32(&s, "", "ps_gfx", AGXPWR_PS_GFX, &gfx)) {
        add(&o, "agxpwr: stop, ps_gfx did not read; no GPU window read, domains left on\n");
        goto out;
    }
    if (actual(gfx) != AGXPWR_PS_ON) {
        add(&o, "agxpwr: stop, ps_gfx 0x%08x bits 7:4 are not 0xf after the domain step; no GPU window read, domains left on\n", gfx);
        s.end = AGXPWR_END_GFX_OFF;
        goto out;
    }
    for (i = 0; i < AGXPWR_NROWS; i++) {
        const struct agxpwr_row *r = &agxpwr_rows[i];
        u64 pa = AGXPWR_GPU_WIN + r->gpu_off, v = 0, esr = 0;
        int rc = io->rd(io->ctx, pa, r->width / 8u, &v, &esr);

        if (rc == 2)
            add(&o, "agxpwr %s 0x%lx serror\n", r->name, (unsigned long)pa);
        else if (rc)
            add(&o, "agxpwr %s 0x%lx fault esr=0x%lx\n", r->name, (unsigned long)pa, (unsigned long)esr);
        else if (r->width == 64)
            add(&o, "agxpwr %s 0x%lx = 0x%016lx\n", r->name, (unsigned long)pa, (unsigned long)v);
        else
            add(&o, "agxpwr %s 0x%lx = 0x%08x\n", r->name, (unsigned long)pa, (u32)v);
        if (rc) {
            s.end = rc == 2 ? AGXPWR_END_SERROR : AGXPWR_END_FAULT;
            add(&o, "agxpwr: stop at row %s, %u of %u rows read, domains left on\n", r->name, i, AGXPWR_NROWS);
            goto out;
        }
    }
    add(&o, "agxpwr: done, %u rows read, domains left on\n", AGXPWR_NROWS);
out:
    if (end)
        *end = s.end;
    return finish(&o);
}
