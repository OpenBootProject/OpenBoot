// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Host test for the vxhci SSDT (Ssdt.c, built with the real AmlLib on libc through amllib_host_shim.c).
// Checks the serialized bytes: header, names, and the _CRS descriptors a Windows ACPI parser reads.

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

static const OPENBOOT_VXHCI_EXTENSION vx = {
    .Header = {OPENBOOT_EXT_VXHCI, sizeof(OPENBOOT_VXHCI_EXTENSION), 0},
    .Version = OPENBOOT_VXHCI_VERSION, .Intid = 96, .Base = 0x1F001000000ULL, .Size = 0x10000,
};

static const OPENBOOT_VANS_EXTENSION vans = {
    .Header = {OPENBOOT_EXT_VANS, sizeof(OPENBOOT_VANS_EXTENSION), 0},
    .Base = 0x1F001100000ULL, .Size = OPENBOOT_VANS_SIZE, .Intid = 97, .Cca = 1,
};
static const OPENBOOT_NVME_EXTENSION nvme_native = {
    .Header = {OPENBOOT_EXT_NVME, sizeof(OPENBOOT_NVME_EXTENSION), 0},
    .NvmeBase = 0x45dcc0000ULL, .NvmeSize = 0x20000, .SartBase = 0x41dc50000ULL, .SartSize = 0x1000,
    .AscBase = 0x419600000ULL, .AscSize = 0x8000, .SartVersion = 4, .SartEntries = 8, .QueueEntries = 16,
    .Flags = OPENBOOT_NVME_F_NATIVE | OPENBOOT_NVME_F_CCA | (97U << OPENBOOT_NVME_F_INTID_SHIFT),
};
#define XHC0_TABLE_FNV 0xE2C9DD0C380A5F31ULL

static const UINT8 *find(const UINT8 *table, UINTN length, const void *needle, UINTN size)
{
    UINTN index;
    for (index = 0; index + size <= length; index++) {
        if (!memcmp(table + index, needle, size))
            return table + index;
    }
    return NULL;
}
#define HAS(...) ({ static const UINT8 b_[] = {__VA_ARGS__}; find(t, length, b_, sizeof(b_)); })

static UINT64 u64_at(const UINT8 *p)
{
    UINT64 v;
    memcpy(&v, p, 8);
    return v;
}


/* A decoder/evaluator for the AML subset the XHC0 methods use: If, Return, LEqual, Arg0-Arg6, Zero, One, ByteConst, Buffer. */
struct val {
    int is_buf;
    UINT64 i;
    UINT8 b[32];
    UINTN n;
};

struct frame {
    struct val arg[7];
    int returned;
    struct val ret;
};

static UINTN pkglen(const UINT8 *p, UINT32 *len)
{
    UINTN follow = p[0] >> 6;
    UINT32 v = follow ? (p[0] & 0x0F) : (p[0] & 0x3F);
    UINTN k;

    for (k = 1; k <= follow; k++)
        v |= (UINT32)p[k] << (4 * k + 4 * (k - 1));
    if (follow == 0)
        v = p[0] & 0x3F;
    *len = v;
    return follow + 1;
}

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
}

/* Method (name, nargs, NotSerialized) body, or NULL */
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
        return t + index + 1 + hdr + 5;
    }
    return NULL;
}

static const UINT8 uuid_usb[16] = {0x85, 0xE3, 0x2E, 0xCE, 0xE6, 0x00, 0xCB, 0x48, 0x9F, 0x05, 0x2E, 0xDB, 0x92, 0x7C, 0x48, 0x99};

static struct val call_dsm(const UINT8 *body, const UINT8 *end, const UINT8 *uuid, UINT64 rev, UINT64 fn)
{
    struct frame f;

    memset(&f, 0, sizeof f);
    f.arg[0].is_buf = 1;
    f.arg[0].n = 16;
    memcpy(f.arg[0].b, uuid, 16);
    f.arg[1].i = rev;
    f.arg[2].i = fn;
    block(body, end, &f);
    assert(f.returned);
    return f.ret;
}

static void dsm_and_sta(const UINT8 *t, UINTN length)
{
    const UINT8 *body, *end;
    struct frame f;
    struct val r;
    UINT8 other[16];

    /* _STA: Method (_STA, 0) { Return (0x0F) } */
    body = method_body(t, length, "_STA", 0, &end);
    assert(body != NULL);
    memset(&f, 0, sizeof f);
    block(body, end, &f);
    assert(f.returned && !f.ret.is_buf && f.ret.i == 0x0F);

    /* _DSM: Method (_DSM, 4) answers the USB UUID: function 0 -> functions 0 and 6, function 6 -> 1; others nothing */
    body = method_body(t, length, "_DSM", 4, &end);
    assert(body != NULL);
    r = call_dsm(body, end, uuid_usb, 0, 0);
    assert(r.is_buf && r.n == 1 && r.b[0] == 0x41);
    r = call_dsm(body, end, uuid_usb, 0, 6);
    assert(!r.is_buf && r.i == 1);
    r = call_dsm(body, end, uuid_usb, 0, 1);
    assert(r.is_buf && r.n == 1 && r.b[0] == 0x00);
    memcpy(other, uuid_usb, 16);
    other[15] ^= 1;
    r = call_dsm(body, end, other, 0, 0);
    assert(r.is_buf && r.n == 1 && r.b[0] == 0x00);
    r = call_dsm(body, end, other, 0, 6);
    assert(r.is_buf && r.n == 1 && r.b[0] == 0x00);
}

