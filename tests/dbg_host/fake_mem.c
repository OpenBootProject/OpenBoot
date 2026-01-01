// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fake_mem.h"
#include "dbg/dbg_guard.h"
#include "dbg/dbg_hw.h"
#include "tso_h2a.h"

/* The H2a own-row hook (dbg_core.c on hardware): canned values so the monitor tests can check the line.
 * The canned HCR carries E2H=0, the real debug-core state (dbg_core_entry runs before
 * exception_initialize): the own line must show e2h=0, never an EL2-bank claim. fake_tsoh2a_own_valid
 * lets a test drop a field's bit: a guarded fault on hardware prints "undef" and must not stop the post. */
u64 fake_tsoh2a_own_valid = TSO_H2A_F_ALL;

void dbg_tsoh2a_own_row(struct tso_h2a_row *row)
{
    row->val[TSO_H2A_R_HCR] = BIT(31); /* RW set, E2H clear */
    row->val[TSO_H2A_R_MIDR] = 0x11111111;
    row->val[TSO_H2A_R_MPIDR] = 0x777;
    row->val[TSO_H2A_R_AIDR] = 0x8800000000000000ULL;
    row->val[TSO_H2A_R_ACTLR_EL2] = 0x222;
    row->val[TSO_H2A_R_ACTLR_EL1] = 0x333;
    row->val[TSO_H2A_R_ACTLR_EL12] = 0x444;
    row->valid = fake_tsoh2a_own_valid;
    row->state = TSO_H2A_DONE;
}

#define MAX_RANGES 64

struct range {
    u64 addr, len;
    u8 *host;
    u32 (*rd)(u64 off);
    void (*wr)(u64 off, u32 v);
};

#define MAX_CACHEOPS 256

/* the ranges one cache operation was called on, at most MAX_CACHEOPS between clears */
struct cacheops {
    const char *name;
    struct { const u8 *p; u64 n; } log[MAX_CACHEOPS];
    int count;
};

static struct range maps[MAX_RANGES], faults[MAX_RANGES], wfaults[MAX_RANGES], mmios[MAX_RANGES];
static int nmaps, nfaults, nwfaults, nmmios;
static bool serror;
static struct cacheops civac = {.name = "dc civac"}, cvac = {.name = "dc cvac"}, ivau = {.name = "ic ivau"};

u64 fake_now, fake_now_step;
u32 fake_parks;
u64 fake_park_slot;

static void (*read_hook)(u64 addr, u64 len, void *ctx);
static void *read_hook_ctx;

static void add(struct range *r, int *n, struct range v)
{
    if (*n == MAX_RANGES) {
        fprintf(stderr, "fake_mem: more than %d ranges\n", MAX_RANGES);
        exit(2);
    }
    r[(*n)++] = v;
}

void fake_mem_map(u64 addr, void *host, u64 len)
{
    add(maps, &nmaps, (struct range){.addr = addr, .len = len, .host = host});
}

void fake_mem_fault(u64 addr, u64 len)
{
    add(faults, &nfaults, (struct range){.addr = addr, .len = len});
}

/* Guarded WRITES to [addr, addr + len) fault; reads still work (no clearing). */
void fake_mem_write_fault(u64 addr, u64 len)
{
    add(wfaults, &nwfaults, (struct range){.addr = addr, .len = len});
}

void fake_mem_mmio(u64 addr, u64 len, u32 (*rd)(u64 off), void (*wr)(u64 off, u32 v))
{
    add(mmios, &nmmios, (struct range){.addr = addr, .len = len, .rd = rd, .wr = wr});
}

void fake_mem_read_hook(void (*hook)(u64 addr, u64 len, void *ctx), void *ctx)
{
    read_hook = hook;
    read_hook_ctx = ctx;
}

void fake_mem_set_serror(bool on)
{
    serror = on;
}

/* The host byte behind a target address, or NULL if an access there faults (unmapped included). */
static u8 *lookup(u64 addr)
{
    for (int i = 0; i < nfaults; i++)
        if (addr - faults[i].addr < faults[i].len)
            return NULL;
    for (int i = 0; i < nmaps; i++)
        if (addr - maps[i].addr < maps[i].len)
            return maps[i].host + (addr - maps[i].addr);
    return NULL;
}

int dbg_mem_read(u64 addr, void *dst, u32 len)
{
    u8 *d = dst;

    if (read_hook)
        read_hook(addr, len, read_hook_ctx);
    for (u32 i = 0; i < len; i++) {
        u8 *p = lookup(addr + i);
        if (!p)
            return DBG_EFAULT;
        d[i] = *p;
    }
    return DBG_OK;
}

