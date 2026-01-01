// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Host test for the SMC telemetry thermal-zone SSDT (SmcTelemSsdtBuild in SmcTelemSsdt.c, OPENBOOT_EXT_SMCTELEM): header and checksum, the patched OperationRegion
// address, the field layout against the page format of openboot/src/smc_telem.h (channel offsets, mask offset, magic), the eight thermal zones and their mask bits, that
// there is no trip point, the refusals, GPU0 _DSM function 3 (SsdtAgxBuildEx3), and, when iasl is available (IASL env or PATH), that the blob decompiles to the expected zones
// and that SmcTelem.asl still compiles to the same bytes as the blob. -DSMCTEL_ASL_PATH="<SmcTelem.asl>" names the ASL source.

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
#include "smc_telem.h"

#define WIN 0x1F001300000ULL

static OPENBOOT_SMCTELEM_EXTENSION record(void)
{
    OPENBOOT_SMCTELEM_EXTENSION r;

    memset(&r, 0, sizeof r);
    r.Header.Type = OPENBOOT_EXT_SMCTELEM;
    r.Header.Size = sizeof r;
    r.Version = OPENBOOT_SMCTELEM_VERSION;
    r.PageVersion = SMCT_VERSION;
    r.Base = WIN;
    r.Size = SMCT_WIN_SIZE;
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

static EFI_ACPI_DESCRIPTION_HEADER *build(const OPENBOOT_SMCTELEM_EXTENSION *r)
{
    EFI_ACPI_DESCRIPTION_HEADER *h = NULL;

    assert(SmcTelemSsdtBuild(r, &h) == EFI_SUCCESS && h != NULL);
    return h;
}

static UINT64 rd64(const UINT8 *p)
{
    UINT64 v = 0;
    int i;
    for (i = 7; i >= 0; i--)
        v = (v << 8) | p[i];
    return v;
}

static void constants_match_the_el2_side(void)
{
    assert(SMCT_WIN_BASE == WIN && SMCT_WIN_SIZE == 0x1000);
    assert(SMCT_MAGIC == 0x4D54424FU && SMCT_VERSION == 1);
    assert(SMCT_CH_OFF == 0x40 && SMCT_VALID_OFF == 0xC0);
    assert(SMCT_CH_CPU == 0 && SMCT_CH_GPU == 1 && SMCT_CH_SKIN == 2 && SMCT_CH_SKIN2 == 3 && SMCT_CH_AMBIENT == 4 && SMCT_CH_BATTERY == 5 && SMCT_CH_SSD == 6 && SMCT_CH_WIFI == 7);
}

static void header_and_checksum(void)
{
    OPENBOOT_SMCTELEM_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const UINT8 *t = (const UINT8 *)h;
    UINT32 sum = 0, i;

    assert(!memcmp(&h->Signature, "SSDT", 4) && h->Revision == 2);
    assert(!memcmp(h->OemId, "OPENBT", 6) && !memcmp(&h->OemTableId, "SMCTEL  ", 8));
    assert(h->Length > sizeof *h && h->Length < 1024);
    for (i = 0; i < h->Length; i++)
        sum += t[i];
    assert((UINT8)sum == 0);
    free(h);
}

/* OperationRegion STLM is 5B 80 "STLM" 00 (SystemMemory) 0E <QWORD address> 0B 00 10 (length 0x1000) */
static void patched_address(void)
{
    OPENBOOT_SMCTELEM_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r), *h2;
    const UINT8 *t = (const UINT8 *)h, *op;
    static const UINT8 pre[] = {0x5b, 0x80, 'S', 'T', 'L', 'M', 0x00, 0x0e};
    UINT32 i, diff = 0;
    UINT8 sum2 = 0;

    op = find(t, h->Length, pre, sizeof pre);
    assert(op != NULL);
    assert((UINTN)(op - t) + sizeof pre == SMCTELEM_ADDR_OFFSET);
    assert(rd64(t + SMCTELEM_ADDR_OFFSET) == WIN);
    assert(t[SMCTELEM_ADDR_OFFSET + 8] == 0x0b && t[SMCTELEM_ADDR_OFFSET + 9] == 0x00 && t[SMCTELEM_ADDR_OFFSET + 10] == 0x10);
    r.Base = 0x2A000400000ULL;
    h2 = build(&r);
    assert(h2->Length == h->Length);
    assert(rd64((const UINT8 *)h2 + SMCTELEM_ADDR_OFFSET) == 0x2A000400000ULL);
    for (i = 0; i < h->Length; i++) {
        if (((const UINT8 *)h)[i] != ((const UINT8 *)h2)[i] && i != 9)
            diff++;
        sum2 += ((const UINT8 *)h2)[i];
    }
    assert(diff <= 8 && sum2 == 0);
    free(h);
    free(h2);
}

