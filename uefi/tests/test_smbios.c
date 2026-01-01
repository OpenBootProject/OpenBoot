// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Host test for the SMBIOS Type 4 / Type 7 builders of OpenBootSmbiosDxe: every byte that decides the speed and name Windows shows.

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../OpenBootPkg/Drivers/OpenBootSmbiosDxe/OpenBootSmbiosDxe.h"

VOID *EFIAPI ZeroMem(VOID *Buffer, UINTN Length) { return memset(Buffer, 0, Length); }
VOID *EFIAPI CopyMem(VOID *Dest, CONST VOID *Src, UINTN Length) { return memmove(Dest, Src, Length); }

/* What stage 1 publishes on the M5 Pro at boot: 16 vCPUs in clusters of 6, 6 and 4 at 2652, 1344 and 1308 MHz. */
static OPENBOOT_CPUSPEED_EXTENSION good(void)
{
    OPENBOOT_CPUSPEED_EXTENSION e;
    static const unsigned cpus[3] = {6, 6, 4}, mhz[3] = {2652, 1344, 1308}, top[3] = {4380, 4380, 4608};

    memset(&e, 0, sizeof(e));
    e.Header.Type = OPENBOOT_EXT_CPUSPEED;
    e.Header.Size = sizeof(e);
    e.Version = OPENBOOT_CPUSPEED_VERSION;
    e.ClusterCount = 3;
    e.CpuCount = 16;
    for (unsigned i = 0; i < 16; i++)
        e.CpuCluster[i] = i < 6 ? 0 : i < 12 ? 1 : 2;
    strcpy((char *)e.Name, "Apple M5 Pro");
    for (unsigned c = 0; c < 3; c++) {
        e.Clusters[c].ClusterId = c;
        e.Clusters[c].Flags = OPENBOOT_CPUSPEED_CL_BOOT | OPENBOOT_CPUSPEED_CL_TABLE;
        e.Clusters[c].CpuCount = cpus[c];
        e.Clusters[c].L2CacheSize = c == 2 ? 0x1000000 : 0x800000;
        e.Clusters[c].BootMhz = mhz[c];
        e.Clusters[c].MaxMhz = top[c];
    }
    return e;
}

/* The i-th string (1-based) of a built structure, NULL past the table. Also asserts the double NUL ends the buffer. */
static const char *string_at(const UINT8 *buf, UINTN len, unsigned index)
{
    const UINT8 *p = buf + ((const SMBIOS_STRUCTURE *)buf)->Length;
    unsigned n = 1;

    assert(buf[len - 1] == 0 && buf[len - 2] == 0);
    while (*p) {
        if (n == index)
            return (const char *)p;
        p += strlen((const char *)p) + 1;
        n++;
    }
    return NULL;
}

/* ONE Type 4 for the package: 16 cores, Max Speed = the fastest cluster's table top (4608), Current Speed = the boot cluster's reading. */
static void processor_is_one_package_with_the_table_max_and_the_boot_cluster_speed(void)
{
    OPENBOOT_CPUSPEED_EXTENSION e = good();
    UINT8 buf[OPENBOOT_SMBIOS_MAX_STRUCTURE];
    static const unsigned boot_mhz[3] = {2652, 1344, 1308};

    for (unsigned boot = 0; boot < 3; boot++) {
        UINTN len = OpenBootSmbiosBuildProcessor(buf, sizeof(buf), &e, boot, 0x40 + boot);
        const SMBIOS_TABLE_TYPE4 *t = (const void *)buf;

        assert(len != 0);
        assert(t->Hdr.Type == 4 && t->Hdr.Length == sizeof(*t));
        assert(t->ProcessorType == CentralProcessor && t->ProcessorFamily == 0xFE && t->ProcessorFamily2 == 0x101);
        assert(t->MaxSpeed == 4608);                    /* the fastest cluster's table top, whichever cluster booted */
        assert(t->CurrentSpeed == boot_mhz[boot]);      /* the boot CPU's cluster at launch */
        assert(t->CoreCount == 16 && t->EnabledCoreCount == 16 && t->ThreadCount == 16);
        assert(t->CoreCount2 == 16 && t->EnabledCoreCount2 == 16 && t->ThreadCount2 == 16 && t->ThreadEnabled == 16);
        assert(t->Status == 0x41 && t->ProcessorUpgrade == ProcessorUpgradeNone);
        assert(t->L1CacheHandle == 0xFFFF && t->L3CacheHandle == 0xFFFF && t->L2CacheHandle == 0x40 + boot);
        assert(t->ExternalClock == 0);
        assert(t->SerialNumber == 0 && t->AssetTag == 0 && t->PartNumber == 0 && t->SocketType == 0);
        assert(t->ProcessorCharacteristics == (BIT2 | BIT3));
        assert(t->Socket == 1 && t->ProcessorManufacturer == 2 && t->ProcessorVersion == 3);
        assert(strcmp(string_at(buf, len, 1), "CPU") == 0);
        assert(strcmp(string_at(buf, len, 2), "Apple Inc.") == 0);
        assert(strcmp(string_at(buf, len, 3), "Apple M5 Pro") == 0); /* what Windows shows as the CPU name */
        assert(string_at(buf, len, 4) == NULL);
    }
}

