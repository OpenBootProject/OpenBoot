// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Host test for the stage-2 _CPC and _PSD objects of the CPUS SSDT (CpuSsdt.c, OPENBOOT_ACPI_CPPC, ; design-stage2-cppc.md
// S7, S15 B3/B9; rulings R-C1, R-C2, R-C3). Built twice by uefi/test.sh: with -DOPENBOOT_ACPI_CPPC (everything) and without (only
// cpc_absent_without_flag: a CPPC_VALID record still builds the plain table). Parses the serialized AML bytes.
// With OPENBOOT_AML_OUT=<dir> the flagged build writes <dir>/CPPC.aml (input of uefi/tests/check_aml_winbuild.sh).

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <PiDxe.h>
#include <IndustryStandard/Acpi65.h>
#include <Library/OpenBootHandoffLib.h>
#include <Protocol/AcpiTable.h>
#include "OpenBootAcpiDxe.h"
#include "CpuSsdt.h"

#define CPUS 16U
#define CPUS_ALL 18U                                            /* the M5 Pro: every guest CPU, CPPC_MAX_CPUS */
#define CPPC_BASE 0x1F001200000ULL
/* the flag-off build runs only cpc_absent_without_flag and does not use the AML parsing helpers */
#define MAYBE_UNUSED __attribute__((unused))

/* The constants of openboot/src/cppc_model.h (cppc_model_ref.c, compiled apart: openboot's types.h cannot share a unit with EDK2). */
struct cppc_model_ref {
    unsigned long long win_base;
    unsigned int win_size, max_cpus, stride, desired, minimum, maximum, perf_limited, ref_ctr, del_ctr, guaranteed, enable;
};
extern const struct cppc_model_ref cppc_model_ref;

/* The T6050 tables of cpuperf_t6050.c (PROVEN /arm-io/pmgr voltage-states22/23/5-sram), first five states: the ceiling index is 4. */
static const UINT32 khz_m[5] = {1344000, 1644000, 1992000, 2304000, 2652000};
static const UINT32 khz_p[5] = {1308000, 1620000, 1980000, 2292000, 2580000};

/* The T6050 16-vCPU record of plus CPPC_VALID (window 0x1F001200000, 0x1000): CpuCluster 0 x6, 1 x6, 2 x4, CeilingIndex 4. */
static OPENBOOT_CPUPERF_EXTENSION record_n(int cppc, UINT32 cpus)
{
    OPENBOOT_CPUPERF_EXTENSION r;
    UINT32 i, s;

    memset(&r, 0, sizeof r);
    r.Header.Type = OPENBOOT_EXT_CPUPERF;
    r.Header.Size = sizeof r;
    r.Version = OPENBOOT_CPUPERF_VERSION;
    r.ClusterCount = 3;
    r.CpuCount = cpus;
    for (i = 0; i < cpus; i++)
        r.CpuCluster[i] = (UINT8)(i < 6 ? 0 : i < 12 ? 1 : 2);
    for (i = 0; i < 3; i++) {
        r.Clusters[i].ClusterId = i;
        r.Clusters[i].L2CacheSize = i < 2 ? 8388608U : 16777216U;
        r.Clusters[i].StateCount = i < 2 ? 15 : 20;
        for (s = 0; s < 5; s++)
            r.Clusters[i].StateKhz[s] = i < 2 ? khz_m[s] : khz_p[s];
        /* states 5.. only need to be strictly increasing for the handoff validator, which this test does not run */
        for (s = 5; s < r.Clusters[i].StateCount; s++)
            r.Clusters[i].StateKhz[s] = r.Clusters[i].StateKhz[s - 1] + 100000U;
        r.Clusters[i].CeilingIndex = 4;
    }
    r.Clusters[2].Flags = OPENBOOT_CPUPERF_CL_P;
    if (cppc) {
        r.Flags |= OPENBOOT_CPUPERF_CPPC_VALID;
        r.CppcBase = CPPC_BASE;
        r.CppcSize = 0x1000;
    }
    return r;
}

static OPENBOOT_CPUPERF_EXTENSION record(int cppc)
{
    return record_n(cppc, CPUS);
}

