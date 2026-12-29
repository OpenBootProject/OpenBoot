// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Host test for the AGX SSDT (SsdtAgx.c, , design 8.1 as amended by design 14 item 5), built with the real AmlLib on libc
// through amllib_host_shim.c exactly as test_ssdt.c is. Every built table is parsed back with AmlLib (AmlParseDefinitionBlock, then
// AmlFindNode by path), and the serialized bytes are checked: the header, the GPU0 and DSP0 devices and their names, the GPU0 _CRS
// descriptors, and the _STA and _DSM methods, which a tiny AML evaluator runs.

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <PiDxe.h>
#include <IndustryStandard/Acpi65.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/AmlLib/AmlLib.h>
#include <Protocol/AcpiTable.h>
#include "AcpiTable.h"

/* the record as agx_ext_fill writes it for the macOS fixture (test_agx_ext.c, design 8.4 values) plus a VA in entry 8 */
static OPENBOOT_AGX_EXTENSION rec(void)
{
    OPENBOOT_AGX_EXTENSION e;

    memset(&e, 0, sizeof e);
    e.Header.Type = OPENBOOT_EXT_AGX;
    e.Header.Size = sizeof e;
    e.Version = OPENBOOT_AGX_VERSION;
    e.Flags = OPENBOOT_AGX_FLAG_REGIONS_FROM_ADT;
    e.GpuBase = 0x2300000000ULL;
    e.GpuSize = 0x3fdc000ULL;
    e.IntidOutbox = 140;
    e.IntidMcw = 141;
    e.IntidSapt = 142;
    e.Region[0][0] = 0x10bfff20000ULL; e.Region[0][1] = 0x4000;   /* gfx-handoff */
    e.Region[1][0] = 0x10bfff28000ULL; e.Region[1][1] = 0x80000;  /* gfx-shared */
    e.Region[2][0] = 0x10bfff24000ULL; e.Region[2][1] = 0x4000;   /* gfx-shared-l2 */
    e.Region[3][0] = 0x10bfffa8000ULL; e.Region[3][1] = 0x4000;   /* gpu-region */
    e.Region[4][0] = 0x100024f4000ULL; e.Region[4][1] = 0xc0000;  /* gfx-data */
    e.Region[7][0] = 0x100025bc000ULL; e.Region[7][1] = 0xb4000;  /* gfx1-data */
    e.Region[8][0] = 0xfffffc0000000000ULL; e.Region[8][1] = 0x2000000000ULL; /* rtkit-private-vm, a VA */
    return e;
}

/* the GUID memory image of b954166a-9211-4cdc-9067-cbfb6ba80248 (design 14 item 5; == agx_dsm_uuid in openboot-windows-drivers/drivers/gpu/agxkmd/core/agx_dsm.c:14) */
static const UINT8 uuid_agx[16] = {0x6a, 0x16, 0x54, 0xb9, 0x11, 0x92, 0xdc, 0x4c, 0x90, 0x67, 0xcb, 0xfb, 0x6b, 0xa8, 0x02, 0x48};

static const UINT8 *find(const UINT8 *t, UINTN length, const void *needle, UINTN size)
{
    UINTN index;

    for (index = 0; index + size <= length; index++) {
        if (!memcmp(t + index, needle, size))
            return t + index;
    }
    return NULL;
}
#define HAS_IN(t, length, ...) ({ static const UINT8 b_[] = {__VA_ARGS__}; find((t), (length), b_, sizeof(b_)); })

static unsigned count(const UINT8 *t, UINTN length, const void *needle, UINTN size)
{
    unsigned n = 0;
    const UINT8 *p = t;

    while ((p = find(p, length - (UINTN)(p - t), needle, size)) != NULL) {
        n++;
        p++;
    }
    return n;
}

static UINT64 u64_at(const UINT8 *p)
{
    UINT64 v = 0;

    for (int k = 7; k >= 0; k--)
        v = (v << 8) | p[k];
    return v;
}

static UINTN pkglen(const UINT8 *p, UINT32 *len)
{
    UINTN follow = p[0] >> 6;
    UINT32 v;
    UINTN k;

    if (follow == 0) {
        *len = p[0] & 0x3F;
        return 1;
    }
    v = p[0] & 0x0F;
    for (k = 1; k <= follow; k++)
        v |= (UINT32)p[k] << (8 * k - 4);
    *len = v;
    return follow + 1;
}

/* [start, end) of the named object `op` (0x10 Scope: name follows the PkgLength; 0x5B 0x82 Device) */
struct span {
    const UINT8 *start, *body, *end;
};

static int object(const UINT8 *t, UINTN length, int device, const char *name, struct span *s)
{
    UINTN index;

    for (index = 0; index + 8 < length; index++) {
        const UINT8 *p = t + index;
        UINT32 len;
        UINTN hdr, op = device ? 2 : 1;

        if (device ? (p[0] != 0x5B || p[1] != 0x82) : p[0] != 0x10)
            continue;
        hdr = pkglen(p + op, &len);
        if (memcmp(p + op + hdr, name, strlen(name)))
            continue;
        s->start = p;
        s->body = p + op + hdr + strlen(name);
        s->end = p + op + len;
        assert(s->end <= t + length);
        return 1;
    }
    return 0;
}

/* A decoder/evaluator for the AML subset the methods use: If, Return, LEqual, Arg0-Arg6, Zero, One, ByteConst, WordConst, Buffer. */
struct val {
    int is_buf;
    UINT64 i;
    UINT8 b[256];
    UINTN n;
};

