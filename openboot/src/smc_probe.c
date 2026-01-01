/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* SMC key probe (smc_probe.h; ). Pure.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers),
 * later a native Windows driver. */

#include "smc_probe.h"
#include "smc_proto.h"
#include "smc_value.h"

static u8 rd8_plain(const u8 *addr)
{
    return *addr;
}

/* ---- line building (bounded; a full buffer drops the rest of the line) ---- */

static void l_reset(struct smc_probe *p)
{
    p->len = 0;
    p->line[0] = 0;
}

static void l_ch(struct smc_probe *p, char c)
{
    if (p->len + 1 < SMC_PROBE_LINE_MAX) {
        p->line[p->len++] = c;
        p->line[p->len] = 0;
    }
}

static void l_str(struct smc_probe *p, const char *s)
{
    while (*s)
        l_ch(p, *s++);
}

static void l_hex8(struct smc_probe *p, u8 b)
{
    static const char hx[] = "0123456789abcdef";
    l_ch(p, hx[b >> 4]);
    l_ch(p, hx[b & 0xf]);
}

static void l_u64(struct smc_probe *p, u64 v)
{
    char t[20];
    u32 n = 0;
    do {
        t[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v && n < sizeof(t));
    while (n)
        l_ch(p, t[--n]);
}

static void l_s32(struct smc_probe *p, s32 v)
{
    if (v < 0) {
        l_ch(p, '-');
        l_u64(p, (u64)(-(s64)v));
    } else {
        l_u64(p, (u64)v);
    }
}

static void l_fourcc(struct smc_probe *p, u32 k)
{
    char s[5];
    smc_fourcc_str(k, s);
    l_str(p, s);
}

static void l_emit(struct smc_probe *p)
{
    if (p->put)
        p->put(p->ctx, p->line);
    l_reset(p);
}

/* ---- walk ---- */

static u64 now_us(const struct smc_probe *p)
{
    return p->e->x->now_us(p->e->x->ctx);
}

static bool finish(struct smc_probe *p, u8 state)
{
    p->state = state;
    return false;
}

static bool stop(struct smc_probe *p, const char *why)
{
    l_reset(p);
    l_str(p, "smc: probe stop ");
    l_str(p, why);
    l_str(p, " i=");
    l_u64(p, p->i);
    l_emit(p);
    return finish(p, SMC_PROBE_STOPPED);
}

static bool wants_read(u32 key)
{
    u8 c = (u8)(key >> 24);
    return c == 'T' || c == 'F' || c == 'P' || key == SMC_TYPE('m', 'T', 'P', 'L');
}

static bool probe_done(struct smc_probe *p)
{
    l_reset(p);
    l_str(p, "smc: probe done n=");
    l_u64(p, p->nkeys);
    l_emit(p);
    return finish(p, SMC_PROBE_DONE);
}

/* Phase B: from p->i on, the next stored name that phase A did not read (name 0: its by-index failed). */
static bool b_advance(struct smc_probe *p)
{
    while (p->i < p->nkeys && (p->names[p->i] == 0 || wants_read(p->names[p->i])))
        p->i++;
    if (p->i >= p->nkeys)
        return probe_done(p);
    p->key = p->names[p->i];
    p->state = SMC_PROBE_INFO;
    return true;
}

static bool end_phase_a(struct smc_probe *p)
{
    l_reset(p);
    l_str(p, "smc: probe phase A done n=");
    l_u64(p, p->nkeys);
    l_str(p, " wanted=");
    l_u64(p, p->wanted);
    l_ch(p, ' ');
    l_u64(p, now_us(p) - p->t0_us);
    l_str(p, "us");
    l_emit(p);
    if (p->names && p->names_cap >= p->nkeys && p->shmem) {
        p->phase_b = true;
        p->i = 0;
        return b_advance(p);
    }
    l_reset(p);
    l_str(p, "smc: probe phase B skip");
    l_emit(p);
    return probe_done(p);
}

static bool next_key(struct smc_probe *p)
{
    p->i++;
    if (p->phase_b)
        return b_advance(p);
    if (p->i < p->nkeys) {
        p->state = SMC_PROBE_INDEX;
        return true;
    }
    return end_phase_a(p);
}

static u32 bswap32(u32 v)
{
    return v >> 24 | (v >> 8 & 0xff00u) | (v << 8 & 0xff0000u) | v << 24;
}

static bool count_ok(u32 n)
{
    return n != 0 && n <= SMC_PROBE_MAX_KEYS;
}

static bool step_count(struct smc_probe *p)
{
    u64 cmd = 0, r = 0;
    smc_enc_read_key(SMC_TYPE('#', 'K', 'E', 'Y'), 4, &cmd);
    int rc = smc_eng_run(p->e, cmd, &r);
    if (rc != 0) {
        if (p->e->dead)
            return stop(p, "dead");
        l_reset(p);
        l_str(p, "smc: #KEY err ");
        l_s32(p, rc);
        l_emit(p);
        return finish(p, SMC_PROBE_STOPPED);
    }
    struct smc_reply d;
    smc_dec_reply(r, &d);
    u8 b[4];
    smc_small_data(d.value, 4, b);
    l_reset(p);
    l_str(p, "smc: #KEY raw=");
    for (u32 k = 0; k < 4; k++)
        l_hex8(p, b[k]);
    u32 n = bswap32(d.value);
    if (!count_ok(n))
        n = d.value;
    if (!count_ok(n)) {
        l_str(p, " n=bad");
        l_emit(p);
        return finish(p, SMC_PROBE_STOPPED);
    }
    l_str(p, " n=");
    l_u64(p, n);
    l_emit(p);
    p->nkeys = n;
    p->i = 0;
    p->state = SMC_PROBE_INDEX;
    return true;
}

static bool step_index(struct smc_probe *p)
{
    u64 cmd = 0, r = 0;
    smc_enc_get_key_by_index(p->i, &cmd);
    int rc = smc_eng_run(p->e, cmd, &r);
    if (rc != 0) {
        if (p->e->dead)
            return stop(p, "dead");
        l_reset(p);
        l_str(p, "smc: index ");
        l_u64(p, p->i);
        l_str(p, " err ");
        l_s32(p, rc);
        if (p->names && p->i < p->names_cap)
            p->names[p->i] = 0;
        l_emit(p);
        return next_key(p);
    }
    struct smc_reply d;
    smc_dec_reply(r, &d);
    p->key = smc_key_from_index_value(d.value);
    if (p->names && p->i < p->names_cap)
        p->names[p->i] = p->key;
    if (wants_read(p->key))
        p->wanted++;
    if (!p->shmem) {
        l_reset(p);
        l_str(p, "smc: key ");
        l_fourcc(p, p->key);
        l_str(p, " info n/a");
        l_emit(p);
        return next_key(p);
    }
    if (!wants_read(p->key))
        return next_key(p); /* phase A: nothing printed, no key-info yet (phase B) */
    p->state = SMC_PROBE_INFO;
    return true;
}

static bool step_info(struct smc_probe *p)
{
    u64 cmd = 0, r = 0;
    smc_enc_get_key_info(p->key, &cmd);
    int rc = smc_eng_run(p->e, cmd, &r);
    if (rc != 0) {
        if (p->e->dead)
            return stop(p, "dead");
        l_reset(p);
        l_str(p, "smc: key ");
        l_fourcc(p, p->key);
        l_str(p, " info err ");
        l_s32(p, rc);
        l_emit(p);
        return next_key(p);
    }
    u8 rec[6];
    for (u32 k = 0; k < sizeof(rec); k++)
        rec[k] = p->rd8(p->shmem + k);
    p->info.size = rec[0];
    p->info.type = SMC_TYPE(rec[1], rec[2], rec[3], rec[4]);
    p->info.flags = rec[5];

    if (!p->info0_done) {
        p->info0_done = true;
        l_reset(p);
        l_str(p, "smc: info0 shmem[00..1f]=");
        for (u32 k = 0; k < SMC_PROBE_SHMEM_MIN; k++)
            l_hex8(p, p->rd8(p->shmem + k));
        l_emit(p);
    }

    l_reset(p);
    l_str(p, "smc: key ");
    l_fourcc(p, p->key);
    l_str(p, " len ");
    l_u64(p, p->info.size);
    l_str(p, " type ");
    l_fourcc(p, p->info.type);
    l_str(p, " flags 0x");
    l_hex8(p, p->info.flags);
    if (p->phase_b || !wants_read(p->key)) {
        l_emit(p);
        return next_key(p);
    }
    if (p->info.size == 0 || p->info.size > SMC_PROBE_READ_MAX) {
        l_str(p, " read skip size");
        l_emit(p);
        return next_key(p);
    }
    p->state = SMC_PROBE_READ; /* the key line stays in p->line until the read completes */
    return true;
}

static bool step_read(struct smc_probe *p)
{
    u64 cmd = 0, r = 0;
    u8 size = p->info.size;
    smc_enc_read_key(p->key, size, &cmd);
    u64 t_a = now_us(p);
    int rc = smc_eng_run(p->e, cmd, &r);
    u64 us = now_us(p) - t_a;
    if (rc != 0) {
        if (p->e->dead)
            return stop(p, "dead");
        l_str(p, " read err ");
        l_s32(p, rc);
        l_ch(p, ' ');
        l_u64(p, us);
        l_str(p, "us");
        l_emit(p);
        return next_key(p);
    }
    struct smc_reply d;
    smc_dec_reply(r, &d);
    u8 b[SMC_PROBE_READ_MAX];
    if (size <= 4) {
        smc_small_data(d.value, size, b);
    } else {
        for (u32 k = 0; k < size; k++)
            b[k] = p->rd8(p->shmem + k);
    }
    l_str(p, " raw ");
    for (u32 k = 0; k < size; k++)
        l_hex8(p, b[k]);
    l_str(p, " rlen ");
    l_u64(p, smc_reply_len(&d));
    l_str(p, " val ");
    s32 milli = 0;
    switch (smc_val_decode_milli(p->info.type, b, size, false, &milli)) {
    case SMC_VAL_OK:
        l_s32(p, milli);
        break;
    case SMC_VAL_UNSUPPORTED:
        l_str(p, "unsupported");
        break;
    case SMC_VAL_NAN:
        l_str(p, "nan");
        break;
    case SMC_VAL_SAT:
        l_str(p, "sat");
        break;
    default:
        l_str(p, "badsize");
        break;
    }
    l_ch(p, ' ');
    l_u64(p, us);
    l_str(p, "us");
    l_emit(p);
    return next_key(p);
}

void smc_probe_init(struct smc_probe *p, struct smc_engine *e, const u8 *shmem, u32 shmem_len, smc_probe_put put,
                    void *ctx)
{
    if (!p)
        return;
    p->e = e;
    p->shmem = (shmem && shmem_len >= SMC_PROBE_SHMEM_MIN) ? shmem : NULL;
    p->rd8 = rd8_plain;
    p->put = put;
    p->ctx = ctx;
    p->info0_done = false;
    p->phase_b = false;
    p->names = NULL;
    p->names_cap = 0;
    p->wanted = 0;
    p->nkeys = 0;
    p->i = 0;
    p->key = 0;
    p->info = (struct smc_probe_info){0};
    l_reset(p);
    if (!e || !e->x || !e->x->now_us) {
        p->t0_us = 0;
        p->state = SMC_PROBE_STOPPED;
        return;
    }
    p->t0_us = now_us(p);
    p->state = SMC_PROBE_COUNT;
}

void smc_probe_set_names(struct smc_probe *p, u32 *names, u32 cap)
{
    if (!p)
        return;
    p->names = names;
    p->names_cap = names ? cap : 0;
}

void smc_probe_set_rd8(struct smc_probe *p, smc_probe_rd8 rd8)
{
    if (p)
        p->rd8 = rd8 ? rd8 : rd8_plain;
}

bool smc_probe_step(struct smc_probe *p)
{
    if (!p || p->state == SMC_PROBE_DONE || p->state == SMC_PROBE_STOPPED)
        return false;
    if (p->e->dead)
        return stop(p, "dead");
    if (now_us(p) - p->t0_us > SMC_PROBE_BUDGET_US)
        return stop(p, "budget");

    switch (p->state) {
    case SMC_PROBE_COUNT:
        return step_count(p);
    case SMC_PROBE_INDEX:
        return step_index(p);
    case SMC_PROBE_INFO:
        return step_info(p);
    case SMC_PROBE_READ:
        return step_read(p);
    default:
        return finish(p, SMC_PROBE_STOPPED);
    }
}