static UINTN pkglen(const UINT8 *p, UINT32 *len)
{
    UINTN follow = p[0] >> 6;
    UINT32 v = follow ? (p[0] & 0x0F) : (p[0] & 0x3F);
    UINTN k;

    for (k = 1; k <= follow; k++)
        v |= (UINT32)p[k] << (4 * k + 4 * (k - 1));
    *len = v;
    return follow + 1;
}

static const UINT8 *find(const UINT8 *table, UINTN length, const void *needle, UINTN size)
{
    UINTN index;
    for (index = 0; index + size <= length; index++) {
        if (!memcmp(table + index, needle, size))
            return table + index;
    }
    return NULL;
}

static UINTN count(const UINT8 *table, UINTN length, const void *needle, UINTN size)
{
    UINTN index, n = 0;
    for (index = 0; index + size <= length; index++) {
        if (!memcmp(table + index, needle, size))
            n++;
    }
    return n;
}

/* Locates Device (name) as 5B 82 <PkgLength> <name> and returns its body (after the name) and length; NULL if absent. */
MAYBE_UNUSED static const UINT8 *device_body(const UINT8 *t, UINTN length, const char *name, UINT32 *body_len)
{
    UINTN i;

    for (i = 0; i + 8 <= length; i++) {
        UINT32 len;
        UINTN hdr;

        if (t[i] != 0x5B || t[i + 1] != 0x82)
            continue;
        hdr = pkglen(t + i + 2, &len);
        if (memcmp(t + i + 2 + hdr, name, 4))
            continue;
        assert(len >= hdr + 4 && i + 2 + len <= length);
        *body_len = len - (UINT32)hdr - 4;
        return t + i + 2 + hdr + 4;
    }
    return NULL;
}

/* One decoded package element: an integer or a Generic Register resource descriptor in a ResourceTemplate buffer. */
struct elem {
    int is_reg;
    UINT64 val;                                 /* integer value */
    UINT8 as, width, bit_off, access;           /* GAS fields of a register */
    UINT64 addr;
};

/* Decodes one element at p (inside a package ending at end); returns the byte after it. */
static const UINT8 *decode_elem(const UINT8 *p, const UINT8 *end, struct elem *e)
{
    memset(e, 0, sizeof *e);
    assert(p < end);
    switch (p[0]) {
    case 0x00: e->val = 0; return p + 1;
    case 0x01: e->val = 1; return p + 1;
    case 0x0A: e->val = p[1]; return p + 2;
    case 0x0B: e->val = (UINT64)p[1] | ((UINT64)p[2] << 8); return p + 3;
    case 0x0C: {
        UINT32 v;
        memcpy(&v, p + 1, 4);
        e->val = v;
        return p + 5;
    }
    case 0x11: {
        UINT32 len;
        UINTN hdr = pkglen(p + 1, &len);
        const UINT8 *b = p + 1 + hdr;        /* BufferSize (a ByteConst here), then the bytes */
        const UINT8 *next = p + 1 + len;
        const UINT8 *d;

        assert(next <= end && b[0] == 0x0A && b[1] == 0x11);   /* 17 bytes: descriptor (15) + end tag (2) */
        d = b + 2;
        assert(next - d == 17);
        assert(d[0] == 0x82 && d[1] == 0x0C && d[2] == 0x00);  /* Generic Register Descriptor, length 12 */
        assert(d[15] == 0x79);                                 /* End Tag */
        e->is_reg = 1;
        e->as = d[3];
        e->width = d[4];
        e->bit_off = d[5];
        e->access = d[6];
        memcpy(&e->addr, d + 7, 8);
        return next;
    }
    default:
        assert(!"unexpected AML opcode in _CPC");
    }
    return NULL;
}

/* Finds Name (<nm>, Package (...)) inside [body, body+len) and decodes its elements; returns the declared element count. */
MAYBE_UNUSED static unsigned decode_package(const UINT8 *body, UINT32 len, const char *nm, struct elem *out, unsigned max, const UINT8 **after)
{
    UINT8 key[6] = {0x08, (UINT8)nm[0], (UINT8)nm[1], (UINT8)nm[2], (UINT8)nm[3], 0x12};
    const UINT8 *p = find(body, len, key, sizeof key);
    UINT32 plen;
    UINTN hdr;
    const UINT8 *end, *q;
    unsigned n, i;

    assert(p != NULL);
    p += sizeof key;
    hdr = pkglen(p, &plen);
    end = p + plen;
    assert(end <= body + len);
    q = p + hdr;
    n = *q++;
    assert(n <= max);
    for (i = 0; i < n; i++)
        q = decode_elem(q, end, &out[i]);
    assert(q == end);
    if (after != NULL)
        *after = end;
    return n;
}