struct frame {
    struct val arg[7];
    int returned;
    struct val ret;
};

static const UINT8 *term(const UINT8 *p, struct frame *f, struct val *out)
{
    UINT32 len;
    UINTN hdr;

    memset(out, 0, sizeof *out);
    if (p[0] >= 0x68 && p[0] <= 0x6E) {
        *out = f->arg[p[0] - 0x68];
        return p + 1;
    }
    switch (p[0]) {
    case 0x00: out->i = 0; return p + 1;
    case 0x01: out->i = 1; return p + 1;
    case 0x0A: out->i = p[1]; return p + 2;
    case 0x0B: out->i = (UINT64)p[1] | ((UINT64)p[2] << 8); return p + 3;
    case 0x93: {
        struct val a, b;
        p = term(p + 1, f, &a);
        p = term(p, f, &b);
        assert(a.is_buf == b.is_buf);
        out->i = a.is_buf ? (a.n == b.n && !memcmp(a.b, b.b, a.n)) : (a.i == b.i);
        return p;
    }
    case 0x11: {
        struct val size;
        const UINT8 *q, *end;

        hdr = pkglen(p + 1, &len);
        end = p + 1 + len;
        q = term(p + 1 + hdr, f, &size);
        assert(!size.is_buf && end - q == (long)size.i && size.i <= sizeof out->b);
        out->is_buf = 1;
        out->n = size.i;
        memcpy(out->b, q, size.i);
        return end;
    }
    }
    fprintf(stderr, "undecoded AML op 0x%02x\n", p[0]);
    abort();
}

static void block(const UINT8 *p, const UINT8 *end, struct frame *f)
{
    UINT32 len;
    UINTN hdr;
    struct val pred;
    const UINT8 *q;

    while (p < end && !f->returned) {
        if (p[0] == 0xA0) { /* If */
            hdr = pkglen(p + 1, &len);
            q = term(p + 1 + hdr, f, &pred);
            if (pred.i)
                block(q, p + 1 + len, f);
            p += 1 + len;
        } else if (p[0] == 0xA4) { /* Return */
            p = term(p + 1, f, &f->ret);
            f->returned = 1;
        } else {
            fprintf(stderr, "undecoded AML statement 0x%02x\n", p[0]);
            abort();
        }
    }
    assert(f->returned || p == end);
}

/* Method (name, nargs, NotSerialized) body inside [t, t + length), or NULL */
static const UINT8 *method_body(const UINT8 *t, UINTN length, const char *name, UINT8 nargs, const UINT8 **end)
{
    UINTN index;

    for (index = 0; index + 8 < length; index++) {
        UINT32 len;
        UINTN hdr;

        if (t[index] != 0x14)
            continue;
        hdr = pkglen(t + index + 1, &len);
        if (memcmp(t + index + 1 + hdr, name, 4) || t[index + 1 + hdr + 4] != nargs)
            continue;
        *end = t + index + 1 + len;
        assert(*end <= t + length);
        return t + index + 1 + hdr + 5;
    }
    return NULL;
}

static struct val call_dsm(const UINT8 *body, const UINT8 *end, const UINT8 *uuid, UINT64 rev, UINT64 fn)
{
    struct frame f;

    memset(&f, 0, sizeof f);
    f.arg[0].is_buf = 1;
    f.arg[0].n = 16;
    memcpy(f.arg[0].b, uuid, 16);
    f.arg[1].i = rev;
    f.arg[2].i = fn;
    f.arg[3].i = 0;
    block(body, end, &f);
    assert(f.returned);
    return f.ret;
}

static UINT64 sta(const UINT8 *t, UINTN length)
{
    const UINT8 *body, *end;
    struct frame f;

    body = method_body(t, length, "_STA", 0, &end);
    assert(body != NULL);
    memset(&f, 0, sizeof f);
    block(body, end, &f);
    assert(f.returned && !f.ret.is_buf);
    return f.ret.i;
}

/* the whole table parses back with AmlLib, and the nodes are where the ASL puts them; DSP0 has no _CRS and no _DSM */
static void aml_round_trip(const EFI_ACPI_DESCRIPTION_HEADER *h)
{
    static const char *const present[] = {
        "\\_SB_.GPU0._HID", "\\_SB_.GPU0._UID", "\\_SB_.GPU0._CCA", "\\_SB_.GPU0._STA", "\\_SB_.GPU0._CRS", "\\_SB_.GPU0._DSM",
        "\\_SB_.DSP0._HID", "\\_SB_.DSP0._UID", "\\_SB_.DSP0._STA",
    };
    static const char *const absent[] = {
        "\\_SB_.GPU0._CID", "\\_SB_.DSP0._CRS", "\\_SB_.DSP0._DSM", "\\_SB_.DSP0._CCA", "\\_SB_.DSP0._CID",
    };
    AML_ROOT_NODE_HANDLE root = NULL;
    AML_NODE_HANDLE node;

    assert(AmlParseDefinitionBlock(h, &root) == EFI_SUCCESS && root != NULL);
    for (unsigned k = 0; k < sizeof present / sizeof present[0]; k++) {
        node = NULL;
        if (AmlFindNode(root, present[k], &node) != EFI_SUCCESS || node == NULL) {
            fprintf(stderr, "AmlLib does not find %s\n", present[k]);
            abort();
        }
    }
    for (unsigned k = 0; k < sizeof absent / sizeof absent[0]; k++) {
        node = NULL;
        if (AmlFindNode(root, absent[k], &node) == EFI_SUCCESS && node != NULL) {
            fprintf(stderr, "AmlLib finds %s\n", absent[k]);
            abort();
        }
    }
    assert(AmlDeleteTree(root) == EFI_SUCCESS);
}