static void processor_speeds_are_zero_when_unknown(void)
{
    OPENBOOT_CPUSPEED_EXTENSION e = good();
    UINT8 buf[OPENBOOT_SMBIOS_MAX_STRUCTURE];
    const SMBIOS_TABLE_TYPE4 *t = (const void *)buf;

    /* the boot cluster's reading unknown: Current 0, Max still the table top */
    e.Clusters[1].Flags = OPENBOOT_CPUSPEED_CL_TABLE;
    e.Clusters[1].BootMhz = 0;
    assert(OpenBootSmbiosBuildProcessor(buf, sizeof(buf), &e, 1, 0x41) != 0);
    assert(t->CurrentSpeed == 0 && t->MaxSpeed == 4608);
    assert(OpenBootSmbiosBuildProcessor(buf, sizeof(buf), &e, 0, 0x40) != 0);
    assert(t->CurrentSpeed == 2652);  /* another cluster's reading is not borrowed for the boot cluster, and vice versa */
    /* the fastest cluster's table unknown: Max is the best known one, no guess */
    e = good();
    e.Clusters[2].Flags = 0;
    e.Clusters[2].MaxMhz = 0;
    e.Clusters[2].BootMhz = 0;
    assert(OpenBootSmbiosBuildProcessor(buf, sizeof(buf), &e, 0, 0x40) != 0);
    assert(t->MaxSpeed == 4380);
    /* no table anywhere: both unknown */
    for (unsigned c = 0; c < 3; c++) {
        e.Clusters[c].Flags = 0;
        e.Clusters[c].MaxMhz = e.Clusters[c].BootMhz = 0;
    }
    assert(OpenBootSmbiosBuildProcessor(buf, sizeof(buf), &e, 0, 0x40) != 0);
    assert(t->MaxSpeed == 0 && t->CurrentSpeed == 0);
}

static void processor_counts_follow_the_record(void)
{
    OPENBOOT_CPUSPEED_EXTENSION e = good();
    UINT8 buf[OPENBOOT_SMBIOS_MAX_STRUCTURE];
    const SMBIOS_TABLE_TYPE4 *t = (const void *)buf;

    e.Clusters[0].CpuCount = 1; e.Clusters[1].CpuCount = 0; e.Clusters[2].CpuCount = 0;
    assert(OpenBootSmbiosBuildProcessor(buf, sizeof(buf), &e, 0, 0x40) != 0);
    assert(t->CoreCount == 1 && t->CoreCount2 == 1 && t->ProcessorCharacteristics == BIT2); /* single core: no multi-core bit */
    e.Clusters[0].CpuCount = 300;   /* more than the one-byte fields hold: 0xFF, the Count2 words carry the number */
    assert(OpenBootSmbiosBuildProcessor(buf, sizeof(buf), &e, 0, 0x40) != 0);
    assert(t->CoreCount == 0xFF && t->EnabledCoreCount == 0xFF && t->ThreadCount == 0xFF);
    assert(t->CoreCount2 == 300 && t->EnabledCoreCount2 == 300 && t->ThreadCount2 == 300);
}

static void processor_refuses_what_it_cannot_describe(void)
{
    OPENBOOT_CPUSPEED_EXTENSION e = good();
    UINT8 buf[OPENBOOT_SMBIOS_MAX_STRUCTURE];

    assert(OpenBootSmbiosBuildProcessor(buf, sizeof(buf), NULL, 0, 0x40) == 0);
    assert(OpenBootSmbiosBuildProcessor(buf, sizeof(buf), &e, 3, 0x40) == 0);   /* boot cluster past ClusterCount */
    e.Clusters[0].CpuCount = e.Clusters[1].CpuCount = e.Clusters[2].CpuCount = 0;
    assert(OpenBootSmbiosBuildProcessor(buf, sizeof(buf), &e, 0, 0x40) == 0);   /* no vCPUs at all */
    e = good();
    e.Name[0] = 0;
    assert(OpenBootSmbiosBuildProcessor(buf, sizeof(buf), &e, 0, 0x40) == 0);   /* no name */
    e = good();
    e.Name[3] = 0x80;
    assert(OpenBootSmbiosBuildProcessor(buf, sizeof(buf), &e, 0, 0x40) == 0);   /* not ASCII */
    e = good();
    memset(e.Name, 'A', sizeof(e.Name));
    assert(OpenBootSmbiosBuildProcessor(buf, sizeof(buf), &e, 0, 0x40) == 0);   /* no NUL */
    e = good();
    assert(OpenBootSmbiosBuildProcessor(buf, 60, &e, 0, 0x40) == 0);           /* the formatted area does not fit */
    assert(OpenBootSmbiosBuildProcessor(buf, sizeof(SMBIOS_TABLE_TYPE4) + 20, &e, 0, 0x40) == 0); /* the strings do not fit */
}

