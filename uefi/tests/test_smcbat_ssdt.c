// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Host test for the battery / AC adapter / lid SSDT (SmcBatterySsdtBuild in SmcBatterySsdt.c): header and checksum, the patched OperationRegion address, the
// devices and methods, the refusals, and, when iasl is available (IASL env or PATH), that SmcBattery.asl still compiles to the same bytes as the blob.
// The methods' behaviour is test_smcbat_aml.py. -DSMCBAT_ASL_PATH="<SmcBattery.asl>" names the ASL source.

#define _DEFAULT_SOURCE 1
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
#include "AcpiTable.h"

#define WIN 0x1F001300000ULL

static OPENBOOT_SMCTELEM_EXTENSION record(void)
{
    OPENBOOT_SMCTELEM_EXTENSION r;

    memset(&r, 0, sizeof r);
    r.Header.Type = OPENBOOT_EXT_SMCTELEM;
    r.Header.Size = sizeof r;
    r.Version = OPENBOOT_SMCTELEM_VERSION;
    r.PageVersion = 1;
    r.Base = WIN;
    r.Size = 0x1000;
    return r;
}

static const UINT8 *find(const UINT8 *t, UINTN len, const void *needle, UINTN size)
{
    UINTN i;
    for (i = 0; i + size <= len; i++)
        if (!memcmp(t + i, needle, size))
            return t + i;
    return NULL;
}

static UINT64 rd64(const UINT8 *p)
{
    UINT64 v = 0;
    int i;
    for (i = 7; i >= 0; i--)
        v = (v << 8) | p[i];
    return v;
}

static void table(void)
{
    static const char *names[] = {"BAT0", "AC0_", "LID0", "_LID", "GEDB", "_EVT", "_CRS", "ACPI0013", "BPOL", "_STA", "_BIX", "_BST", "_PCL", "_PSR", "BNTF", "ACPI0003"};
    static const char *banned[] = {"_BTP", "_BMC", "_BMD", "_BCT", "_PRW"}; /* nothing that writes, trips or wakes */
    static const UINT8 pre[] = {0x5b, 0x80, 'S', 'B', 'A', 'T', 0x00, 0x0e};
    OPENBOOT_SMCTELEM_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = NULL;
    const UINT8 *t, *op;
    UINT8 sum = 0;
    UINT32 i;

    assert(SmcBatterySsdtBuild(&r, &h) == EFI_SUCCESS && h != NULL);
    t = (const UINT8 *)h;
    assert(!memcmp(&h->Signature, "SSDT", 4) && h->Revision == 2);
    assert(!memcmp(h->OemId, "OPENBT", 6) && !memcmp(&h->OemTableId, "SMCBAT  ", 8));
    for (i = 0; i < h->Length; i++)
        sum += t[i];
    assert(sum == 0);
    op = find(t, h->Length, pre, sizeof pre);
    assert(op != NULL && (UINTN)(op - t) + sizeof pre == SMCBAT_ADDR_OFFSET);
    assert(rd64(t + SMCBAT_ADDR_OFFSET) == WIN);
    for (i = 0; i < sizeof names / sizeof names[0]; i++)
        assert(find(t, h->Length, names[i], strlen(names[i])) != NULL);
    for (i = 0; i < sizeof banned / sizeof banned[0]; i++)
        assert(find(t, h->Length, banned[i], 4) == NULL);
    {
        /* the one Extended Interrupt descriptor of GEDB's _CRS: tag 0x89, length 6, flags (consumer, edge, active high, exclusive) 0x03, one INTID */
        const UINT8 irq[] = {0x89, 0x06, 0x00, 0x03, 0x01, SMCBAT_GED_INTID, 0x00, 0x00, 0x00};

        assert(SMCBAT_GED_INTID == 149);
        assert(find(t, h->Length, irq, sizeof irq) != NULL);
    }
    free(h);
    r.Base = 0x2A000400000ULL;
    assert(SmcBatterySsdtBuild(&r, &h) == EFI_SUCCESS);
    assert(rd64((const UINT8 *)h + SMCBAT_ADDR_OFFSET) == 0x2A000400000ULL);
    free(h);
}

static void refusals(void)
{
    OPENBOOT_SMCTELEM_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = (EFI_ACPI_DESCRIPTION_HEADER *)1;

    assert(SmcBatterySsdtBuild(&r, NULL) == EFI_INVALID_PARAMETER);
    assert(SmcBatterySsdtBuild(NULL, &h) == EFI_NOT_FOUND && h == NULL);
    r.Version = 2;
    assert(SmcBatterySsdtBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r = record(); r.PageVersion = 2;
    assert(SmcBatterySsdtBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r = record(); r.Size = 0x2000;
    assert(SmcBatterySsdtBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r = record(); r.Base += 0x100;
    assert(SmcBatterySsdtBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r = record(); r.Base = 0;
    assert(SmcBatterySsdtBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r = record(); r.Base = 0xFFFFFFFFFFFFF000ULL;
    assert(SmcBatterySsdtBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r = record(); r.Header.Type = OPENBOOT_EXT_AGX;
    assert(SmcBatterySsdtBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
}

static void iasl_round_trip(void)
{
#if defined(SMCBAT_ASL_PATH)
    OPENBOOT_SMCTELEM_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = NULL;
    const char *iasl = getenv("IASL");
    char dir[] = "/tmp/openboot-smcbat-XXXXXX", cmd[4096], path[512];
    UINT8 *src;
    FILE *f;
    long n;

    if (iasl == NULL || iasl[0] == 0)
        iasl = "iasl";
    snprintf(cmd, sizeof cmd, "command -v '%s' >/dev/null 2>&1", iasl);
    if (system(cmd) != 0) {
        puts("test_smcbat_ssdt: iasl not found, round trip skipped");
        return;
    }
    assert(SmcBatterySsdtBuild(&r, &h) == EFI_SUCCESS);
    assert(mkdtemp(dir) != NULL);
    snprintf(cmd, sizeof cmd, "cd '%s' && cp '%s' src.asl && '%s' src.asl >iasl.log 2>&1", dir, SMCBAT_ASL_PATH, iasl);
    assert(system(cmd) == 0);
    snprintf(path, sizeof path, "%s/src.aml", dir);
    f = fopen(path, "rb");
    assert(f != NULL);
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    src = malloc((size_t)n);
    assert(src != NULL && fread(src, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    assert((UINT32)n == h->Length && !memcmp(src + 36, (const UINT8 *)h + 36, h->Length - 36));
    free(src);
    free(h);
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    assert(system(cmd) == 0);
    puts("test_smcbat_ssdt: iasl round trip OK");
#endif
}

int main(void)
{
    table();
    refusals();
    iasl_round_trip();
    puts("OpenBoot SMC battery SSDT tests OK");
    return 0;
}