static EFI_ACPI_DESCRIPTION_HEADER *build(const OPENBOOT_AGX_EXTENSION *e)
{
    EFI_ACPI_DESCRIPTION_HEADER *h = NULL;
    const UINT8 *t;
    UINT8 sum = 0;

    assert(SsdtAgxBuild(e, &h) == EFI_SUCCESS && h != NULL);
    t = (const UINT8 *)h;
    for (UINTN i = 0; i < h->Length; i++)
        sum = (UINT8)(sum + t[i]);
    assert(sum == 0);
    assert(!memcmp(&h->Signature, "SSDT", 4));
    assert(h->Revision == 2);
    assert(!memcmp(h->OemId, "OPENBT", 6));
    assert(!memcmp(&h->OemTableId, "AGX     ", 8));
    assert(h->OemRevision == 1);
    aml_round_trip(h);
    return h;
}

/* both devices sit in \_SB */
static void devices(const UINT8 *t, UINTN length, struct span *gpu, struct span *dsp)
{
    struct span sb;

    assert(object(t, length, 0, "\\_SB_", &sb));
    assert(object(t, length, 1, "GPU0", gpu));
    assert(object(t, length, 1, "DSP0", dsp));
    assert(gpu->start >= sb.body && gpu->end <= sb.end);
    assert(dsp->start >= sb.body && dsp->end <= sb.end);
    assert(gpu->end <= dsp->start || dsp->end <= gpu->start);
}

static void ssdt_agx_absent_without_record(void)
{
    EFI_ACPI_DESCRIPTION_HEADER *h = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)0x1;
    OPENBOOT_AGX_EXTENSION e = rec();

    assert(SsdtAgxBuild(NULL, &h) == EFI_NOT_FOUND);
    assert(h == NULL);
    assert(SsdtAgxBuild(&e, NULL) == EFI_INVALID_PARAMETER);
}

/* a record that is not what T20's builder writes gives no table: the consumer's content rules (T20 report Ruling) */
static void ssdt_agx_refuses_a_malformed_record(void)
{
    static const struct { const char *what; int field; UINT64 value; } bad[] = {
        {"type", 0, 13},
        {"size", 1, 192},
        {"version", 2, 2},
        {"gpu size 0", 3, 0},
        {"window wraps", 4, 0xffffffffffff0000ULL},
        {"outbox is not an SPI", 5, 31},
        {"mcw beyond the SPI range", 6, 1020},
        {"sapt equals outbox", 7, 140},
        {"mcw equals outbox", 6, 140},
        {"sapt equals mcw", 7, 141},
    };

    for (unsigned k = 0; k < sizeof bad / sizeof bad[0]; k++) {
        OPENBOOT_AGX_EXTENSION e = rec();
        EFI_ACPI_DESCRIPTION_HEADER *h = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)0x1;

        switch (bad[k].field) {
        case 0: e.Header.Type = (UINT32)bad[k].value; break;
        case 1: e.Header.Size = (UINT32)bad[k].value; break;
        case 2: e.Version = (UINT32)bad[k].value; break;
        case 3: e.GpuSize = bad[k].value; break;
        case 4: e.GpuBase = bad[k].value; break;
        case 5: e.IntidOutbox = (UINT32)bad[k].value; break;
        case 6: e.IntidMcw = (UINT32)bad[k].value; break;
        case 7: e.IntidSapt = (UINT32)bad[k].value; break;
        }
        if (SsdtAgxBuild(&e, &h) != EFI_INVALID_PARAMETER || h != NULL) {
            fprintf(stderr, "malformed record accepted: %s\n", bad[k].what);
            abort();
        }
    }
}

static void gpu0_hid_uid_cca_sta_and_no_cid(void)
{
    OPENBOOT_AGX_EXTENSION e = rec();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&e);
    const UINT8 *t = (const UINT8 *)h;
    struct span gpu, dsp;
    UINTN n;

    devices(t, h->Length, &gpu, &dsp);
    n = (UINTN)(gpu.end - gpu.start);
    /* _HID EISAID ("OBG0001") as the integer 0x0100473C (Ruling D-2), _UID 0, _CCA 0 (Ruling D-3) */
    assert(HAS_IN(gpu.start, n, 0x08, '_', 'H', 'I', 'D', 0x0C, 0x3C, 0x47, 0x00, 0x01));
    assert(HAS_IN(gpu.start, n, 0x08, '_', 'U', 'I', 'D', 0x00));
    assert(HAS_IN(gpu.start, n, 0x08, '_', 'C', 'C', 'A', 0x00));
    assert(sta(gpu.start, n) == 0x0F);
    assert(!find(t, h->Length, "_CID", 4));
    free(h);
}