static void cache_publishes_the_l2_of_each_cluster(void)
{
    OPENBOOT_CPUSPEED_EXTENSION e = good();
    UINT8 buf[OPENBOOT_SMBIOS_MAX_STRUCTURE];
    static const unsigned kb[3] = {8192, 8192, 16384};

    for (unsigned c = 0; c < 3; c++) {
        UINTN len = OpenBootSmbiosBuildCache(buf, sizeof(buf), &e, c);
        const SMBIOS_TABLE_TYPE7 *t = (const void *)buf;

        assert(len != 0 && t->Hdr.Type == 7 && t->Hdr.Length == sizeof(*t));
        assert(t->MaximumCacheSize.Size == kb[c] && t->MaximumCacheSize.Granularity64K == 0);
        assert(t->InstalledSize.Size == kb[c] && t->InstalledSize.Granularity64K == 0);
        assert(t->MaximumCacheSize2.Size == kb[c] && t->InstalledSize2.Size == kb[c]);
        assert(t->CacheConfiguration == (1 | 0x80 | (3 << 8)));  /* level 2, enabled, mode unknown */
        assert(t->SystemCacheType == CacheTypeUnified && t->Associativity == CacheAssociativityUnknown);
        assert(t->ErrorCorrectionType == CacheErrorUnknown && t->CacheSpeed == 0);
        assert(t->SupportedSRAMType.Unknown == 1 && t->CurrentSRAMType.Unknown == 1);
        assert(strncmp(string_at(buf, len, 1), "L2 cluster ", 11) == 0 && string_at(buf, len, 1)[11] == '0' + (char)c);
        assert(string_at(buf, len, 2) == NULL);
    }
}

static void cache_above_32_mib_uses_64_kib_units(void)
{
    OPENBOOT_CPUSPEED_EXTENSION e = good();
    UINT8 buf[OPENBOOT_SMBIOS_MAX_STRUCTURE];
    const SMBIOS_TABLE_TYPE7 *t = (const void *)buf;

    e.Clusters[0].L2CacheSize = 64u * 1024 * 1024;
    assert(OpenBootSmbiosBuildCache(buf, sizeof(buf), &e, 0) != 0);
    assert(t->MaximumCacheSize.Granularity64K == 1 && t->MaximumCacheSize.Size == 1024);
    assert(t->MaximumCacheSize2.Granularity64K == 1 && t->MaximumCacheSize2.Size == 1024);
}

static void cache_refuses_what_it_cannot_describe(void)
{
    OPENBOOT_CPUSPEED_EXTENSION e = good();
    UINT8 buf[OPENBOOT_SMBIOS_MAX_STRUCTURE];

    assert(OpenBootSmbiosBuildCache(buf, sizeof(buf), NULL, 0) == 0);
    assert(OpenBootSmbiosBuildCache(buf, sizeof(buf), &e, 3) == 0);
    e.Clusters[1].L2CacheSize = 0;
    assert(OpenBootSmbiosBuildCache(buf, sizeof(buf), &e, 1) == 0);
    e = good();
    assert(OpenBootSmbiosBuildCache(buf, sizeof(SMBIOS_TABLE_TYPE7), &e, 0) == 0);
    assert(OpenBootSmbiosBuildCache(buf, sizeof(SMBIOS_TABLE_TYPE7) + 8, &e, 0) == 0);
}

int main(void)
{
    processor_is_one_package_with_the_table_max_and_the_boot_cluster_speed();
    processor_speeds_are_zero_when_unknown();
    processor_counts_follow_the_record();
    processor_refuses_what_it_cannot_describe();
    cache_publishes_the_l2_of_each_cluster();
    cache_above_32_mib_uses_64_kib_units();
    cache_refuses_what_it_cannot_describe();
    puts("OpenBoot SMBIOS tests OK");
    return 0;
}