MAYBE_UNUSED static void write_dump(const UINT8 *t, UINTN length, const char *file)
{
    const char *dir = getenv("OPENBOOT_AML_OUT");

    if (dir != NULL && dir[0] != 0) {
        char path[4096];
        FILE *f;

        snprintf(path, sizeof path, "%s/%s", dir, file);
        f = fopen(path, "wb");
        assert(f != NULL && fwrite(t, 1, length, f) == length);
        fclose(f);
    }
}

#if defined(OPENBOOT_ACPI_CPPC)

enum { E_NUM, E_REV, E_HIGH, E_NOM, E_LNL, E_LOW, E_GUAR, E_DES, E_MIN, E_MAX, E_PRT, E_TW, E_WRAP, E_REF, E_DEL, E_PL, E_EN, E_AUTO,
       E_AAW, E_EPP, E_REFP, E_LFREQ, E_NFREQ, E_COUNT };

static EFI_ACPI_DESCRIPTION_HEADER *build(const OPENBOOT_CPUPERF_EXTENSION *r)
{
    EFI_ACPI_DESCRIPTION_HEADER *h = NULL;

    assert(CpusSsdtBuild(r, &h) == EFI_SUCCESS && h != NULL);
    return h;
}

static const UINT8 *cpu_body(const UINT8 *t, UINTN length, UINT32 cpu, UINT32 *blen)
{
    char name[5];
    const UINT8 *b;

    snprintf(name, sizeof name, "C%03X", cpu);
    b = device_body(t, length, name, blen);
    assert(b != NULL);
    return b;
}

/* 23 elements in ACPI 6.5 Table 8.23 order with the right kind (integer or register) at each position, revision 3; the dump for asl.exe. */
static void cpc_23_entries_in_order(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record(1);
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const UINT8 *t = (const UINT8 *)h;
    static const int is_reg[E_COUNT] = {
        [E_GUAR] = 1, [E_DES] = 1, [E_MIN] = 1, [E_MAX] = 1, [E_PRT] = 1, [E_TW] = 1, [E_REF] = 1, [E_DEL] = 1, [E_PL] = 1, [E_EN] = 1,
        [E_AAW] = 1, [E_EPP] = 1, [E_WRAP] = 1,   /* fxppm has no Integer row for index 12 */
    };
    UINT32 cpu;

    for (cpu = 0; cpu < CPUS; cpu++) {
        UINT32 blen;
        const UINT8 *b = cpu_body(t, h->Length, cpu, &blen);
        struct elem e[E_COUNT];
        unsigned n, i;

        n = decode_package(b, blen, "_CPC", e, E_COUNT, NULL);
        assert(n == 23);
        assert(!e[E_NUM].is_reg && e[E_NUM].val == 23);
        assert(!e[E_REV].is_reg && e[E_REV].val == 3);
        for (i = 0; i < E_COUNT; i++)
            assert((e[i].is_reg != 0) == (is_reg[i] != 0));
        /* the unsupported optional registers are the NULL resource (SystemMemory, 0, 0, 0, 0), not an integer */
        assert(e[E_PRT].as == 0 && e[E_PRT].width == 0 && e[E_PRT].bit_off == 0 && e[E_PRT].access == 0 && e[E_PRT].addr == 0);
        assert(e[E_TW].width == 0 && e[E_TW].addr == 0 && e[E_AAW].width == 0 && e[E_AAW].addr == 0);
        assert(e[E_EPP].width == 0 && e[E_EPP].addr == 0);
        /* CounterWraparoundTime is a NULL register too: fxppm.sys accepts only a Buffer at index 12 and rejects the whole _CPC otherwise */
        assert(e[E_WRAP].is_reg && e[E_WRAP].as == 0 && e[E_WRAP].width == 0 && e[E_WRAP].bit_off == 0 && e[E_WRAP].access == 0 &&
               e[E_WRAP].addr == 0);
        assert(e[E_AUTO].val == 0 && e[E_REFP].val == 0);
    }
    write_dump(t, h->Length, "CPPC.aml");
    free(h);
}