static void gpu0_crs_is_one_qword_window_and_three_level_interrupts_140_141_142(void)
{
    OPENBOOT_AGX_EXTENSION e = rec();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&e);
    const UINT8 *t = (const UINT8 *)h;
    struct span gpu, dsp;
    const UINT8 *q, *irq;
    UINTN n;

    devices(t, h->Length, &gpu, &dsp);
    n = (UINTN)(gpu.end - gpu.start);
    assert(find(gpu.start, n, "_CRS", 4));
    /* one QWordMemory: consumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite, [GpuBase, GpuBase + GpuSize - 1] */
    assert(count(t, h->Length, (const UINT8[]){0x8A, 0x2B, 0x00}, 3) == 1);
    q = HAS_IN(gpu.start, n, 0x8A, 0x2B, 0x00, 0x00);
    assert(q != NULL && q + 46 <= gpu.end);
    assert((q[4] & 0x0E) == 0x0C); /* MinFixed, MaxFixed, PosDecode */
    assert(q[5] == 0x01);          /* ReadWrite, NonCacheable */
    assert(u64_at(q + 6) == 0);    /* granularity */
    assert(u64_at(q + 14) == 0x2300000000ULL);
    assert(u64_at(q + 22) == 0x2303FDBFFFULL);
    assert(u64_at(q + 30) == 0);   /* translation */
    assert(u64_at(q + 38) == 0x3fdc000ULL);
    /* three Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) descriptors, flags 0x01, one INTID each, in record order */
    irq = q + 46;
    assert(!memcmp(irq, (const UINT8[]){0x89, 0x06, 0x00, 0x01, 0x01, 140, 0x00, 0x00, 0x00}, 9));
    assert(!memcmp(irq + 9, (const UINT8[]){0x89, 0x06, 0x00, 0x01, 0x01, 141, 0x00, 0x00, 0x00}, 9));
    assert(!memcmp(irq + 18, (const UINT8[]){0x89, 0x06, 0x00, 0x01, 0x01, 142, 0x00, 0x00, 0x00}, 9));
    assert(irq[27] == 0x79); /* the end tag follows the third interrupt: no 450 row (143), Ruling D-8 */
    assert(count(t, h->Length, (const UINT8[]){0x89, 0x06, 0x00}, 3) == 3);
    free(h);

    /* the window and the INTIDs are the record's */
    e.GpuBase = 0x2400000000ULL;
    e.GpuSize = 0x10000;
    e.IntidOutbox = 0x123;
    e.IntidMcw = 200;
    e.IntidSapt = 1019;
    h = build(&e);
    t = (const UINT8 *)h;
    q = HAS_IN(t, h->Length, 0x8A, 0x2B, 0x00, 0x00);
    assert(q != NULL && u64_at(q + 14) == 0x2400000000ULL && u64_at(q + 22) == 0x240000FFFFULL && u64_at(q + 38) == 0x10000);
    assert(!memcmp(q + 46, (const UINT8[]){0x89, 0x06, 0x00, 0x01, 0x01, 0x23, 0x01, 0x00, 0x00}, 9));
    assert(!memcmp(q + 55, (const UINT8[]){0x89, 0x06, 0x00, 0x01, 0x01, 200, 0x00, 0x00, 0x00}, 9));
    assert(!memcmp(q + 64, (const UINT8[]){0x89, 0x06, 0x00, 0x01, 0x01, 0xFB, 0x03, 0x00, 0x00}, 9));
    free(h);
}

static void expect_regions(const struct val *r, const OPENBOOT_AGX_EXTENSION *e)
{
    assert(r->is_buf && r->n == 144);
    for (unsigned i = 0; i < OPENBOOT_AGX_REGIONS; i++) {
        assert(u64_at(r->b + 16 * i) == e->Region[i][0]);
        assert(u64_at(r->b + 16 * i + 8) == e->Region[i][1]);
    }
}

static void gpu0_dsm_contains_the_uuid_image_and_the_144_byte_region_buffer(void)
{
    OPENBOOT_AGX_EXTENSION e = rec();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&e);
    const UINT8 *t = (const UINT8 *)h;
    struct span gpu, dsp;
    const UINT8 *body, *end;
    struct val r;
    UINT8 other[16];
    UINTN n;

    devices(t, h->Length, &gpu, &dsp);
    n = (UINTN)(gpu.end - gpu.start);
    body = method_body(gpu.start, n, "_DSM", 4, &end);
    assert(body != NULL);
    /* the UUID is a Buffer (16) with the ToUUID memory image, compared with LEqual against Arg0 */
    assert(HAS_IN(body, (UINTN)(end - body), 0x93, 0x68, 0x11, 0x13, 0x0A, 0x10, 0x6a, 0x16, 0x54, 0xb9, 0x11, 0x92, 0xdc, 0x4c, 0x90,
                  0x67, 0xcb, 0xfb, 0x6b, 0xa8, 0x02, 0x48));
    /* function 0: functions 0 and 1 supported */
    r = call_dsm(body, end, uuid_agx, 1, 0);
    assert(r.is_buf && r.n == 1 && r.b[0] == 0x03);
    /* function 1: one 144-byte Buffer, 9 x {u64 base, u64 size} little-endian, enum agx_region order */
    r = call_dsm(body, end, uuid_agx, 1, 1);
    expect_regions(&r, &e);
    assert(u64_at(r.b) == 0x10bfff20000ULL && u64_at(r.b + 8) == 0x4000);         /* gfx-handoff first */
    assert(u64_at(r.b + 128) == 0xfffffc0000000000ULL && u64_at(r.b + 136) == 0x2000000000ULL); /* rtkit-private-vm last */
    assert(u64_at(r.b + 80) == 0 && u64_at(r.b + 88) == 0); /* absent gfx-data-shared-ro stays 0/0 */
    /* anything else: Buffer (1) {0} */
    r = call_dsm(body, end, uuid_agx, 1, 2);
    assert(r.is_buf && r.n == 1 && r.b[0] == 0x00);
    memcpy(other, uuid_agx, 16);
    other[0] ^= 1;
    r = call_dsm(body, end, other, 1, 0);
    assert(r.is_buf && r.n == 1 && r.b[0] == 0x00);
    r = call_dsm(body, end, other, 1, 1);
    assert(r.is_buf && r.n == 1 && r.b[0] == 0x00);
    /* the method is GPU0's: DSP0 has no _DSM */
    assert(method_body(dsp.start, (UINTN)(dsp.end - dsp.start), "_DSM", 4, &end) == NULL);
    free(h);

    /* every byte of the buffer comes from the record */
    for (unsigned i = 0; i < OPENBOOT_AGX_REGIONS; i++) {
        e.Region[i][0] = 0x0102030405060708ULL + 0x1111111111111111ULL * i;
        e.Region[i][1] = 0x8070605040302010ULL - 0x0101010101010101ULL * i;
    }
    h = build(&e);
    t = (const UINT8 *)h;
    devices(t, h->Length, &gpu, &dsp);
    body = method_body(gpu.start, (UINTN)(gpu.end - gpu.start), "_DSM", 4, &end);
    assert(body != NULL);
    r = call_dsm(body, end, uuid_agx, 1, 1);
    expect_regions(&r, &e);
    free(h);
}

