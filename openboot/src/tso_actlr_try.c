/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* "monitor actlr-try" (TSO_GUEST=1 builds), the main-core side. The format is pure and host-tested;
 * the run touches only the serving core's EL2 bank, transiently, with the baseline restored before
 * the answer — no persistent write, no sleep, no cross-core traffic. */

#include "tso_actlr_try.h"
#include <stdarg.h>
#include "dbg/dbg_util.h"
#ifndef DBG_HOST
/* main-core code, like dbg_sysregs.c: it reads through exc_guard, so the boundary check exempts it */
#include "arm_cpu_regs.h"
#include "dbg/dbg_sysregs.h"
#include "utils.h"
#endif

static u32 putf(char *out, u32 max, u32 len, const char *f, ...)
{
    va_list ap;
    int n;

    if (len >= max)
        return len;
    va_start(ap, f);
    n = dbg_vsnprintf(out + len, max - len, f, ap);
    va_end(ap);
    return n < 0 ? len : len + (u32)n;
}

static u32 put_hex_or_undef(char *out, u32 max, u32 len, bool ok, u64 v)
{
    return putf(out, max, len, ok ? "0x%lx" : "undef", v);
}

u32 tso_actlr_try_format(char *out, u32 max, const struct tso_actlr_try_result *r)
{
    u32 len = 0;

    if (!out || !max)
        return 0;
    out[0] = 0;
    len = putf(out, max, len, "ACTLR-TRY aidr=");
    len = put_hex_or_undef(out, max, len, r->aidr_ok, r->aidr);
    len = putf(out, max, len, " mask=0x%lx baseline=", r->mask);
    len = put_hex_or_undef(out, max, len, r->baseline_ok, r->baseline);
    len = putf(out, max, len, " intended=");
    len = put_hex_or_undef(out, max, len, r->wrote, r->intended);
    len = putf(out, max, len, " readback=");
    len = put_hex_or_undef(out, max, len, r->readback_ok, r->readback);
    len = putf(out, max, len, " explicit_readback=");
    len = put_hex_or_undef(out, max, len, r->explicit_ok, r->explicit_readback);
    len = putf(out, max, len, " el12_readback=");
    len = put_hex_or_undef(out, max, len, r->el12_ok, r->el12_readback);
    len = putf(out, max, len, " restored=%u refused=%u", (u32)r->restored, r->refused);
    len = putf(out, max, len, " el12_intended=");
    len = put_hex_or_undef(out, max, len, r->el12_wrote, r->el12_intended);
    len = putf(out, max, len, " el12_after=");
    len = put_hex_or_undef(out, max, len, r->el12_after_ok, r->el12_after);
    len = putf(out, max, len, " el12_restored=%u", (u32)r->el12_restored);
    return len;
}

#ifndef DBG_HOST
static u64 rd_aidr(void)
{
    return mrs(SYS_AIDR_EL1);
}

static u64 rd_actlr_el1(void)
{
    return mrs(SYS_ACTLR_EL1);
}

static u64 rd_actlr_el2(void)
{
    return mrs(SYS_ACTLR_EL2);
}

static u64 rd_actlr_el12(void)
{
    return mrs(SYS_ACTLR_EL12);
}

/* The EL12 write and its restore under the guard: the value comes through a static, the guarded call takes no argument. */
static u64 el12_write_value;

static u64 wr_actlr_el12(void)
{
    sysop("dsb sy");
    msr(SYS_ACTLR_EL12, el12_write_value);
    sysop("isb");
    return 0;
}

int tso_actlr_try_run(char *out, u32 max)
{
    struct tso_actlr_try_result r = {0};
    u64 v = 0;

    r.aidr_ok = dbg_sysreg_read_guarded(rd_aidr, &v);
    r.aidr = v;
    r.refused = el2_tso_refusal_of_aidr(r.aidr, r.aidr_ok, EL2_TSO_MASK_OVERRIDE);
    r.mask = el2_tso_mask_selected(el2_tso_aidr_or_none(r.aidr, r.aidr_ok), EL2_TSO_MASK_OVERRIDE);
    if (r.refused == EL2_TSO_OK) {
        v = 0;
        if (!dbg_sysreg_read_guarded(rd_actlr_el1, &v)) {
            /* no baseline, no restore value: the write cannot run (reported as a capability
             * refusal — this core cannot take the read/write path at all) */
            r.refused = EL2_TSO_REFUSED_CAPABILITY;
        } else {
            r.baseline_ok = true;
            r.baseline = v;
            r.intended = r.baseline | r.mask;
            sysop("dsb sy");
            msr(SYS_ACTLR_EL1, r.intended);
            sysop("isb");
            r.wrote = true;
            v = 0;
            r.readback_ok = dbg_sysreg_read_guarded(rd_actlr_el1, &v);
            r.readback = v;
            v = 0;
            r.explicit_ok = dbg_sysreg_read_guarded(rd_actlr_el2, &v);
            r.explicit_readback = v;
            v = 0;
            r.el12_ok = dbg_sysreg_read_guarded(rd_actlr_el12, &v);
            r.el12_readback = v;
            /* a faulted read-back cannot prove a selected bit stuck: the sticky gate refuses (3) */
            if (!r.readback_ok || el2_tso_no_stick(r.baseline, r.intended, r.readback))
                r.refused = EL2_TSO_REFUSED_NOSTICK; /* the write ran: the restore below still runs */
            sysop("dsb sy");
            msr(SYS_ACTLR_EL1, r.baseline);
            sysop("isb");
            v = 0;
            r.restored = dbg_sysreg_read_guarded(rd_actlr_el1, &v) && v == r.baseline;
        }
    }
    /* The EL1 bank: a guest at EL1/EL0 with TGE=0 runs on it (litmus in Windows on prod-cpu17fix3: EL2 bank 0xc12, EL1 bank 0xc00, MP forbidden 33/1e6). Only when the
     * EL2-bank write was allowed (the same capability gate) and its baseline read took; the EL12 baseline is el12_readback, read after the EL2-bank write. */
    if (r.wrote && r.el12_ok && r.refused != EL2_TSO_REFUSED_CAPABILITY) {
        u64 base12 = r.el12_readback;

        r.el12_intended = base12 | r.mask;
        el12_write_value = r.el12_intended;
        r.el12_wrote = dbg_sysreg_read_guarded(wr_actlr_el12, &v);
        v = 0;
        r.el12_after_ok = dbg_sysreg_read_guarded(rd_actlr_el12, &v);
        r.el12_after = v;
        el12_write_value = base12;
        (void)dbg_sysreg_read_guarded(wr_actlr_el12, &v);
        v = 0;
        r.el12_restored = dbg_sysreg_read_guarded(rd_actlr_el12, &v) && v == base12;
    }
    if (!r.el12_wrote)
        r.el12_restored = true; /* the EL1 bank was never written */
    if (!r.wrote)
        r.restored = true; /* nothing to restore: the bank was never touched */
    tso_actlr_try_format(out, max, &r);
    return 0;
}
#endif