/* Every register of every CPU: SystemMemory, bit offset 0, 32 bit with DWORD access or 64 bit with QWORD access, address
 * CppcBase + 0x40 i + offset; the spot values of the plan (CPU 0 DESIRED, CPU 15 DELIVERED, CPU 0 GUARANTEED). */
static void cpc_register_addresses(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record(1);
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const UINT8 *t = (const UINT8 *)h;
    static const struct { int idx; UINT32 off; UINT8 width, access; } regs[] = {
        {E_GUAR, 0x20, 32, 3}, {E_DES, 0x00, 32, 3}, {E_MIN, 0x04, 32, 3}, {E_MAX, 0x08, 32, 3},
        {E_REF, 0x10, 64, 4},  {E_DEL, 0x18, 64, 4}, {E_PL, 0x0c, 32, 3},  {E_EN, 0x24, 32, 3},
    };
    UINT32 cpu;
    unsigned k;

    for (cpu = 0; cpu < CPUS; cpu++) {
        UINT32 blen;
        const UINT8 *b = cpu_body(t, h->Length, cpu, &blen);
        struct elem e[E_COUNT];

        assert(decode_package(b, blen, "_CPC", e, E_COUNT, NULL) == 23);
        for (k = 0; k < sizeof regs / sizeof regs[0]; k++) {
            const struct elem *x = &e[regs[k].idx];

            assert(x->is_reg && x->as == 0 /* SystemMemory */ && x->bit_off == 0);
            assert(x->width == regs[k].width && x->access == regs[k].access);
            assert(x->addr == CPPC_BASE + 0x40ULL * cpu + regs[k].off);
        }
        if (cpu == 0) {
            assert(e[E_DES].addr == 0x1F001200000ULL && e[E_GUAR].addr == 0x1F001200020ULL);
        }
        if (cpu == 15)
            assert(e[E_DEL].addr == 0x1F0012003D8ULL);
    }
    free(h);
}

/* Highest, Nominal, LowestNonlinear, Lowest, LowestFrequency, NominalFrequency per cluster, in the MHz unit. */
static void cpc_integers_per_cluster(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record(1);
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const UINT8 *t = (const UINT8 *)h;
    UINT32 cpu;

    for (cpu = 0; cpu < CPUS; cpu++) {
        UINT32 blen;
        const UINT8 *b = cpu_body(t, h->Length, cpu, &blen);
        struct elem e[E_COUNT];
        UINT64 hi = cpu < 12 ? 2652 : 2580, lo = cpu < 12 ? 1344 : 1308;

        assert(decode_package(b, blen, "_CPC", e, E_COUNT, NULL) == 23);
        assert(e[E_HIGH].val == hi && e[E_NOM].val == hi && e[E_LNL].val == lo && e[E_LOW].val == lo);
        assert(e[E_LFREQ].val == e[E_LOW].val && e[E_NFREQ].val == e[E_NOM].val);
        assert(e[E_LFREQ].val == lo && e[E_NFREQ].val == hi);
    }
    /* A different ceiling moves Nominal and Highest together (CppcMaxIndex == CeilingIndex, R-C3) and keeps Lowest. */
    r.Clusters[0].CeilingIndex = 2;
    free(h);
    h = build(&r);
    t = (const UINT8 *)h;
    {
        UINT32 blen;
        const UINT8 *b = cpu_body(t, h->Length, 0, &blen);
        struct elem e[E_COUNT];

        assert(decode_package(b, blen, "_CPC", e, E_COUNT, NULL) == 23);
        assert(e[E_HIGH].val == 1992 && e[E_NOM].val == 1992 && e[E_LOW].val == 1344 && e[E_NFREQ].val == 1992);
        b = cpu_body(t, h->Length, 6, &blen);
        assert(decode_package(b, blen, "_CPC", e, E_COUNT, NULL) == 23);
        assert(e[E_HIGH].val == 2652);
    }
    free(h);
}