static void dsp0_hid_uid_sta_and_no_crs(void)
{
    OPENBOOT_AGX_EXTENSION e = rec();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&e);
    const UINT8 *t = (const UINT8 *)h;
    struct span gpu, dsp;
    UINTN n;

    devices(t, h->Length, &gpu, &dsp);
    n = (UINTN)(dsp.end - dsp.start);
    /* _HID EISAID ("OBD0001") as the integer 0x0100443C (Ruling D-2), _UID 0, _STA 0x0F */
    assert(HAS_IN(dsp.start, n, 0x08, '_', 'H', 'I', 'D', 0x0C, 0x3C, 0x44, 0x00, 0x01));
    assert(HAS_IN(dsp.start, n, 0x08, '_', 'U', 'I', 'D', 0x00));
    assert(sta(dsp.start, n) == 0x0F);
    /* no _CRS (G-1), no _CID, no _CCA */
    assert(!find(dsp.start, n, "_CRS", 4));
    assert(!find(dsp.start, n, "_CID", 4));
    assert(!find(dsp.start, n, "_CCA", 4));
    /* the GPU0 HID is not on DSP0 and vice versa */
    assert(!HAS_IN(dsp.start, n, 0x3C, 0x47, 0x00, 0x01));
    assert(!HAS_IN(gpu.start, (UINTN)(gpu.end - gpu.start), 0x3C, 0x44, 0x00, 0x01));
    free(h);
}

/* ---- task H: the type 29 record (AGX_GUEST images) ---- */

static OPENBOOT_AGX_GUEST_EXTENSION grec(int ro, int fw1)
{
    OPENBOOT_AGX_GUEST_EXTENSION g;

    memset(&g, 0, sizeof g);
    g.Header.Type = OPENBOOT_EXT_AGX_GUEST;
    g.Header.Size = sizeof g;
    g.Version = OPENBOOT_AGX_GUEST_VERSION;
    if (ro) {
        g.Flags |= OPENBOOT_AGX_GUEST_F_GFX1_RO;
        g.Gfx1SharedRoBase = 0x10002670000ULL; /* the M5 Pro ADT's gfx1-data-shared-ro */
        g.Gfx1SharedRoSize = 0x8000;
    }
    if (fw1) {
        g.Flags |= OPENBOOT_AGX_GUEST_F_FW1_IRQ;
        g.Fw1IntidCount = 4;
        for (unsigned i = 0; i < 4; i++)
            g.Fw1Intid[i] = 144 + i;
    }
    return g;
}

static EFI_ACPI_DESCRIPTION_HEADER *build_ex(const OPENBOOT_AGX_EXTENSION *e, const OPENBOOT_AGX_GUEST_EXTENSION *g)
{
    EFI_ACPI_DESCRIPTION_HEADER *h = NULL;
    const UINT8 *t;
    UINT8 sum = 0;

    assert(SsdtAgxBuildEx(e, g, &h) == EFI_SUCCESS && h != NULL);
    t = (const UINT8 *)h;
    for (UINTN i = 0; i < h->Length; i++)
        sum = (UINT8)(sum + t[i]);
    assert(sum == 0);
    aml_round_trip(h);
    return h;
}

static void guest_record_absent_or_empty_builds_todays_node_byte_for_byte(void)
{
    OPENBOOT_AGX_EXTENSION e = rec();
    OPENBOOT_AGX_GUEST_EXTENSION g = grec(0, 0);
    EFI_ACPI_DESCRIPTION_HEADER *a = build(&e), *b = build_ex(&e, NULL), *c = build_ex(&e, &g);

    assert(a->Length == b->Length && !memcmp(a, b, a->Length));
    assert(a->Length == c->Length && !memcmp(a, c, a->Length));
    free(a);
    free(b);
    free(c);
}

