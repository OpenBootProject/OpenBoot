// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Host test for the \_SB._OSC SSDT (CpusOscSsdtBuild in CpuSsdt.c, OPENBOOT_ACPI_CPPC): header and checksum, the patched OperationRegion
// address (CppcBase + 0xFC0, the QWORD that follows the QWordPrefix of OperationRegion OSCM), the ToUUID byte order, that a different
// window base changes only that QWORD, the refusals, and, when iasl is available (IASL env or PATH), that the blob decompiles to the
// expected _OSC and that CpusOsc.asl still compiles to the same bytes as the blob. Built with -DOPENBOOT_ACPI_CPPC by uefi/test.sh;
// -DOSC_ASL_PATH="<CpusOsc.asl>" names the ASL source.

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
#include "CpuSsdt.h"

#define CPUS 16U
#define CPPC_BASE 0x1F001200000ULL

static OPENBOOT_CPUPERF_EXTENSION record(void)
{
    OPENBOOT_CPUPERF_EXTENSION r;
    UINT32 i, s;

    memset(&r, 0, sizeof r);
    r.Header.Type = OPENBOOT_EXT_CPUPERF;
    r.Header.Size = sizeof r;
    r.Version = OPENBOOT_CPUPERF_VERSION;
    r.ClusterCount = 1;
    r.CpuCount = CPUS;
    r.Clusters[0].StateCount = 5;
    for (s = 0; s < 5; s++)
        r.Clusters[0].StateKhz[s] = 1344000U + 100000U * s;
    r.Clusters[0].CeilingIndex = 4;
    for (i = 0; i < CPUS; i++)
        r.CpuCluster[i] = 0;
    r.Flags |= OPENBOOT_CPUPERF_CPPC_VALID;
    r.CppcBase = CPPC_BASE;
    r.CppcSize = 0x1000;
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

static EFI_ACPI_DESCRIPTION_HEADER *build(const OPENBOOT_CPUPERF_EXTENSION *r)
{
    EFI_ACPI_DESCRIPTION_HEADER *h = NULL;

    assert(CpusOscSsdtBuild(r, &h) == EFI_SUCCESS && h != NULL);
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

static void header_and_checksum(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const UINT8 *t = (const UINT8 *)h;
    UINT32 sum = 0, i;

    assert(!memcmp(&h->Signature, "SSDT", 4) && h->Revision == 2);
    assert(!memcmp(h->OemId, "OPENBT", 6) && !memcmp(&h->OemTableId, "OSC     ", 8));
    assert(h->Length > sizeof *h && h->Length < 1024);
    for (i = 0; i < h->Length; i++)
        sum += t[i];
    assert((UINT8)sum == 0);
    free(h);
}

/* OperationRegion OSCM is 5B 80 "OSCM" 00 (SystemMemory) 0E <QWORD address> 0A 10 (length 0x10) */
static void patched_address(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r), *h2;
    const UINT8 *t = (const UINT8 *)h, *op;
    static const UINT8 pre[] = {0x5b, 0x80, 'O', 'S', 'C', 'M', 0x00, 0x0e};
    UINT32 i, diff = 0;
    UINT8 sum2 = 0;

    op = find(t, h->Length, pre, sizeof pre);
    assert(op != NULL);
    assert((UINTN)(op - t) + sizeof pre == CPUS_OSC_ADDR_OFFSET);                 /* the constant is the byte after the prefix */
    assert(rd64(t + CPUS_OSC_ADDR_OFFSET) == CPPC_BASE + CPUS_OSC_TRACE_OFFSET);
    assert(t[CPUS_OSC_ADDR_OFFSET + 8] == 0x0a && t[CPUS_OSC_ADDR_OFFSET + 9] == CPUS_OSC_TRACE_SIZE);
    /* the trace words lie past the 16 CPU blocks and inside the window */
    assert(CPUS_OSC_TRACE_OFFSET >= (CPUS_CPPC_STRIDE * CPUS_CPPC_MAX_CPUS) && CPUS_OSC_TRACE_OFFSET + CPUS_OSC_TRACE_SIZE <= r.CppcSize);

    r.CppcBase = 0x2A000400000ULL;                                                 /* another window base: only the QWORD and the checksum move */
    h2 = build(&r);
    assert(h2->Length == h->Length);
    assert(rd64((const UINT8 *)h2 + CPUS_OSC_ADDR_OFFSET) == 0x2A000400000ULL + CPUS_OSC_TRACE_OFFSET);
    for (i = 0; i < h->Length; i++) {
        if (((const UINT8 *)h)[i] != ((const UINT8 *)h2)[i] && i != 9)
            diff++;
        sum2 += ((const UINT8 *)h2)[i];
    }
    assert(diff <= 8 && sum2 == 0);
    free(h);
    free(h2);
}

/* ToUUID is the mixed-endian byte string 6E B0 11 08 27 4A F9 44 8D 60 3C BB C2 2E 7B 48, once, behind the buffer-compare in _OSC */
static void uuid_byte_order(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    static const UINT8 uuid[16] = {0x6e, 0xb0, 0x11, 0x08, 0x27, 0x4a, 0xf9, 0x44, 0x8d, 0x60, 0x3c, 0xbb, 0xc2, 0x2e, 0x7b, 0x48};
    const UINT8 *t = (const UINT8 *)h, *u = find(t, h->Length, uuid, 16);

    assert(u != NULL && find(u + 1, h->Length - (UINTN)(u + 1 - t), uuid, 16) == NULL);
    assert(find(t, h->Length, "_OSC\x04", 5) != NULL);                              /* Method (_OSC, 4, NotSerialized) */
    free(h);
}

/* masks: 0x4060 is the only support mask in the table, 0xFFFFFFE1 the DWORD1 clear mask */
static void masks_present(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const UINT8 *t = (const UINT8 *)h;
    static const UINT8 m_support[] = {0x0b, 0x60, 0x40};                            /* WordPrefix 0x4060 */
    static const UINT8 m_clear[] = {0x0c, 0xe1, 0xff, 0xff, 0xff};                  /* DWordPrefix 0xFFFFFFE1 */

    assert(find(t, h->Length, m_support, sizeof m_support) != NULL);
    assert(find(t, h->Length, m_clear, sizeof m_clear) != NULL);
    free(h);
}

static void refusals(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = (EFI_ACPI_DESCRIPTION_HEADER *)1;

    assert(CpusOscSsdtBuild(&r, NULL) == EFI_INVALID_PARAMETER);
    assert(CpusOscSsdtBuild(NULL, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r.Flags = 0;                                                                    /* no CPPC_VALID: no window, no _OSC */
    h = (EFI_ACPI_DESCRIPTION_HEADER *)1;
    assert(CpusOscSsdtBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r = record();
    r.CppcSize = 0x400;                                                             /* describable CPU blocks, but no room for the trace words */
    assert(CpusOscSsdtBuild(&r, &h) == EFI_UNSUPPORTED && h == NULL);
    r.CppcSize = CPUS_OSC_TRACE_OFFSET + CPUS_OSC_TRACE_SIZE - 1;
    assert(CpusOscSsdtBuild(&r, &h) == EFI_UNSUPPORTED && h == NULL);
    r.CppcSize = CPUS_OSC_TRACE_OFFSET + CPUS_OSC_TRACE_SIZE;                       /* exactly enough */
    h = build(&r);
    free(h);
    r = record();
    r.CppcBase += 4;                                                                /* misaligned base: the _CPC objects refuse it, so does _OSC */
    assert(CpusOscSsdtBuild(&r, &h) == EFI_UNSUPPORTED && h == NULL);
    r = record();
    r.CpuCount = 18;                                                                /* all 18 guest CPUs: the EL2 model serves them */
    h = build(&r);
    free(h);
    r.CpuCount = 19;                                                                /* more CPUs than the EL2 model serves */
    assert(CpusOscSsdtBuild(&r, &h) == EFI_UNSUPPORTED && h == NULL);
}

static int run(const char *cmd)
{
    return system(cmd);
}

/* Optional: needs iasl (IASL env, else PATH). The blob must decompile to the _OSC of CpusOsc.asl and equal its compiled body. */
static void iasl_round_trip(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const char *iasl = getenv("IASL");
    char dir[] = "/tmp/openboot-osc-XXXXXX", cmd[4096], path[512], line[1024];
    FILE *f;
#if defined(OSC_ASL_PATH)
    long n;
    UINT8 *src;
#endif
    int saw_region = 0, saw_uuid = 0, saw_mask = 0, saw_osc = 0;

    if (iasl == NULL || iasl[0] == 0)
        iasl = "iasl";
    snprintf(cmd, sizeof cmd, "command -v '%s' >/dev/null 2>&1", iasl);
    if (run(cmd) != 0) {
        puts("test_cppc_osc: iasl not found, round trip skipped");
        free(h);
        return;
    }
    assert(mkdtemp(dir) != NULL);
    snprintf(path, sizeof path, "%s/osc.aml", dir);
    f = fopen(path, "wb");
    assert(f != NULL && fwrite(h, 1, h->Length, f) == h->Length);
    fclose(f);
    snprintf(cmd, sizeof cmd, "cd '%s' && '%s' -d osc.aml >iasl-d.log 2>&1", dir, iasl);
    assert(run(cmd) == 0);
    snprintf(path, sizeof path, "%s/osc.dsl", dir);
    f = fopen(path, "r");
    assert(f != NULL);
    while (fgets(line, sizeof line, f) != NULL) {
        if (strstr(line, "OperationRegion (OSCM, SystemMemory, 0x000001F001200FC0, 0x10)")) saw_region = 1;
        if (strstr(line, "ToUUID (\"0811b06e-4a27-44f9-8d60-3cbbc22e7b48\"")) saw_uuid = 1;
        if (strstr(line, "(CDW2 & 0x4060)")) saw_mask = 1;
        if (strstr(line, "Method (_OSC, 4, NotSerialized)")) saw_osc = 1;
    }
    fclose(f);
    assert(saw_region && saw_uuid && saw_mask && saw_osc);
#if defined(OSC_ASL_PATH)
    snprintf(cmd, sizeof cmd, "cd '%s' && cp '%s' src.asl && '%s' src.asl >iasl-c.log 2>&1", dir, OSC_ASL_PATH, iasl);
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
    /* same length and same bytes from the body on (the header's compiler revision and checksum belong to the iasl version) */
    assert((UINT32)n == h->Length && !memcmp(src + 36, (const UINT8 *)h + 36, h->Length - 36));
    free(src);
#endif
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    run(cmd);
    puts("test_cppc_osc: iasl round trip OK");
    free(h);
}

int main(void)
{
    header_and_checksum();
    patched_address();
    uuid_byte_order();
    masks_present();
    refusals();
    iasl_round_trip();
    puts("OpenBoot CPPC OSC SSDT tests OK");
    return 0;
}