/* _PSD: Package { Package { 5, 0, Domain = cluster, 0xFE, NumProc = guest CPUs of the cluster } } (R-C2). */
static void psd_domains(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record(1);
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const UINT8 *t = (const UINT8 *)h;
    UINT32 cpu;
    UINTN per_domain[3] = {0, 0, 0};

    for (cpu = 0; cpu < CPUS; cpu++) {
        UINT32 blen, plen, ilen;
        const UINT8 *b = cpu_body(t, h->Length, cpu, &blen);
        UINT8 key[6] = {0x08, '_', 'P', 'S', 'D', 0x12};
        const UINT8 *p = find(b, blen, key, sizeof key), *end, *q, *iend;
        struct elem e[5];
        UINTN hdr, ihdr;
        unsigned i;
        UINT32 domain = cpu < 6 ? 0 : cpu < 12 ? 1 : 2;

        assert(p != NULL);
        p += sizeof key;
        hdr = pkglen(p, &plen);
        end = p + plen;
        q = p + hdr;
        assert(*q++ == 1);                     /* one inner package */
        assert(*q++ == 0x12);
        ihdr = pkglen(q, &ilen);
        iend = q + ilen;
        assert(iend == end);
        q += ihdr;
        assert(*q++ == 5);                     /* five entries */
        for (i = 0; i < 5; i++) {
            q = decode_elem(q, iend, &e[i]);
            assert(!e[i].is_reg);
        }
        assert(q == iend);
        assert(e[0].val == 5 && e[1].val == 0);
        assert(e[2].val == domain);
        assert(e[3].val == 0xFE);
        assert(e[4].val == (domain == 2 ? 4U : 6U));
        per_domain[domain]++;
    }
    assert(per_domain[0] == 6 && per_domain[1] == 6 && per_domain[2] == 4);
    free(h);
}

/* 16 _CPC and 16 _PSD in the table, and the stage-1 devices underneath are unchanged (_HID, _UID before the new names). */
static void cpc_counts_and_no_osc(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record(1);
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const UINT8 *t = (const UINT8 *)h;
    UINT32 sum = 0, i;

    assert(count(t, h->Length, "ACPI0007", 8) == 16);
    assert(count(t, h->Length, "_CPC", 4) == 16 && count(t, h->Length, "_PSD", 4) == 16);
    assert(!find(t, h->Length, "_OSC", 4));                     /* U-C9: no _OSC object (B3) */
    assert(!find(t, h->Length, "_PSS", 4) && !find(t, h->Length, "_PPC", 4) && !find(t, h->Length, "_PCT", 4));
    for (i = 0; i < h->Length; i++)
        sum += t[i];
    assert((UINT8)sum == 0);                                   /* checksum covers the longer table */
    assert(h->Revision == 2 && !memcmp(&h->OemTableId, "CPUS    ", 8));
    free(h);
}

/* The plain table that a record builds when its CPPC part is dropped (no CPPC_VALID, no window). */
static EFI_ACPI_DESCRIPTION_HEADER *plain_of(const OPENBOOT_CPUPERF_EXTENSION *r)
{
    OPENBOOT_CPUPERF_EXTENSION p = *r;

    p.Flags &= ~OPENBOOT_CPUPERF_CPPC_VALID;
    p.CppcBase = 0;
    p.CppcSize = 0;
    return build(&p);
}

/*
 * A CPPC_VALID record that _CPC cannot describe is not refused (final-review S-6, T21 S2): the CPUS SSDT is built without _CPC and
 * _PSD, byte-identical to the plain table of the same record, so the install goes on to the PPTT and DBG2.
 */
static void expect_plain_table(const OPENBOOT_CPUPERF_EXTENSION *r)
{
    EFI_ACPI_DESCRIPTION_HEADER *h = NULL, *want;

    assert(CpusSsdtBuild(r, &h) == EFI_SUCCESS && h != NULL);
    want = plain_of(r);
    assert(h->Length == want->Length && !memcmp(h, want, h->Length));
    assert(count((const UINT8 *)h, h->Length, "ACPI0007", 8) == r->CpuCount);
    assert(!find((const UINT8 *)h, h->Length, "_CPC", 4) && !find((const UINT8 *)h, h->Length, "_PSD", 4));
    free(h);
    free(want);
}

/*
 * CPPC_VALID with a window that cannot hold the blocks, a misaligned base, a CPU count the model does not serve or a bad cluster map
 * gives the plain table. The cluster and ceiling inputs are far out of range (a later clause must not be able to catch them): with
 * the bounds clause removed the generator would index Clusters[200] / StateKhz[0x40000000].
 */