static void guest_gfx1_ro_adds_dsm_function_2_and_function_1_does_not_move(void)
{
    OPENBOOT_AGX_EXTENSION e = rec();
    OPENBOOT_AGX_GUEST_EXTENSION g = grec(1, 0);
    EFI_ACPI_DESCRIPTION_HEADER *plain = build(&e), *h = build_ex(&e, &g);
    const UINT8 *t = (const UINT8 *)h;
    struct span gpu, dsp;
    const UINT8 *body, *end;
    struct val r, r1;
    struct span pg, pd;

    devices(t, h->Length, &gpu, &dsp);
    body = method_body(gpu.start, (UINTN)(gpu.end - gpu.start), "_DSM", 4, &end);
    assert(body != NULL);
    /* function 0: bits 0, 1 (as before) and 2 */
    r = call_dsm(body, end, uuid_agx, 1, 0);
    assert(r.is_buf && r.n == 1 && r.b[0] == 0x07);
    /* function 1: the same 144 bytes as without the record */
    r1 = call_dsm(body, end, uuid_agx, 1, 1);
    expect_regions(&r1, &e);
    /* function 2: one 16-byte buffer, {base, size} */
    r = call_dsm(body, end, uuid_agx, 1, 2);
    assert(r.is_buf && r.n == 16 && u64_at(r.b) == 0x10002670000ULL && u64_at(r.b + 8) == 0x8000);
    /* function 3: nothing; a foreign UUID: nothing */
    r = call_dsm(body, end, uuid_agx, 1, 3);
    assert(r.is_buf && r.n == 1 && r.b[0] == 0);
    /* the window and the three interrupts are exactly those of the node without the record */
    devices((const UINT8 *)plain, plain->Length, &pg, &pd);
    {
        const UINT8 *q0 = HAS_IN(pg.start, (UINTN)(pg.end - pg.start), 0x8A, 0x2B, 0x00, 0x00);
        const UINT8 *q1 = HAS_IN(gpu.start, (UINTN)(gpu.end - gpu.start), 0x8A, 0x2B, 0x00, 0x00);

        assert(q0 && q1 && !memcmp(q0, q1, 46 + 27 + 1));
    }
    assert(count(t, h->Length, (const UINT8[]){0x89, 0x06, 0x00}, 3) == 3);
    free(plain);
    free(h);
    /* an unaligned or empty pair is refused */
    g.Gfx1SharedRoBase += 0x1000;
    assert(SsdtAgxBuildEx(&e, &g, &h) == EFI_INVALID_PARAMETER && h == NULL);
    g = grec(1, 0);
    g.Gfx1SharedRoSize = 0;
    assert(SsdtAgxBuildEx(&e, &g, &h) == EFI_INVALID_PARAMETER);
    g = grec(1, 0);
    g.Gfx1SharedRoBase = 0xFFFFFFFFFFFFC000ULL; /* wraps */
    assert(SsdtAgxBuildEx(&e, &g, &h) == EFI_INVALID_PARAMETER);
}

static void guest_fw1_adds_four_level_interrupts_after_the_three(void)
{
    OPENBOOT_AGX_EXTENSION e = rec();
    OPENBOOT_AGX_GUEST_EXTENSION g = grec(0, 1);
    EFI_ACPI_DESCRIPTION_HEADER *h = build_ex(&e, &g);
    const UINT8 *t = (const UINT8 *)h;
    struct span gpu, dsp;
    const UINT8 *q, *irq;
    const UINT8 *body, *end;
    struct val r;

    devices(t, h->Length, &gpu, &dsp);
    q = HAS_IN(gpu.start, (UINTN)(gpu.end - gpu.start), 0x8A, 0x2B, 0x00, 0x00);
    assert(q != NULL);
    irq = q + 46;
    /* 140, 141, 142 first (the order the proven driver relies on does not move), then 144..147, all Level / ActiveHigh / Exclusive consumers */
    for (unsigned i = 0; i < 7; i++) {
        UINT8 want = (UINT8)(i < 3 ? 140 + i : 144 + (i - 3));

        assert(!memcmp(irq + 9 * i, (const UINT8[]){0x89, 0x06, 0x00, 0x01, 0x01, want, 0x00, 0x00, 0x00}, 9));
    }
    assert(irq[63] == 0x79);
    assert(count(t, h->Length, (const UINT8[]){0x89, 0x06, 0x00}, 3) == 7);
    /* no gfx1 pair: function 0 is still 0x03 and there is no function 2 */
    body = method_body(gpu.start, (UINTN)(gpu.end - gpu.start), "_DSM", 4, &end);
    assert(body != NULL);
    r = call_dsm(body, end, uuid_agx, 1, 0);
    assert(r.is_buf && r.n == 1 && r.b[0] == 0x03);
    r = call_dsm(body, end, uuid_agx, 1, 2);
    assert(r.is_buf && r.n == 1 && r.b[0] == 0x00);
    free(h);

    /* both together */
    g = grec(1, 1);
    h = build_ex(&e, &g);
    t = (const UINT8 *)h;
    devices(t, h->Length, &gpu, &dsp);
    body = method_body(gpu.start, (UINTN)(gpu.end - gpu.start), "_DSM", 4, &end);
    r = call_dsm(body, end, uuid_agx, 1, 0);
    assert(r.is_buf && r.b[0] == 0x07);
    assert(count(t, h->Length, (const UINT8[]){0x89, 0x06, 0x00}, 3) == 7);
    free(h);
}