static void ssdt_bytes(void)
{
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t, *q, *end;
    UINTN length, index;
    UINT8 sum = 0;

    assert(VxhciSsdtBuild(&vx, &header) == EFI_SUCCESS && header != NULL);
    t = (const UINT8 *)header;
    length = header->Length;
    for (index = 0; index < length; index++)
        sum = (UINT8)(sum + t[index]);
    assert(sum == 0);
    assert(!memcmp(&header->Signature, "SSDT", 4));
    assert(header->Revision == 2);
    assert(!memcmp(header->OemId, "OPENBT", 6));
    assert(!memcmp(&header->OemTableId, "VXHCI   ", 8));
    assert(header->OemRevision == 1);

    assert(find(t, length, "XHC0", 4));
    /* _HID is the EISAID PNP0D10 itself (the Raspberry Pi 4 form), no vendor id and no _CID */
    assert(HAS(0x08, 0x5F, 0x48, 0x49, 0x44, 0x0C, 0x41, 0xD0, 0x0D, 0x10));
    assert(!find(t, length, "OBTX", 4));
    assert(!find(t, length, "_CID", 4));
    assert(HAS(0x08, 0x5F, 0x55, 0x49, 0x44, 0x00));
    assert(HAS(0x08, 0x5F, 0x43, 0x43, 0x41, 0x01));

    q = HAS(0x8A, 0x2B, 0x00, 0x00);
    assert(q != NULL && q + 0x2E <= t + length);
    assert((q[4] & 0x0E) == 0x0C); // MinFixed, MaxFixed, PosDecode
    assert(q[5] == 0x01);          // ReadWrite, NonCacheable
    assert(u64_at(q + 14) == 0x1F001000000ULL);
    assert(u64_at(q + 22) == 0x1F00100FFFFULL);
    assert(u64_at(q + 38) == 0x10000);

    end = HAS(0x89, 0x06, 0x00, 0x01, 0x01, 0x60, 0x00, 0x00, 0x00);
    assert(end != NULL);
    assert(end[9] == 0x79); // the end tag follows the interrupt
    dsm_and_sta(t, length);
    free(header);
}