static void cpc_bad_record_builds_plain(void)
{
    OPENBOOT_CPUPERF_EXTENSION r;
    EFI_ACPI_DESCRIPTION_HEADER *h;

    r = record(1);
    r.CppcSize = 0x40 * CPUS - 1;                               /* last block does not fit */
    expect_plain_table(&r);
    r = record(1);
    r.CppcSize = 0x40 * CPUS;                                   /* exactly fits */
    h = build(&r);
    assert(find((const UINT8 *)h, h->Length, "_CPC", 4) != NULL);
    free(h);
    r = record(1);
    r.CppcBase = CPPC_BASE + 4;                                 /* 64-bit registers would be misaligned */
    expect_plain_table(&r);
    r = record(1);
    r.CppcBase = ~0ULL - 0x100;                                 /* window wraps */
    r.CppcBase &= ~7ULL;
    expect_plain_table(&r);
    r = record(1);
    r.CpuCluster[3] = 3;                                        /* cluster beyond ClusterCount */
    expect_plain_table(&r);
    r = record(1);
    r.CpuCluster[3] = 200;                                      /* far beyond: no later clause catches it */
    expect_plain_table(&r);
    r = record(1);
    r.Clusters[1].CeilingIndex = r.Clusters[1].StateCount;      /* ceiling outside the table */
    expect_plain_table(&r);
    r = record(1);
    r.Clusters[1].CeilingIndex = 0x40000000U;                   /* far outside: StateKhz[] is 24 entries */
    expect_plain_table(&r);
    r = record(1);
    r.Clusters[0].StateKhz[0] = 500;                            /* Lowest rounds to 0 MHz: _CPC integers must be nonzero */
    expect_plain_table(&r);
}

/* The EL2 register model serves CPPC_MAX_CPUS (18) CPUs: the record of all 18 guest CPUs gets 18 ACPI0007 devices, each with its _CPC and
 * _PSD, CPU 16 and 17 in the P domain (6 CPUs), and the block of C011 at 0x440. A CPU count past the SMP maximum builds no table. */
static void cpc_for_18_devices(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record_n(1, CPUS_ALL);
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const UINT8 *t = (const UINT8 *)h;
    UINT32 cpu;

    assert(count(t, h->Length, "ACPI0007", 8) == 18);
    assert(count(t, h->Length, "_CPC", 4) == 18 && count(t, h->Length, "_PSD", 4) == 18);
    for (cpu = 0; cpu < CPUS_ALL; cpu++) {
        UINT32 blen;
        const UINT8 *b = cpu_body(t, h->Length, cpu, &blen);
        struct elem e[E_COUNT];
        UINT64 hi = cpu < 12 ? 2652 : 2580;

        assert(decode_package(b, blen, "_CPC", e, E_COUNT, NULL) == 23);
        assert(e[E_DES].addr == CPPC_BASE + 0x40ULL * cpu && e[E_REF].addr == CPPC_BASE + 0x40ULL * cpu + 0x10);
        assert(e[E_DEL].addr == CPPC_BASE + 0x40ULL * cpu + 0x18 && e[E_EN].addr == CPPC_BASE + 0x40ULL * cpu + 0x24);
        assert(e[E_HIGH].val == hi && e[E_NOM].val == hi);
    }
    {
        UINT32 blen;
        struct elem e[E_COUNT];
        const UINT8 *b = cpu_body(t, h->Length, 17, &blen);

        assert(decode_package(b, blen, "_CPC", e, E_COUNT, NULL) == 23);
        assert(e[E_DES].addr == 0x1F001200440ULL && e[E_DEL].addr == 0x1F001200458ULL);
        assert(find(t, h->Length, "C011", 4) != NULL && find(t, h->Length, "C012", 4) == NULL);
    }
    for (cpu = 12; cpu < CPUS_ALL; cpu++) {                     /* the P domain lists six CPUs now */
        UINT32 blen, plen;
        const UINT8 *b = cpu_body(t, h->Length, cpu, &blen);
        UINT8 key[6] = {0x08, '_', 'P', 'S', 'D', 0x12};
        const UINT8 *p = find(b, blen, key, sizeof key), *q;
        struct elem e[5];
        unsigned i;

        assert(p != NULL);
        p += sizeof key;
        q = p + pkglen(p, &plen);
        assert(*q++ == 1 && *q++ == 0x12);
        {
            UINT32 ilen;

            q += pkglen(q, &ilen);
        }
        assert(*q++ == 5);
        for (i = 0; i < 5; i++)
            q = decode_elem(q, b + blen, &e[i]);
        assert(e[2].val == 2 && e[4].val == 6);
    }
    free(h);
    r = record_n(1, CPUS_ALL);
    r.CppcSize = 0x40 * CPUS_ALL - 1;                           /* the last block does not fit */
    expect_plain_table(&r);
    r = record_n(1, CPUS_ALL);
    r.CppcSize = 0x40 * CPUS_ALL;                               /* exactly fits */
    h = build(&r);
    assert(count((const UINT8 *)h, h->Length, "_CPC", 4) == 18);
    free(h);
    r = record_n(1, CPUS_ALL);                                  /* more CPUs than the SSDT or the record hold: no table at all */
    r.CpuCount = CPUS_ALL + 1;
    h = NULL;
    assert(CpusSsdtBuild(&r, &h) != EFI_SUCCESS && h == NULL);
}