u64 fake_mem_writes;

int dbg_mem_write(u64 addr, const void *src, u32 len)
{
    const u8 *s = src;

    fake_mem_writes++;

    for (u32 i = 0; i < len; i++) {
        for (int j = 0; j < nwfaults; j++)
            if (addr + i - wfaults[j].addr < wfaults[j].len)
                return DBG_EFAULT;
        u8 *p = lookup(addr + i);
        if (!p)
            return DBG_EFAULT;
        *p = s[i];
    }
    return DBG_OK;
}

static bool valid_width(u32 width)
{
    return width == 1 || width == 2 || width == 4 || width == 8;
}

int dbg_mmio_read(u64 addr, u32 width, u64 *val)
{
    u64 v = 0;

    if (!valid_width(width) || dbg_mem_read(addr, &v, width))
        return DBG_EFAULT;
    *val = v;
    return DBG_OK;
}

int dbg_mmio_write(u64 addr, u32 width, u64 val)
{
    if (!valid_width(width))
        return DBG_EFAULT;
    return dbg_mem_write(addr, &val, width);
}

u64 fake_park_pad;
/* the image's park pad and its probe pair (start.S on hardware): only their addresses are used on the host */
const u8 dbg_park_pad[0x48], dbg_park_pad_probe[8], dbg_park_pad_end[1];

void dbg_park(u64 slot, u64 pad)
{
    fake_parks++;
    fake_park_slot = slot;
    fake_park_pad = pad;
}

u64 fake_park_probe_ret = 0x5052;
u32 fake_park_probes;
u64 fake_park_probe_target;

u64 dbg_park_probe(u64 target)
{
    fake_park_probes++;
    fake_park_probe_target = target;
    return fake_park_probe_ret;
}

int dbg_ram_write(u64 a, const void *p, u32 n)
{
    return dbg_mem_write(a, p, n);
}

bool dbg_serror_pending(void)
{
    return serror;
}

u64 dbg_guard_last_esr(void)
{
    return FAKE_MEM_FAULT_ESR;
}

/* Unguarded MMIO: an mmio window first; otherwise an unmapped read returns 0 and an unmapped write
 * is dropped. */
u32 dbg_rd32(u64 a)
{
    u32 v = 0;

    for (int i = 0; i < nmmios; i++)
        if (a - mmios[i].addr < mmios[i].len)
            return mmios[i].rd(a - mmios[i].addr);
    dbg_mem_read(a, &v, 4);
    return v;
}

void dbg_wr32(u64 a, u32 v)
{
    fake_mem_writes++;
    for (int i = 0; i < nmmios; i++) {
        if (a - mmios[i].addr < mmios[i].len) {
            mmios[i].wr(a - mmios[i].addr, v);
            return;
        }
    }
    dbg_mem_write(a, &v, 4);
}

u64 dbg_now(void)
{
    u64 t = fake_now;

    fake_now += fake_now_step;
    return t;
}

u64 dbg_ticks_per_ms(void)
{
    return 1000;
}

void dbg_dmb(void)
{
}

void dbg_dsb(void)
{
}

static void cacheop(struct cacheops *c, const void *p, u64 n)
{
    if (c->count == MAX_CACHEOPS) {
        fprintf(stderr, "fake_mem: more than %d %s calls\n", MAX_CACHEOPS, c->name);
        exit(2);
    }
    c->log[c->count].p = p;
    c->log[c->count++].n = n;
}

static bool cacheop_covers(const struct cacheops *c, const void *p, u64 n)
{
    for (int i = 0; i < c->count; i++)
        if ((const u8 *)p >= c->log[i].p && (const u8 *)p + n <= c->log[i].p + c->log[i].n)
            return true;
    return false;
}

void dbg_dc_civac(const void *p, u64 n)
{
    cacheop(&civac, p, n);
}

void fake_mem_civac_clear(void)
{
    civac.count = 0;
}

bool fake_mem_civac_covers(const void *p, u64 n)
{
    return cacheop_covers(&civac, p, n);
}

void dbg_dc_cvac(const void *p, u64 n)
{
    cacheop(&cvac, p, n);
}

void fake_mem_cvac_clear(void)
{
    cvac.count = 0;
}

bool fake_mem_cvac_covers(const void *p, u64 n)
{
    return cacheop_covers(&cvac, p, n);
}

void dbg_ic_ivau(const void *p, u64 n)
{
    cacheop(&ivau, p, n);
}

void fake_mem_ivau_clear(void)
{
    ivau.count = 0;
}

bool fake_mem_ivau_covers(const void *p, u64 n)
{
    return cacheop_covers(&ivau, p, n);
}