/* OB_DCP_FLIP (display stage 2B): the flip SPI comes LAST, as one Edge descriptor; nothing before it moves */
static void guest_dcp_flip_adds_one_edge_interrupt_last(void)
{
    OPENBOOT_AGX_EXTENSION e = rec();
    OPENBOOT_AGX_GUEST_EXTENSION g = grec(1, 1);
    EFI_ACPI_DESCRIPTION_HEADER *base, *h;
    const UINT8 *t, *q, *irq;
    struct span gpu, dsp;
    EFI_ACPI_DESCRIPTION_HEADER *r = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)0x1;

    base = build_ex(&e, &g);
    g.Flags |= OPENBOOT_AGX_GUEST_F_DCP_FLIP;
    g.FlipIntid = 148;
    h = build_ex(&e, &g);
    t = (const UINT8 *)h;
    devices(t, h->Length, &gpu, &dsp);
    q = HAS_IN(gpu.start, (UINTN)(gpu.end - gpu.start), 0x8A, 0x2B, 0x00, 0x00);
    assert(q != NULL);
    irq = q + 46;
    for (unsigned i = 0; i < 7; i++) {
        UINT8 want = (UINT8)(i < 3 ? 140 + i : 144 + (i - 3));

        assert(!memcmp(irq + 9 * i, (const UINT8[]){0x89, 0x06, 0x00, 0x01, 0x01, want, 0x00, 0x00, 0x00}, 9));
    }
    /* consumer + edge (flags 0x03), active high, exclusive, one INTID 148 */
    assert(!memcmp(irq + 63, (const UINT8[]){0x89, 0x06, 0x00, 0x03, 0x01, 148, 0x00, 0x00, 0x00}, 9));
    assert(irq[72] == 0x79);
    assert(count(t, h->Length, (const UINT8[]){0x89, 0x06, 0x00}, 3) == 8);
    assert(h->Length == base->Length + 9);
    free(base);
    free(h);
    /* the flag alone (no FW1 lines): 148 right after the three */
    g = grec(0, 0);
    g.Flags = OPENBOOT_AGX_GUEST_F_DCP_FLIP;
    g.FlipIntid = 148;
    h = build_ex(&e, &g);
    t = (const UINT8 *)h;
    devices(t, h->Length, &gpu, &dsp);
    q = HAS_IN(gpu.start, (UINTN)(gpu.end - gpu.start), 0x8A, 0x2B, 0x00, 0x00);
    assert(q && !memcmp(q + 46 + 27, (const UINT8[]){0x89, 0x06, 0x00, 0x03, 0x01, 148, 0x00, 0x00, 0x00}, 9));
    free(h);
    /* refusals: not an SPI, equal to another line, a FlipIntid without the flag */
    g.FlipIntid = 31;
    assert(SsdtAgxBuildEx(&e, &g, &r) == EFI_INVALID_PARAMETER && r == NULL);
    g.FlipIntid = 141;
    assert(SsdtAgxBuildEx(&e, &g, &r) == EFI_INVALID_PARAMETER);
    g = grec(0, 1);
    g.Flags |= OPENBOOT_AGX_GUEST_F_DCP_FLIP;
    g.FlipIntid = 146;
    assert(SsdtAgxBuildEx(&e, &g, &r) == EFI_INVALID_PARAMETER);
    g = grec(0, 1);
    g.FlipIntid = 148;
    assert(SsdtAgxBuildEx(&e, &g, &r) == EFI_INVALID_PARAMETER);
}

static void guest_record_refusals(void)
{
    OPENBOOT_AGX_EXTENSION e = rec();
    OPENBOOT_AGX_GUEST_EXTENSION g;
    EFI_ACPI_DESCRIPTION_HEADER *h = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)0x1;

    g = grec(0, 1);
    g.Header.Type = OPENBOOT_EXT_AGX;
    assert(SsdtAgxBuildEx(&e, &g, &h) == EFI_INVALID_PARAMETER && h == NULL);
    g = grec(0, 1);
    g.Header.Size = 60;
    assert(SsdtAgxBuildEx(&e, &g, &h) == EFI_INVALID_PARAMETER);
    g = grec(0, 1);
    g.Version = 2;
    assert(SsdtAgxBuildEx(&e, &g, &h) == EFI_INVALID_PARAMETER);
    g = grec(0, 1);
    g.Flags |= BIT7; /* an unknown flag */
    assert(SsdtAgxBuildEx(&e, &g, &h) == EFI_INVALID_PARAMETER);
    g = grec(0, 1);
    g.Fw1IntidCount = 3; /* the count must match the flag */
    assert(SsdtAgxBuildEx(&e, &g, &h) == EFI_INVALID_PARAMETER);
    g = grec(0, 0);
    g.Fw1IntidCount = 4; /* ... and without the flag it is 0 */
    assert(SsdtAgxBuildEx(&e, &g, &h) == EFI_INVALID_PARAMETER);
    g = grec(0, 1);
    g.Fw1Intid[2] = 141; /* equal to the type-18 record's MCW */
    assert(SsdtAgxBuildEx(&e, &g, &h) == EFI_INVALID_PARAMETER);
    g = grec(0, 1);
    g.Fw1Intid[3] = 144; /* equal to another extra INTID */
    assert(SsdtAgxBuildEx(&e, &g, &h) == EFI_INVALID_PARAMETER);
    g = grec(0, 1);
    g.Fw1Intid[0] = 31; /* not an SPI */
    assert(SsdtAgxBuildEx(&e, &g, &h) == EFI_INVALID_PARAMETER);
    g = grec(0, 1);
    g.Fw1Intid[1] = 1020;
    assert(SsdtAgxBuildEx(&e, &g, &h) == EFI_INVALID_PARAMETER);
    g = grec(0, 0);
    g.Gfx1SharedRoBase = 0x4000; /* a pair without the flag */
    assert(SsdtAgxBuildEx(&e, &g, &h) == EFI_INVALID_PARAMETER);
    g = grec(0, 0);
    assert(SsdtAgxBuildEx(&e, &g, NULL) == EFI_INVALID_PARAMETER);
    assert(SsdtAgxBuildEx(NULL, &g, &h) == EFI_NOT_FOUND);
}