/* The copies of the window layout in CpuSsdt.h equal openboot/src/cppc_model.h (compiled apart in cppc_model_ref.c). */
static void cpc_offsets_match_model(void)
{
    assert(cppc_model_ref.win_base == CPUS_CPPC_WIN_BASE && cppc_model_ref.win_base == CPPC_BASE);
    assert(cppc_model_ref.win_size == CPUS_CPPC_WIN_SIZE);
    assert(cppc_model_ref.max_cpus == CPUS_CPPC_MAX_CPUS && cppc_model_ref.max_cpus == CPUS_ALL);
    assert(cppc_model_ref.stride == CPUS_CPPC_STRIDE);
    assert(cppc_model_ref.desired == CPUS_CPPC_DESIRED);
    assert(cppc_model_ref.minimum == CPUS_CPPC_MINIMUM);
    assert(cppc_model_ref.maximum == CPUS_CPPC_MAXIMUM);
    assert(cppc_model_ref.perf_limited == CPUS_CPPC_PERF_LIMITED);
    assert(cppc_model_ref.ref_ctr == CPUS_CPPC_REF_CTR);
    assert(cppc_model_ref.del_ctr == CPUS_CPPC_DEL_CTR);
    assert(cppc_model_ref.guaranteed == CPUS_CPPC_GUARANTEED);
    assert(cppc_model_ref.enable == CPUS_CPPC_ENABLE);
}

#endif /* OPENBOOT_ACPI_CPPC */

/* With the flag off, or with a record that has no CPPC_VALID, the table is the plain table: no _CPC, no _PSD. */
static void cpc_absent_without_flag(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record(0);
    EFI_ACPI_DESCRIPTION_HEADER *h = NULL, *h1 = NULL;
    const UINT8 *t;

    assert(CpusSsdtBuild(&r, &h) == EFI_SUCCESS && h != NULL);
    t = (const UINT8 *)h;
    assert(count(t, h->Length, "ACPI0007", 8) == 16);
    assert(!find(t, h->Length, "_CPC", 4) && !find(t, h->Length, "_PSD", 4));
    r = record(1);                                              /* CPPC_VALID record */
    assert(CpusSsdtBuild(&r, &h1) == EFI_SUCCESS && h1 != NULL);
#if defined(OPENBOOT_ACPI_CPPC)
    assert(find((const UINT8 *)h1, h1->Length, "_CPC", 4) != NULL);
    assert(h1->Length > h->Length);
#else
    /* flag off: byte-identical to the plain table */
    assert(h1->Length == h->Length && !memcmp(h, h1, h->Length));
    assert(!find((const UINT8 *)h1, h1->Length, "_CPC", 4) && !find((const UINT8 *)h1, h1->Length, "_PSD", 4));
#endif
    free(h);
    free(h1);
}

int main(void)
{
#if defined(OPENBOOT_ACPI_CPPC)
    cpc_23_entries_in_order();
    cpc_register_addresses();
    cpc_integers_per_cluster();
    psd_domains();
    cpc_counts_and_no_osc();
    cpc_bad_record_builds_plain();
    cpc_for_18_devices();
    cpc_offsets_match_model();
#endif
    cpc_absent_without_flag();
    puts("OpenBoot CPPC SSDT tests OK");
    return 0;
}