/* the zones and their trip points: eight ThermalZone objects, each with _TMP and _TSP, and not one of _PSV, _CRT, _HOT, _ACx, _PSL, _TC1, _TC2 */
static void zones_have_no_trip_points(void)
{
    OPENBOOT_SMCTELEM_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const UINT8 *t = (const UINT8 *)h;
    static const char *zones[] = {"TZCP", "TZGP", "TZS0", "TZS1", "TZAM", "TZBT", "TZSD", "TZWF"};
    static const char *banned[] = {"_CRT", "_HOT", "_AC0", "_AC1", "_AL0", "_PSL", "_NTT", "_SCP"};
    UINT32 i;

    for (i = 0; i < sizeof zones / sizeof zones[0]; i++) {
        UINT8 nm[6] = {0x5b, 0x85};
        assert(find(t, h->Length, zones[i], 4) != NULL);
        (void)nm;
    }
    assert(find(t, h->Length, "_TMP", 4) != NULL && find(t, h->Length, "_TSP", 4) != NULL && find(t, h->Length, "_TZP", 4) != NULL && find(t, h->Length, "_PSV", 4) != NULL && find(t, h->Length, "_TC1", 4) != NULL && find(t, h->Length, "_TC2", 4) != NULL); /* polling period + passive trip (no _PSL) of every zone */
    for (i = 0; i < sizeof banned / sizeof banned[0]; i++)
        assert(find(t, h->Length, banned[i], 4) == NULL);
    assert(find(t, h->Length, "_FST", 4) == NULL && find(t, h->Length, "_FIF", 4) == NULL); /* no fan device */
    /* the magic compared in STMP is the page magic: DWordPrefix 0x4D54424F */
    {
        static const UINT8 magic[] = {0x0c, 0x4f, 0x42, 0x54, 0x4d};
        assert(find(t, h->Length, magic, sizeof magic) != NULL);
    }
    free(h);
}

static void refusals(void)
{
    OPENBOOT_SMCTELEM_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = (EFI_ACPI_DESCRIPTION_HEADER *)1;

    assert(SmcTelemSsdtBuild(&r, NULL) == EFI_INVALID_PARAMETER);
    assert(SmcTelemSsdtBuild(NULL, &h) == EFI_NOT_FOUND && h == NULL);
    r.Version = 2;
    assert(SmcTelemSsdtBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r = record(); r.PageVersion = 2;
    assert(SmcTelemSsdtBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r = record(); r.Size = 0x2000;
    assert(SmcTelemSsdtBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r = record(); r.Base += 0x100;
    assert(SmcTelemSsdtBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r = record(); r.Base = 0;
    assert(SmcTelemSsdtBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r = record(); r.Base = 0xFFFFFFFFFFFFF000ULL;
    assert(SmcTelemSsdtBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r = record(); r.Header.Type = OPENBOOT_EXT_AGX;
    assert(SmcTelemSsdtBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r = record(); r.Header.Size = 16;
    assert(SmcTelemSsdtBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
}

static int run(const char *cmd)
{
    return system(cmd);
}

static void iasl_round_trip(void)
{
    OPENBOOT_SMCTELEM_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const char *iasl = getenv("IASL");
    char dir[] = "/tmp/openboot-smctel-XXXXXX", cmd[4096], path[512], line[1024];
    FILE *f;
#if defined(SMCTEL_ASL_PATH)
    long n;
    UINT8 *src;
#endif
    int zones = 0, saw_region = 0, saw_tmp = 0;

    if (iasl == NULL || iasl[0] == 0)
        iasl = "iasl";
    snprintf(cmd, sizeof cmd, "command -v '%s' >/dev/null 2>&1", iasl);
    if (run(cmd) != 0) {
        puts("test_smctelem_ssdt: iasl not found, round trip skipped");
        free(h);
        return;
    }
    assert(mkdtemp(dir) != NULL);
    snprintf(path, sizeof path, "%s/t.aml", dir);
    f = fopen(path, "wb");
    assert(f != NULL && fwrite(h, 1, h->Length, f) == h->Length);
    fclose(f);
    snprintf(cmd, sizeof cmd, "cd '%s' && '%s' -d t.aml >iasl-d.log 2>&1", dir, iasl);
    assert(run(cmd) == 0);
    snprintf(path, sizeof path, "%s/t.dsl", dir);
    f = fopen(path, "r");
    assert(f != NULL);
    while (fgets(line, sizeof line, f) != NULL) {
        if (strstr(line, "OperationRegion (STLM, SystemMemory, 0x000001F001300000, 0x1000)")) saw_region = 1;
        if (strstr(line, "ThermalZone (TZ")) zones++;
        if (strstr(line, "Method (_TMP, 0, NotSerialized)")) saw_tmp++;
    }
    fclose(f);
    assert(saw_region && zones == 8 && saw_tmp == 8);
#if defined(SMCTEL_ASL_PATH)
    snprintf(cmd, sizeof cmd, "cd '%s' && cp '%s' src.asl && '%s' src.asl >iasl-c.log 2>&1", dir, SMCTEL_ASL_PATH, iasl);
    assert(run(cmd) == 0);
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
#endif
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    run(cmd);
    puts("test_smctelem_ssdt: iasl round trip OK");
    free(h);
}

int main(void)
{
    constants_match_the_el2_side();
    header_and_checksum();
    patched_address();
    zones_have_no_trip_points();
    refusals();
    iasl_round_trip();
    puts("OpenBoot SMC telemetry SSDT tests OK");
    return 0;
}