static OPENBOOT_SMCTELEM_EXTENSION trec(void)
{
    OPENBOOT_SMCTELEM_EXTENSION t;

    memset(&t, 0, sizeof t);
    t.Header.Type = OPENBOOT_EXT_SMCTELEM;
    t.Header.Size = sizeof t;
    t.Version = OPENBOOT_SMCTELEM_VERSION;
    t.PageVersion = 1;
    t.Base = 0x1F001300000ULL;
    t.Size = 0x1000;
    return t;
}

static void telem_adds_dsm_function_3_and_functions_1_and_2_do_not_move(void)
{
    OPENBOOT_AGX_EXTENSION e = rec();
    OPENBOOT_AGX_GUEST_EXTENSION g = grec(1, 0);
    OPENBOOT_SMCTELEM_EXTENSION t = trec();
    EFI_ACPI_DESCRIPTION_HEADER *plain = build(&e), *h = NULL, *h2 = NULL;
    struct span gpu, dsp;
    const UINT8 *body, *end;
    struct val r;

    /* Telem NULL builds exactly today's table */
    assert(SsdtAgxBuildEx3(&e, NULL, NULL, &h) == EFI_SUCCESS && h->Length == plain->Length && !memcmp((const UINT8 *)h + 36, (const UINT8 *)plain + 36, h->Length - 36));
    free(h);
    assert(SsdtAgxBuildEx3(&e, NULL, &t, &h) == EFI_SUCCESS && h != NULL);
    devices((const UINT8 *)h, h->Length, &gpu, &dsp);
    body = method_body(gpu.start, (UINTN)(gpu.end - gpu.start), "_DSM", 4, &end);
    assert(body != NULL);
    r = call_dsm(body, end, uuid_agx, 1, 0);
    assert(r.is_buf && r.n == 1 && r.b[0] == 0x0B); /* functions 0, 1 and 3 */
    r = call_dsm(body, end, uuid_agx, 1, 1);
    expect_regions(&r, &e);
    r = call_dsm(body, end, uuid_agx, 1, 3);
    assert(r.is_buf && r.n == 16 && u64_at(r.b) == 0x1F001300000ULL && u64_at(r.b + 8) == 0x1000);
    r = call_dsm(body, end, uuid_agx, 1, 2);
    assert(r.is_buf && r.n == 1 && r.b[0] == 0); /* no gfx1-ro pair in this build */
    /* with the type 29 record too: mask 0x0F, function 2 and 3 both served, function 1 unchanged */
    assert(SsdtAgxBuildEx3(&e, &g, &t, &h2) == EFI_SUCCESS && h2 != NULL);
    devices((const UINT8 *)h2, h2->Length, &gpu, &dsp);
    body = method_body(gpu.start, (UINTN)(gpu.end - gpu.start), "_DSM", 4, &end);
    assert(body != NULL);
    r = call_dsm(body, end, uuid_agx, 1, 0);
    assert(r.is_buf && r.n == 1 && r.b[0] == 0x0F);
    r = call_dsm(body, end, uuid_agx, 1, 2);
    assert(r.is_buf && r.n == 16 && u64_at(r.b) == 0x10002670000ULL);
    r = call_dsm(body, end, uuid_agx, 1, 3);
    assert(r.is_buf && r.n == 16 && u64_at(r.b) == 0x1F001300000ULL);
    free(h2);
    free(h);
    free(plain);
}

static void telem_record_refusals(void)
{
    OPENBOOT_AGX_EXTENSION e = rec();
    OPENBOOT_SMCTELEM_EXTENSION t = trec();
    EFI_ACPI_DESCRIPTION_HEADER *h = (EFI_ACPI_DESCRIPTION_HEADER *)1;

    t.Version = 2;
    assert(SsdtAgxBuildEx3(&e, NULL, &t, &h) == EFI_INVALID_PARAMETER && h == NULL);
    t = trec(); t.PageVersion = 0;
    assert(SsdtAgxBuildEx3(&e, NULL, &t, &h) == EFI_INVALID_PARAMETER);
    t = trec(); t.Size = 0x4000;
    assert(SsdtAgxBuildEx3(&e, NULL, &t, &h) == EFI_INVALID_PARAMETER);
    t = trec(); t.Base += 0x10;
    assert(SsdtAgxBuildEx3(&e, NULL, &t, &h) == EFI_INVALID_PARAMETER);
    t = trec(); t.Base = 0;
    assert(SsdtAgxBuildEx3(&e, NULL, &t, &h) == EFI_INVALID_PARAMETER);
    t = trec(); t.Header.Size = 8;
    assert(SsdtAgxBuildEx3(&e, NULL, &t, &h) == EFI_INVALID_PARAMETER);
    t = trec();
    assert(SsdtAgxBuildEx3(NULL, NULL, &t, &h) == EFI_NOT_FOUND);
}

int main(void)
{
    ssdt_agx_absent_without_record();
    ssdt_agx_refuses_a_malformed_record();
    gpu0_hid_uid_cca_sta_and_no_cid();
    gpu0_crs_is_one_qword_window_and_three_level_interrupts_140_141_142();
    gpu0_dsm_contains_the_uuid_image_and_the_144_byte_region_buffer();
    dsp0_hid_uid_sta_and_no_crs();
    guest_record_absent_or_empty_builds_todays_node_byte_for_byte();
    guest_gfx1_ro_adds_dsm_function_2_and_function_1_does_not_move();
    guest_fw1_adds_four_level_interrupts_after_the_three();
    guest_dcp_flip_adds_one_edge_interrupt_last();
    guest_record_refusals();
    telem_adds_dsm_function_3_and_functions_1_and_2_do_not_move();
    telem_record_refusals();
    puts("test_ssdt_agx: ALL PASS");
    return 0;
}