/* The Intid and window are the record's: another record gives other bytes. */
static void ssdt_follows_the_record(void)
{
    OPENBOOT_VXHCI_EXTENSION other = vx;
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t, *q;
    UINTN length;

    other.Intid = 0x123;
    other.Base = 0x1F002000000ULL;
    assert(VxhciSsdtBuild(&other, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    length = header->Length;
    assert(HAS(0x89, 0x06, 0x00, 0x01, 0x01, 0x23, 0x01, 0x00, 0x00));
    q = HAS(0x8A, 0x2B, 0x00, 0x00);
    assert(q != NULL && u64_at(q + 14) == 0x1F002000000ULL && u64_at(q + 22) == 0x1F00200FFFFULL);
    free(header);
    assert(VxhciSsdtBuild(NULL, &header) == EFI_INVALID_PARAMETER);
}

/* NVM0: the vANS record becomes \_SB.NVM0 with _HID "OBNV0001", no _CID, the 256 KiB window and level SPI 97. */
static void ssdt_nvm0_present_bytes(void)
{
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t, *q, *end, *body, *body_end;
    UINTN length, index;
    UINT8 sum = 0;
    struct frame f;

    assert(VansSsdtBuild(&vans, &header) == EFI_SUCCESS && header != NULL);
    t = (const UINT8 *)header;
    length = header->Length;
    for (index = 0; index < length; index++)
        sum = (UINT8)(sum + t[index]);
    assert(sum == 0);
    assert(!memcmp(&header->Signature, "SSDT", 4));
    assert(header->Revision == 2);
    assert(!memcmp(header->OemId, "OPENBT", 6));
    assert(!memcmp(&header->OemTableId, "VANS    ", 8));
    assert(header->OemRevision == 1);

    assert(HAS(0x5B, 0x82));              // a Device under the \_SB scope
    assert(HAS('_', 'S', 'B', '_'));
    assert(find(t, length, "NVM0", 4));
    assert(HAS(0x08, '_', 'H', 'I', 'D', 0x0D, 'O', 'B', 'N', 'V', '0', '0', '0', '1', 0x00)); // Name (_HID, "OBNV0001")
    assert(!find(t, length, "_CID", 4));
    assert(!find(t, length, "PNP0", 4) && !HAS(0x0C, 0x41, 0xD0));   // no EISAID, no ACPI-class id to bind a stock driver
    assert(HAS(0x08, '_', 'U', 'I', 'D', 0x00));
    assert(HAS(0x08, '_', 'C', 'C', 'A', 0x01));

    body = method_body(t, length, "_STA", 0, &body_end);
    assert(body != NULL);
    memset(&f, 0, sizeof f);
    block(body, body_end, &f);
    assert(f.returned && !f.ret.is_buf && f.ret.i == 0x0F);

    q = HAS(0x8A, 0x2B, 0x00, 0x00);
    assert(q != NULL && q + 0x2E <= t + length);
    assert((q[4] & 0x0E) == 0x0C);        // MinFixed, MaxFixed, PosDecode
    assert(q[5] == 0x01);                 // ReadWrite, NonCacheable
    assert(u64_at(q + 14) == 0x1F001100000ULL);
    assert(u64_at(q + 22) == 0x1F00113FFFFULL);
    assert(u64_at(q + 38) == 0x40000);

    end = HAS(0x89, 0x06, 0x00, 0x01, 0x01, 0x61, 0x00, 0x00, 0x00);   // one interrupt, ResourceConsumer, level, active high, exclusive: 97
    assert(end != NULL && end[9] == 0x79);
    free(header);
}

/* No record, no node: the builder refuses a missing or empty record and the DXE (test_madt) installs nothing without one. */
static void ssdt_nvm0_absent_without_record(void)
{
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    OPENBOOT_VANS_EXTENSION bad = vans;

    assert(VansSsdtBuild(NULL, &header) == EFI_INVALID_PARAMETER && header == NULL);
    assert(VansSsdtBuild(&vans, NULL) == EFI_INVALID_PARAMETER);
    bad.Size = 0;
    assert(VansSsdtBuild(&bad, &header) == EFI_INVALID_PARAMETER && header == NULL);
    bad = vans;
    bad.Base = MAX_UINT64 - 0x1000;
    assert(VansSsdtBuild(&bad, &header) == EFI_INVALID_PARAMETER && header == NULL);
    assert(VxhciSsdtBuild(&vx, &header) == EFI_SUCCESS);
    assert(!find((const UINT8 *)header, header->Length, "NVM0", 4));
    free(header);
}

/* _CCA, the base, the size and the SPI are the record's: another record gives other bytes. */
static void ssdt_nvm0_cca_follows_record(void)
{
    OPENBOOT_VANS_EXTENSION other = vans;
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t, *q;
    UINTN length;

    other.Cca = 0;
    other.Intid = 0x123;
    other.Base = 0x1F002000000ULL;
    assert(VansSsdtBuild(&other, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    length = header->Length;
    assert(HAS(0x08, '_', 'C', 'C', 'A', 0x00) && !HAS(0x08, '_', 'C', 'C', 'A', 0x01));
    assert(HAS(0x89, 0x06, 0x00, 0x01, 0x01, 0x23, 0x01, 0x00, 0x00));
    q = HAS(0x8A, 0x2B, 0x00, 0x00);
    assert(q != NULL && u64_at(q + 14) == 0x1F002000000ULL && u64_at(q + 22) == 0x1F00203FFFFULL);
    free(header);

    other = vans;
    other.Cca = 2;
    assert(VansSsdtBuild(&other, &header) == EFI_INVALID_PARAMETER);
}

/* The nth (0-based) QWord memory descriptor of the table, or NULL. */
static const UINT8 *qword_at(const UINT8 *t, UINTN length, UINTN nth)
{
    static const UINT8 head[] = {0x8A, 0x2B, 0x00, 0x00};
    const UINT8 *p = t;

    while ((p = find(p, length - (UINTN)(p - t), head, sizeof(head))) != NULL) {
        if (nth-- == 0)
            return p;
        p += sizeof(head);
    }
    return NULL;
}

static void check_window(const UINT8 *q, UINT64 base, UINT64 size)
{
    assert(q != NULL);
    assert((q[4] & 0x0E) == 0x0C);        // MinFixed, MaxFixed, PosDecode
    assert(q[5] == 0x01);                 // ReadWrite, NonCacheable
    assert(u64_at(q + 14) == base);
    assert(u64_at(q + 22) == base + size - 1);
    assert(u64_at(q + 38) == size);
}

/* NVM1: the NATIVE NVME record becomes \_SB.NVM1, _HID "OBNV0002", four windows in the record's order and one level SPI. */
static void ssdt_nvm1_present_bytes(void)
{
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t, *end, *body, *body_end;
    UINTN length, index;
    UINT8 sum = 0;
    struct frame f;

    assert(NativeAnsSsdtBuild(&nvme_native, &header) == EFI_SUCCESS && header != NULL);
    t = (const UINT8 *)header;
    length = header->Length;
    for (index = 0; index < length; index++)
        sum = (UINT8)(sum + t[index]);
    assert(sum == 0);
    assert(!memcmp(&header->Signature, "SSDT", 4));
    assert(header->Revision == 2);
    assert(!memcmp(header->OemId, "OPENBT", 6));
    assert(!memcmp(&header->OemTableId, "ANSN    ", 8) && memcmp(&header->OemTableId, "VANS    ", 8));
    assert(header->OemRevision == 1);

    assert(find(t, length, "NVM1", 4) && !find(t, length, "NVM0", 4));
    assert(HAS(0x08, '_', 'H', 'I', 'D', 0x0D, 'O', 'B', 'N', 'V', '0', '0', '0', '2', 0x00));
    assert(!find(t, length, "OBNV0001", 8) && !find(t, length, "_CID", 4) && !find(t, length, "PNP0", 4));
    assert(HAS(0x08, '_', 'U', 'I', 'D', 0x00));
    assert(HAS(0x08, '_', 'C', 'C', 'A', 0x01));

    body = method_body(t, length, "_STA", 0, &body_end);
    assert(body != NULL);
    memset(&f, 0, sizeof f);
    block(body, body_end, &f);
    assert(f.returned && !f.ret.is_buf && f.ret.i == 0x0F);

    check_window(qword_at(t, length, 0), 0x45dcc0000ULL, OPENBOOT_NVME_NATIVE_BAR_SIZE);
    check_window(qword_at(t, length, 1), 0x419600000ULL, OPENBOOT_NVME_NATIVE_ASC_SIZE);
    check_window(qword_at(t, length, 2), 0x41dc50000ULL, OPENBOOT_NVME_NATIVE_SART_SIZE);
    check_window(qword_at(t, length, 3), OPENBOOT_NVME_NATIVE_INFO_BASE, OPENBOOT_NVME_NATIVE_INFO_SIZE);
    assert(qword_at(t, length, 4) == NULL);
    assert(u64_at(qword_at(t, length, 3) + 14) == 0x1F001140000ULL);
    assert(qword_at(t, length, 3)[0x2E + 0] == 0x89);   // the interrupt follows the last window

    end = HAS(0x89, 0x06, 0x00, 0x01, 0x01, 0x61, 0x00, 0x00, 0x00);   // one interrupt, consumer, level, active high, exclusive: 97
    assert(end != NULL && end[9] == 0x79);
    assert(end == qword_at(t, length, 3) + 0x2E);
    free(header);
}

/* No INTID: no interrupt resource; no CCA: _CCA 0; an INTID of another value gives its bytes. */
static void ssdt_nvm1_follows_flags(void)
{
    OPENBOOT_NVME_EXTENSION other = nvme_native;
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t;
    UINTN length;

    other.Flags = OPENBOOT_NVME_F_NATIVE;
    assert(NativeAnsSsdtBuild(&other, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    length = header->Length;
    assert(HAS(0x08, '_', 'C', 'C', 'A', 0x00) && !HAS(0x08, '_', 'C', 'C', 'A', 0x01));
    assert(qword_at(t, length, 3) != NULL && qword_at(t, length, 4) == NULL);
    assert(!HAS(0x89, 0x06, 0x00, 0x01, 0x01));                      // no Interrupt descriptor
    assert(qword_at(t, length, 3)[0x2E] == 0x79);                    // the end tag follows the info window
    free(header);

    other.Flags = OPENBOOT_NVME_F_NATIVE | (0x123U << OPENBOOT_NVME_F_INTID_SHIFT);
    assert(NativeAnsSsdtBuild(&other, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    length = header->Length;
    assert(HAS(0x89, 0x06, 0x00, 0x01, 0x01, 0x23, 0x01, 0x00, 0x00));
    assert(HAS(0x08, '_', 'C', 'C', 'A', 0x00));
    free(header);
}

/* No NATIVE, unknown Flags bits, a missing argument or a window that wraps: no table. */
static void ssdt_nvm1_refusals(void)
{
    OPENBOOT_NVME_EXTENSION bad = nvme_native;
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;

    assert(NativeAnsSsdtBuild(NULL, &header) == EFI_INVALID_PARAMETER && header == NULL);
    assert(NativeAnsSsdtBuild(&nvme_native, NULL) == EFI_INVALID_PARAMETER);
    bad.Flags = 0;
    assert(NativeAnsSsdtBuild(&bad, &header) == EFI_INVALID_PARAMETER && header == NULL);
    bad.Flags = OPENBOOT_NVME_F_CCA | (97U << OPENBOOT_NVME_F_INTID_SHIFT);
    assert(NativeAnsSsdtBuild(&bad, &header) == EFI_INVALID_PARAMETER && header == NULL);
    bad = nvme_native;
    bad.AscBase = MAX_UINT64 - 0x1000;
    assert(NativeAnsSsdtBuild(&bad, &header) == EFI_INVALID_PARAMETER && header == NULL);
    /* the vANS table carries only the resource-less placeholder of NVM1 (no window of the real ANS), the xHCI table nothing */
    assert(VansSsdtBuild(&vans, &header) == EFI_SUCCESS);
    assert(find((const UINT8 *)header, header->Length, "NVM1", 4) && find((const UINT8 *)header, header->Length, "OBNV0002", 8));
    free(header);
    assert(VxhciSsdtBuild(&vx, &header) == EFI_SUCCESS);
    assert(!find((const UINT8 *)header, header->Length, "NVM1", 4) && !find((const UINT8 *)header, header->Length, "OBNV0002", 8));
    free(header);
}

/* B2's node must not move when NVM0 is added next to it: the XHC0 table is pinned by an FNV-1a hash of its bytes (taken from the
 * builder before NVM0 existed), is the same before and after an NVM0 table is built, and carries nothing of NVM0. */
static UINT64 fnv1a(const UINT8 *p, UINTN n)
{
    UINT64 h = 0xCBF29CE484222325ULL;
    while (n--)
        h = (h ^ *p++) * 0x100000001B3ULL;
    return h;
}

static void ssdt_xhc0_unchanged(void)
{
    EFI_ACPI_DESCRIPTION_HEADER *before = NULL, *nvm = NULL, *after = NULL;
    const UINT8 *t;
    UINTN length;

    assert(VxhciSsdtBuild(&vx, &before) == EFI_SUCCESS);
    assert(VansSsdtBuild(&vans, &nvm) == EFI_SUCCESS);
    assert(VxhciSsdtBuild(&vx, &after) == EFI_SUCCESS);
    assert(before->Length == after->Length && !memcmp(before, after, before->Length));
    t = (const UINT8 *)before;
    length = before->Length;
    assert(!find(t, length, "NVM0", 4) && !find(t, length, "OBNV", 4));
    t = (const UINT8 *)nvm;
    length = nvm->Length;
    assert(!find(t, length, "XHC0", 4) && !find(t, length, "_DSM", 4));
    assert(fnv1a((const UINT8 *)before, before->Length) == XHC0_TABLE_FNV);
    free(before);
    free(nvm);
    free(after);
}

static VOID *installed;
static UINTN installed_size;
static EFI_STATUS EFIAPI install_table(EFI_ACPI_TABLE_PROTOCOL *This, VOID *Buffer, UINTN Size, UINTN *Key)
{
    installed = malloc(Size);
    memcpy(installed, Buffer, Size);
    installed_size = Size;
    *Key = 1;
    return EFI_SUCCESS;
}

static void install_hands_the_table_over(void)
{
    EFI_ACPI_TABLE_PROTOCOL acpi;
    EFI_ACPI_DESCRIPTION_HEADER *header;

    memset(&acpi, 0, sizeof(acpi));
    acpi.InstallAcpiTable = install_table;
    assert(InstallVxhciSsdt(&acpi, &vx) == EFI_SUCCESS);
    header = installed;
    assert(installed_size == header->Length && !memcmp(&header->Signature, "SSDT", 4));
    free(installed);
    installed = NULL;

    assert(InstallVansSsdt(&acpi, &vans) == EFI_SUCCESS);
    header = installed;
    assert(installed_size == header->Length && !memcmp(&header->OemTableId, "VANS    ", 8));
    free(installed);
}

static OPENBOOT_USBPT_EXTENSION usbpt_record(UINT32 port)
{
    OPENBOOT_USBPT_EXTENSION r = {
        .Header = {OPENBOOT_EXT_USBPT, sizeof(OPENBOOT_USBPT_EXTENSION), 0},
        .Version = OPENBOOT_USBPT_VERSION, .Kind = OPENBOOT_USBPT_KIND_XHCI, .Port = port, .Intid = 100 + port,
        .Base = 0x2AA280000ULL + (UINT64)(port - 1) * 0x100000, .Size = 0x11800,
    };
    return r;
}

/* One record: \_SB.XHC1 with _HID PNP0D10 as an integer, _UID = port, _CCA 0, the record's window and level SPI 101, the USB _DSM. */
static void usbpt_one_node(void)
{
    OPENBOOT_USBPT_EXTENSION rec = usbpt_record(1);
    const OPENBOOT_USBPT_EXTENSION *list[] = {&rec};
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t, *q, *end;
    UINTN length, index;
    UINT8 sum = 0;

    assert(UsbptSsdtBuild(list, 1, &header) == EFI_SUCCESS && header != NULL);
    t = (const UINT8 *)header;
    length = header->Length;
    for (index = 0; index < length; index++)
        sum = (UINT8)(sum + t[index]);
    assert(sum == 0);
    assert(!memcmp(&header->Signature, "SSDT", 4));
    assert(header->Revision == 2);
    assert(!memcmp(header->OemId, "OPENBT", 6));
    assert(!memcmp(&header->OemTableId, "USBPT   ", 8));
    assert(HAS('_', 'S', 'B', '_'));
    assert(find(t, length, "XHC1", 4));
    assert(HAS(0x08, '_', 'H', 'I', 'D', 0x0C, 0x41, 0xD0, 0x0D, 0x10));
    assert(HAS(0x08, '_', 'U', 'I', 'D', 0x01));
    assert(HAS(0x08, '_', 'C', 'C', 'A', 0x00));
    q = HAS(0x8A, 0x2B, 0x00, 0x00);
    assert(q != NULL && q + 0x2E <= t + length);
    assert((q[4] & 0x0E) == 0x0C);
    assert(q[5] == 0x01);
    assert(u64_at(q + 14) == 0x2AA280000ULL);
    assert(u64_at(q + 22) == 0x2AA2917FFULL);
    assert(u64_at(q + 38) == 0x11800);
    end = HAS(0x89, 0x06, 0x00, 0x01, 0x01, 101, 0x00, 0x00, 0x00);
    assert(end != NULL && end[9] == 0x79);
    dsm_and_sta(t, length);
    free(header);
}

static void usbpt_two_nodes_one_table(void)
{
    OPENBOOT_USBPT_EXTENSION a = usbpt_record(1), b = usbpt_record(2);
    const OPENBOOT_USBPT_EXTENSION *list[] = {&a, &b};
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t;
    UINTN length;

    assert(UsbptSsdtBuild(list, 2, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    length = header->Length;
    assert(find(t, length, "XHC1", 4) && find(t, length, "XHC2", 4));
    assert(HAS(0x08, '_', 'U', 'I', 'D', 0x01) && HAS(0x08, '_', 'U', 'I', 'D', 0x0A, 0x02));
    assert(HAS(0x89, 0x06, 0x00, 0x01, 0x01, 101, 0x00, 0x00, 0x00));
    assert(HAS(0x89, 0x06, 0x00, 0x01, 0x01, 102, 0x00, 0x00, 0x00));
    free(header);
}

static void usbpt_hid_pnp0d15(void)
{
    OPENBOOT_USBPT_EXTENSION rec = usbpt_record(1);
    const OPENBOOT_USBPT_EXTENSION *list[] = {&rec};
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t;
    UINTN length;

    rec.Hid = 1;
    assert(UsbptSsdtBuild(list, 1, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    length = header->Length;
    assert(HAS(0x08, '_', 'H', 'I', 'D', 0x0C, 0x41, 0xD0, 0x0D, 0x15));
    free(header);
}

/* No power-management methods and no _CID: the node is a plain xHCI (a vendor _HID plus _CID got problem 28, design 5). */
static void usbpt_no_pm_methods(void)
{
    OPENBOOT_USBPT_EXTENSION rec = usbpt_record(1);
    const OPENBOOT_USBPT_EXTENSION *list[] = {&rec};
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t;
    UINTN length;

    assert(UsbptSsdtBuild(list, 1, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    length = header->Length;
    assert(!find(t, length, "_PS0", 4) && !find(t, length, "_PS3", 4) && !find(t, length, "_PR0", 4));
    assert(!find(t, length, "_S0W", 4) && !find(t, length, "_CID", 4));
    free(header);
}

static void usbpt_cca1(void)
{
    OPENBOOT_USBPT_EXTENSION rec = usbpt_record(1);
    const OPENBOOT_USBPT_EXTENSION *list[] = {&rec};
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t;
    UINTN length;

    rec.Cca = 1;
    assert(UsbptSsdtBuild(list, 1, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    length = header->Length;
    assert(HAS(0x08, '_', 'C', 'C', 'A', 0x01));
    free(header);
}

static void usbpt_refusals(void)
{
    OPENBOOT_USBPT_EXTENSION rec = usbpt_record(1), dup = usbpt_record(1);
    const OPENBOOT_USBPT_EXTENSION *list[] = {&rec};
    const OPENBOOT_USBPT_EXTENSION *twice[] = {&rec, &dup};
    EFI_ACPI_DESCRIPTION_HEADER *header = (void *)1;

    assert(UsbptSsdtBuild(list, 0, &header) == EFI_INVALID_PARAMETER && header == NULL);
    rec = usbpt_record(1);
    rec.Size = 0;
    assert(UsbptSsdtBuild(list, 1, &header) == EFI_INVALID_PARAMETER && header == NULL);
    rec = usbpt_record(1);
    rec.Base = MAX_UINT64 - 0x1000;
    assert(UsbptSsdtBuild(list, 1, &header) == EFI_INVALID_PARAMETER && header == NULL);
    rec = usbpt_record(1);
    rec.Cca = 2;
    assert(UsbptSsdtBuild(list, 1, &header) == EFI_INVALID_PARAMETER && header == NULL);
    rec = usbpt_record(1);
    rec.Hid = 2;
    assert(UsbptSsdtBuild(list, 1, &header) == EFI_INVALID_PARAMETER && header == NULL);
    rec = usbpt_record(1);
    rec.Port = 8;
    assert(UsbptSsdtBuild(list, 1, &header) == EFI_INVALID_PARAMETER && header == NULL);
    rec = usbpt_record(1);
    assert(UsbptSsdtBuild(twice, 2, &header) == EFI_INVALID_PARAMETER && header == NULL);
}

/* Kind 1 (MTP): two records at Version 1, Port 0 = the mailbox window, Port 1 = the DockChannel window (P:T9). */
static OPENBOOT_USBPT_EXTENSION mtp_record(UINT32 port)
{
    OPENBOOT_USBPT_EXTENSION r = {
        .Header = {OPENBOOT_EXT_USBPT, sizeof(OPENBOOT_USBPT_EXTENSION), 0},
        .Version = OPENBOOT_USBPT_VERSION, .Kind = OPENBOOT_USBPT_KIND_MTP, .Port = port,
        .Base = port == 0 ? 0x294608000ULL : 0x294b34000ULL, .Size = port == 0 ? 0x4000 : 0x1000,
        .Hid = OPENBOOT_USBPT_HID_OBHD0001,
    };
    return r;
}

/* Two windows, no interrupt: \_SB.MTP0 in the USBPT table, _HID the string "OBHD0001" (no _CID), _UID 0, _CCA 0, _STA 0x0F, a _CRS of
 * exactly the two non-cacheable QWord memory descriptors in Port order and nothing after them (no Interrupt), no _DSM. */
static void MtpSsdtTwoWindowsNoIrq(void)
{
    OPENBOOT_USBPT_EXTENSION a = mtp_record(0), b = mtp_record(1);
    const OPENBOOT_USBPT_EXTENSION *list[] = {&a, &b};
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t, *q, *body, *end;
    UINTN length, index;
    UINT8 sum = 0;
    struct frame f;

    assert(UsbptSsdtBuild(list, 2, &header) == EFI_SUCCESS && header != NULL);
    t = (const UINT8 *)header;
    length = header->Length;
    for (index = 0; index < length; index++)
        sum = (UINT8)(sum + t[index]);
    assert(sum == 0);
    assert(!memcmp(&header->Signature, "SSDT", 4));
    assert(header->Revision == 2);
    assert(!memcmp(header->OemId, "OPENBT", 6));
    assert(!memcmp(&header->OemTableId, "USBPT   ", 8));
    assert(find(t, length, "MTP0", 4) && !find(t, length, "XHC", 3));
    assert(HAS(0x08, '_', 'H', 'I', 'D', 0x0D, 'O', 'B', 'H', 'D', '0', '0', '0', '1', 0x00));
    assert(HAS(0x08, '_', 'U', 'I', 'D', 0x00));
    assert(HAS(0x08, '_', 'C', 'C', 'A', 0x00));
    q = HAS(0x8A, 0x2B, 0x00, 0x00);
    assert(q != NULL && q + 2 * 0x2E <= t + length);
    assert((q[4] & 0x0E) == 0x0C && q[5] == 0x01);                 /* ReadWrite, NonCacheable */
    assert(u64_at(q + 14) == 0x294608000ULL && u64_at(q + 22) == 0x29460BFFFULL && u64_at(q + 38) == 0x4000);
    q += 0x2E;                                                     /* the next descriptor: Port 1 */
    assert(q[0] == 0x8A && q[1] == 0x2B && q[2] == 0x00 && q[3] == 0x00);
    assert((q[4] & 0x0E) == 0x0C && q[5] == 0x01);
    assert(u64_at(q + 14) == 0x294b34000ULL && u64_at(q + 22) == 0x294B34FFFULL && u64_at(q + 38) == 0x1000);
    assert(q[0x2E] == 0x79);                                       /* the end tag: no Interrupt descriptor */
    assert(!find(t, length, "_DSM", 4) && !find(t, length, "_CID", 4));
    assert(!find(t, length, "_PS0", 4) && !find(t, length, "_PS3", 4) && !find(t, length, "_PR0", 4));
    body = method_body(t, length, "_STA", 0, &end);
    assert(body != NULL);
    memset(&f, 0, sizeof f);
    block(body, end, &f);
    assert(f.returned && !f.ret.is_buf && f.ret.i == 0x0F);
    free(header);
}

/* Port 0's Intid becomes one level, active-high, exclusive Interrupt after the two windows. */
static void MtpSsdtWithIrq(void)
{
    OPENBOOT_USBPT_EXTENSION a = mtp_record(0), b = mtp_record(1);
    const OPENBOOT_USBPT_EXTENSION *list[] = {&a, &b};
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t, *q;
    UINTN length;

    a.Intid = 98;
    assert(UsbptSsdtBuild(list, 2, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    length = header->Length;
    q = HAS(0x8A, 0x2B, 0x00, 0x00);
    assert(q != NULL);
    q += 2 * 0x2E;
    assert(!memcmp(q, (const UINT8[]){0x89, 0x06, 0x00, 0x01, 0x01, 98, 0x00, 0x00, 0x00}, 9) && q[9] == 0x79);
    free(header);
    /* the order of the two records in the list does not matter: the _CRS is in Port order */
    list[0] = &b;
    list[1] = &a;
    assert(UsbptSsdtBuild(list, 2, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    length = header->Length;
    q = HAS(0x8A, 0x2B, 0x00, 0x00);
    assert(q != NULL && u64_at(q + 14) == 0x294608000ULL && u64_at(q + 0x2E + 14) == 0x294b34000ULL);
    free(header);
}

/* A Kind 1 pair beside a Kind 0 record: one table, devices XHC1 and MTP0 (a Kind 1 record is no longer skipped). */
static void MtpSsdtBesideXhci(void)
{
    OPENBOOT_USBPT_EXTENSION x = usbpt_record(1), a = mtp_record(0), b = mtp_record(1);
    const OPENBOOT_USBPT_EXTENSION *list[] = {&x, &a, &b};
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t;
    UINTN length;

    assert(UsbptSsdtBuild(list, 3, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    length = header->Length;
    assert(!memcmp(&header->OemTableId, "USBPT   ", 8));
    assert(find(t, length, "XHC1", 4) && find(t, length, "MTP0", 4));
    assert(HAS(0x08, '_', 'H', 'I', 'D', 0x0C, 0x41, 0xD0, 0x0D, 0x10));                           /* the xHCI keeps its integer _HID */
    assert(HAS(0x08, '_', 'H', 'I', 'D', 0x0D, 'O', 'B', 'H', 'D', '0', '0', '0', '1', 0x00));
    assert(find(t, length, "_DSM", 4));                                                            /* the xHCI keeps its _DSM */
    free(header);
    /* the MTP pair alone, and a Kind 0 record whose Port is 0 beside it, do not disturb each other */
    x = usbpt_record(0);
    list[0] = &x;
    assert(UsbptSsdtBuild(list, 3, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    length = header->Length;
    assert(find(t, length, "XHC0", 4) && find(t, length, "MTP0", 4));
    free(header);
}

/* A record whose Kind is 2 or more is skipped, not refused: XHC1 only, no XHC2, no MTP0. */
static void KindTwoSkipped(void)
{
    OPENBOOT_USBPT_EXTENSION x = usbpt_record(1), k2 = usbpt_record(2);
    const OPENBOOT_USBPT_EXTENSION *list[] = {&x, &k2};
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t;
    UINTN length;

    k2.Kind = 2;
    assert(UsbptSsdtBuild(list, 2, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    length = header->Length;
    assert(find(t, length, "XHC1", 4));
    assert(!find(t, length, "XHC2", 4) && !find(t, length, "MTP0", 4));
    free(header);
    /* skipped means not validated either: a Kind 2 record that a Kind 0 check would refuse (Port 9, Size 0, Hid 5) still builds */
    k2.Port = 9;
    k2.Size = 0;
    k2.Hid = 5;
    header = NULL;
    assert(UsbptSsdtBuild(list, 2, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    length = header->Length;
    assert(find(t, length, "XHC1", 4) && !find(t, length, "MTP0", 4));
    free(header);
}

static void MtpSsdtRefusals(void)
{
    OPENBOOT_USBPT_EXTENSION a = mtp_record(0), b = mtp_record(1), c;
    const OPENBOOT_USBPT_EXTENSION *pair[] = {&a, &b};
    const OPENBOOT_USBPT_EXTENSION *lone0[] = {&a};
    const OPENBOOT_USBPT_EXTENSION *lone1[] = {&b};
    const OPENBOOT_USBPT_EXTENSION *twice0[] = {&a, &a};
    const OPENBOOT_USBPT_EXTENSION *twice1[] = {&b, &b};
    const OPENBOOT_USBPT_EXTENSION *three[] = {&a, &b, &a};
    EFI_ACPI_DESCRIPTION_HEADER *header = (void *)1;

    assert(UsbptSsdtBuild(lone0, 1, &header) == EFI_INVALID_PARAMETER && header == NULL);       /* a lone Kind 1 record */
    header = (void *)1;
    assert(UsbptSsdtBuild(lone1, 1, &header) == EFI_INVALID_PARAMETER && header == NULL);
    header = (void *)1;
    assert(UsbptSsdtBuild(twice0, 2, &header) == EFI_INVALID_PARAMETER && header == NULL);      /* two Port 0 records */
    header = (void *)1;
    assert(UsbptSsdtBuild(twice1, 2, &header) == EFI_INVALID_PARAMETER && header == NULL);
    header = (void *)1;
    assert(UsbptSsdtBuild(three, 3, &header) == EFI_INVALID_PARAMETER && header == NULL);
    header = (void *)1;
    c = b; c.Port = 2;                                                                           /* Port 2 */
    {
        const OPENBOOT_USBPT_EXTENSION *p2[] = {&a, &c};
        assert(UsbptSsdtBuild(p2, 2, &header) == EFI_INVALID_PARAMETER && header == NULL);
    }
    header = (void *)1;
    b.Hid = 0;                                                                                   /* Hid 0 on Kind 1 */
    assert(UsbptSsdtBuild(pair, 2, &header) == EFI_INVALID_PARAMETER && header == NULL);
    header = (void *)1;
    b = mtp_record(1);
    a.Hid = 1;
    assert(UsbptSsdtBuild(pair, 2, &header) == EFI_INVALID_PARAMETER && header == NULL);
    header = (void *)1;
    a = mtp_record(0);
    a.Size = 0;
    assert(UsbptSsdtBuild(pair, 2, &header) == EFI_INVALID_PARAMETER && header == NULL);
    header = (void *)1;
    a = mtp_record(0);
    b.Base = MAX_UINT64 - 0xFFF;
    assert(UsbptSsdtBuild(pair, 2, &header) == EFI_INVALID_PARAMETER && header == NULL);
    header = (void *)1;
    b = mtp_record(1);
    a.Cca = 1;
    assert(UsbptSsdtBuild(pair, 2, &header) == EFI_INVALID_PARAMETER && header == NULL);
    header = (void *)1;
    a = mtp_record(0);
    b.Intid = 98;                                                                                /* the interrupt is Port 0's */
    assert(UsbptSsdtBuild(pair, 2, &header) == EFI_INVALID_PARAMETER && header == NULL);
    /* the Kind 1 condition's remaining clauses: Version, Reserved, and Port 0's Intid range (0, or 32..1019) */
    header = (void *)1;
    b = mtp_record(1);
    a.Version = 2;
    assert(UsbptSsdtBuild(pair, 2, &header) == EFI_INVALID_PARAMETER && header == NULL);
    header = (void *)1;
    a = mtp_record(0);
    b.Reserved = 1;
    assert(UsbptSsdtBuild(pair, 2, &header) == EFI_INVALID_PARAMETER && header == NULL);
    header = (void *)1;
    b = mtp_record(1);
    a.Intid = 31;
    assert(UsbptSsdtBuild(pair, 2, &header) == EFI_INVALID_PARAMETER && header == NULL);
    header = (void *)1;
    a.Intid = 1020;
    assert(UsbptSsdtBuild(pair, 2, &header) == EFI_INVALID_PARAMETER && header == NULL);
    a = mtp_record(0);
    /* Hid 2 on a Kind 0 record is still refused (usbpt_refusals) */
    header = (void *)1;
    c = usbpt_record(1);
    c.Hid = OPENBOOT_USBPT_HID_OBHD0001;
    {
        const OPENBOOT_USBPT_EXTENSION *k0[] = {&c};
        assert(UsbptSsdtBuild(k0, 1, &header) == EFI_INVALID_PARAMETER && header == NULL);
    }
}

/* The USBPT table leaves the Vxhci and Vans tables as they were (the XHC0 hash is pinned in ssdt_xhc0_unchanged). */
static void usbpt_vxhci_and_vans_unchanged(void)
{
    OPENBOOT_USBPT_EXTENSION rec = usbpt_record(1);
    const OPENBOOT_USBPT_EXTENSION *list[] = {&rec};
    EFI_ACPI_DESCRIPTION_HEADER *vx_before = NULL, *vans_before = NULL, *usbpt = NULL, *vx_after = NULL, *vans_after = NULL;

    assert(VxhciSsdtBuild(&vx, &vx_before) == EFI_SUCCESS);
    assert(VansSsdtBuild(&vans, &vans_before) == EFI_SUCCESS);
    assert(UsbptSsdtBuild(list, 1, &usbpt) == EFI_SUCCESS);
    assert(VxhciSsdtBuild(&vx, &vx_after) == EFI_SUCCESS);
    assert(VansSsdtBuild(&vans, &vans_after) == EFI_SUCCESS);
    assert(vx_before->Length == vx_after->Length && !memcmp(vx_before, vx_after, vx_before->Length));
    assert(vans_before->Length == vans_after->Length && !memcmp(vans_before, vans_after, vans_before->Length));
    assert(fnv1a((const UINT8 *)vx_before, vx_before->Length) == XHC0_TABLE_FNV);
    free(vx_before);
    free(vans_before);
    free(usbpt);
    free(vx_after);
    free(vans_after);
}

int main(void)
{
    ssdt_bytes();
    ssdt_follows_the_record();
    install_hands_the_table_over();
    ssdt_nvm0_present_bytes();
    ssdt_nvm0_absent_without_record();
    ssdt_nvm0_cca_follows_record();
    ssdt_nvm1_present_bytes();
    ssdt_nvm1_follows_flags();
    ssdt_nvm1_refusals();
    ssdt_xhc0_unchanged();
    usbpt_one_node();
    usbpt_two_nodes_one_table();
    usbpt_hid_pnp0d15();
    usbpt_no_pm_methods();
    usbpt_cca1();
    usbpt_refusals();
    MtpSsdtTwoWindowsNoIrq();
    MtpSsdtWithIrq();
    MtpSsdtBesideXhci();
    MtpSsdtRefusals();
    KindTwoSkipped();
    usbpt_vxhci_and_vans_unchanged();
    puts("OpenBoot vxhci, vans and usbpt SSDT tests OK");
    return 0;
}
