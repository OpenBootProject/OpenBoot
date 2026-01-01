// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Host test for the CPUS SSDT (CpuSsdt.c, built with the real AmlLib on libc through amllib_host_shim.c): ACPI0007 processor devices
// C000.. under \_SB, _UID = guest CPU index = MADT AcpiProcessorUid (design D§5.7.2, F17). Checks the serialized bytes.
// With OPENBOOT_AML_OUT=<dir> the 16-CPU table is also written to <dir>/CPUS.aml (input of ).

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

/* The T6050 16-vCPU record of clusters 0, 1 (M) and 2 (P); only the fields CpusSsdtBuild may read are set. */
static OPENBOOT_CPUPERF_EXTENSION record(UINT32 cpus)
{
    OPENBOOT_CPUPERF_EXTENSION r;
    UINT32 i;

    memset(&r, 0, sizeof r);
    r.Header.Type = OPENBOOT_EXT_CPUPERF;
    r.Header.Size = sizeof r;
    r.Version = OPENBOOT_CPUPERF_VERSION;
    r.ClusterCount = 3;
    r.CpuCount = cpus;
    for (i = 0; i < cpus && i < 18; i++)
        r.CpuCluster[i] = (UINT8)(i < 6 ? 0 : i < 12 ? 1 : 2);
    return r;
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

/* Locates Device (name) as 5B 82 <PkgLength> <name> and returns its body (after the name) and length; NULL if absent. */
static const UINT8 *device_body(const UINT8 *t, UINTN length, const char *name, UINT32 *body_len)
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

/* A device body must be exactly Name (_HID, "ACPI0007") Name (_UID, uid) and nothing else (stage 1 adds no methods). */
static void check_device(const UINT8 *t, UINTN length, UINT32 cpu)
{
    char name[5];
    UINT32 blen;
    const UINT8 *b;
    static const UINT8 hid[] = {0x08, '_', 'H', 'I', 'D', 0x0D, 'A', 'C', 'P', 'I', '0', '0', '0', '7', 0x00};
    UINT8 uid[8] = {0x08, '_', 'U', 'I', 'D'};
    UINTN uid_len;

    snprintf(name, sizeof name, "C%03X", cpu);
    b = device_body(t, length, name, &blen);
    assert(b != NULL);
    if (cpu <= 1) {
        uid[5] = (UINT8)cpu; /* ZeroOp / OneOp */
        uid_len = 6;
    } else {
        uid[5] = 0x0A; /* ByteConst */
        uid[6] = (UINT8)cpu;
        uid_len = 7;
    }
    assert(blen == sizeof hid + uid_len);
    assert(!memcmp(b, hid, sizeof hid));
    assert(!memcmp(b + sizeof hid, uid, uid_len));
}

static void cpus_16_devices(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record(16);
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t;
    UINTN length;
    UINT32 i;
    const char *dir = getenv("OPENBOOT_AML_OUT");

    assert(CpusSsdtBuild(&r, &header) == EFI_SUCCESS && header != NULL);
    t = (const UINT8 *)header;
    length = header->Length;
    assert(find(t, length, "_SB_", 4));
    for (i = 0; i < 16; i++)
        check_device(t, length, i);
    assert(!find(t, length, "C010", 4));
    assert(!find(t, length, "_CPC", 4) && !find(t, length, "_PSD", 4) && !find(t, length, "_CID", 4));
    if (dir != NULL && dir[0] != 0) {
        char path[4096];
        FILE *f;

        snprintf(path, sizeof path, "%s/CPUS.aml", dir);
        f = fopen(path, "wb");
        assert(f != NULL && fwrite(t, 1, length, f) == length);
        fclose(f);
    }
    free(header);
}

static void cpus_header(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record(16);
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t;
    UINT8 sum = 0;
    UINTN i;

    assert(CpusSsdtBuild(&r, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    for (i = 0; i < header->Length; i++)
        sum = (UINT8)(sum + t[i]);
    assert(sum == 0);
    assert(!memcmp(&header->Signature, "SSDT", 4));
    assert(header->Revision == 2);
    assert(!memcmp(header->OemId, "OPENBT", 6));
    assert(!memcmp(&header->OemTableId, "CPUS    ", 8));
    free(header);
}

static void cpus_one_cpu(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record(1);
    EFI_ACPI_DESCRIPTION_HEADER *header = NULL;
    const UINT8 *t;
    UINTN length;

    assert(CpusSsdtBuild(&r, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    length = header->Length;
    check_device(t, length, 0);
    assert(!find(t, length, "C001", 4));
    free(header);
    r = record(18);
    assert(CpusSsdtBuild(&r, &header) == EFI_SUCCESS);
    t = (const UINT8 *)header;
    length = header->Length;
    check_device(t, length, 17);
    assert(!find(t, length, "C012", 4));
    free(header);
}

static void cpus_refuses_bad(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record(16);
    EFI_ACPI_DESCRIPTION_HEADER *header = (void *)1;

    assert(CpusSsdtBuild(NULL, &header) == EFI_INVALID_PARAMETER && header == NULL);
    header = (void *)1;
    assert(CpusSsdtBuild(&r, NULL) == EFI_INVALID_PARAMETER);
    r.CpuCount = 0;
    header = (void *)1;
    assert(CpusSsdtBuild(&r, &header) == EFI_INVALID_PARAMETER && header == NULL);
    r.CpuCount = 19;
    header = (void *)1;
    assert(CpusSsdtBuild(&r, &header) == EFI_INVALID_PARAMETER && header == NULL);
}

/* The shared builder: one device node per CPU in the caller's scope, handles returned for ; unused slots stay NULL. */
static void cpus_shared_builder_handles(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record(4);
    AML_ROOT_NODE_HANDLE root = NULL;
    AML_OBJECT_NODE_HANDLE scope = NULL, devices[18];
    UINT32 i;

    memset(devices, 0xA5, sizeof devices);
    assert(AmlCodeGenDefinitionBlock("SSDT", "OPENBT", "CPUS    ", 1, &root) == EFI_SUCCESS);
    assert(AmlCodeGenScope("\\_SB_", root, &scope) == EFI_SUCCESS);
    assert(CpusSsdtAddCpus(scope, &r, devices) == EFI_SUCCESS);
    for (i = 0; i < 18; i++)
        assert((devices[i] != NULL) == (i < 4));
    assert(devices[0] != devices[1]);
    assert(CpusSsdtAddCpus(NULL, &r, devices) == EFI_INVALID_PARAMETER);
    assert(CpusSsdtAddCpus(scope, NULL, devices) == EFI_INVALID_PARAMETER);
    assert(CpusSsdtAddCpus(scope, &r, NULL) == EFI_INVALID_PARAMETER);
    r.CpuCount = 19;
    assert(CpusSsdtAddCpus(scope, &r, devices) == EFI_INVALID_PARAMETER);
    AmlDeleteTree(root);
}

int main(void)
{
    cpus_16_devices();
    cpus_header();
    cpus_one_cpu();
    cpus_refuses_bad();
    cpus_shared_builder_handles();
    puts("OpenBoot CPUS SSDT tests OK");
    return 0;
}
