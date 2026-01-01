// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Host test for the PPTT generator (Pptt.c, OPENBOOT_ACPI_PPTT, ) and its cross-check against the real MADT generator
// (Madt.c, linked into this test): the leaf AcpiProcessorId is the MADT GICC AcpiProcessorUid, the cluster of CPU i is its MPIDR Aff1,
// and the leaves under the P cluster are exactly the CPUs to which the MADT gives ProcessorPowerEfficiencyClass 1 (build without
// OPENBOOT_MADT_FLAT_EFF_CLASS) or all class 0 (flat A/B build) with the PPTT bytes unchanged.
// Built twice by uefi/test.sh: default and -DOPENBOOT_MADT_FLAT_EFF_CLASS.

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

#define CPUS 16U
/* FNV-1a of the 532 PPTT bytes of record(), computed by an independent byte-level builder (python struct, spec layout): fixed here so the default and the flat-class build prove the same table. */
#define PPTT_GOLDEN_FNV 0x465184986cb6dc23ULL

/* The handoff the MADT generator reads: only the SMP and AIC records are looked up. */
static OPENBOOT_SMP_EXTENSION g_smp;
static OPENBOOT_AIC_EXTENSION g_aic;
static OPENBOOT_UEFI_HANDOFF g_core;
/* InstallPptt looks the CPUPERF record and the SMP record up in the handoff; a test removes either by setting these. */
static const OPENBOOT_CPUPERF_EXTENSION *g_cp;
static int g_smp_present = 1;
static VOID *g_tables[4];
static UINTN g_table_count;

CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID) { return &g_core; }
CONST VOID *EFIAPI OpenBootHandoffFindExtension(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff, IN UINT32 Type)
{
    if (Type == OPENBOOT_EXT_SMP)
        return g_smp_present ? &g_smp.Header : NULL;
    if (Type == OPENBOOT_EXT_CPUPERF)
        return g_cp ? &g_cp->Header : NULL;
    if (Type == OPENBOOT_EXT_AIC)
        return &g_aic.Header;
    return NULL;
}
VOID *EFIAPI CopyMem(VOID *Dest, CONST VOID *Src, UINTN Length) { return memmove(Dest, Src, Length); }
VOID *EFIAPI AllocateZeroPool(UINTN Size) { return calloc(1, Size); }
VOID EFIAPI FreePool(VOID *Buffer) { free(Buffer); }

static EFI_STATUS EFIAPI install_table(EFI_ACPI_TABLE_PROTOCOL *This, VOID *Buffer, UINTN Size, UINTN *Key)
{
    assert(g_table_count < 4 && Buffer != NULL && Key != NULL);
    g_tables[g_table_count] = malloc(Size);
    assert(g_tables[g_table_count] != NULL);
    memcpy(g_tables[g_table_count], Buffer, Size);
    *Key = g_table_count++;
    return EFI_SUCCESS;
}

/* The real architectural MPIDRs the started cores report (MPIDR_EL1 & 0xFFFFFF as smp.c stores them), copied from
 * uefi/tests/test_handoff_producer.c test_mpidr(): cluster = Aff1 = bits 15:8 (0, 1, 2), Aff2/Aff0 vary. */
static const UINT64 k_mpidr[CPUS] = {
    0x040000ULL, 0x040001ULL, 0x040002ULL, 0x040003ULL, 0x040004ULL, 0x040005ULL,
    0x000100ULL, 0x000101ULL, 0x000102ULL, 0x000103ULL, 0x000104ULL, 0x000105ULL,
    0x010200ULL, 0x010201ULL, 0x010202ULL, 0x010203ULL,
};

/* The T6050 16-vCPU record of (tables): CpuCluster 0 x6, 1 x6, 2 x4, cluster 2 CL_P, CeilingIndex 4. */
static OPENBOOT_CPUPERF_EXTENSION record(void)
{
    OPENBOOT_CPUPERF_EXTENSION r;
    UINT32 i;

    memset(&r, 0, sizeof r);
    r.Header.Type = OPENBOOT_EXT_CPUPERF;
    r.Header.Size = sizeof r;
    r.Version = OPENBOOT_CPUPERF_VERSION;
    r.ClusterCount = 3;
    r.CpuCount = CPUS;
    for (i = 0; i < CPUS; i++)
        r.CpuCluster[i] = (UINT8)(i < 6 ? 0 : i < 12 ? 1 : 2);
    for (i = 0; i < 3; i++) {
        r.Clusters[i].ClusterId = i;
        r.Clusters[i].L2CacheSize = i < 2 ? 8388608U : 16777216U;
        r.Clusters[i].StateCount = i < 2 ? 15 : 20;
        r.Clusters[i].StateKhz[0] = i < 2 ? 1344000U : 1308000U;
        r.Clusters[i].CeilingIndex = 4;
    }
    r.Clusters[2].Flags = OPENBOOT_CPUPERF_CL_P;
    return r;
}

static UINT32 rd32(const UINT8 *t, UINT32 off)
{
    UINT32 v;
    memcpy(&v, t + off, 4);
    return v;
}
static UINT16 rd16(const UINT8 *t, UINT32 off)
{
    UINT16 v;
    memcpy(&v, t + off, 2);
    return v;
}

static EFI_ACPI_DESCRIPTION_HEADER *build(const OPENBOOT_CPUPERF_EXTENSION *r)
{
    EFI_ACPI_DESCRIPTION_HEADER *h = NULL;

    assert(PpttBuild(r, &h) == EFI_SUCCESS && h != NULL);
    return h;
}

/* Walks the structures and returns their number; every offset in [36, Length) must be the start of a structure. */
static UINT32 walk(const UINT8 *t, UINT32 length, UINT32 *starts, UINT32 cap)
{
    UINT32 off = 36, n = 0;

    while (off < length) {
        assert(n < cap);
        assert(off + 4 <= length);
        assert(t[off] == 0 || t[off] == 1);
        assert(t[off + 1] >= 4 && off + t[off + 1] <= length);
        starts[n++] = off;
        off += t[off + 1];
    }
    assert(off == length);
    return n;
}

static void pptt_offsets(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const UINT8 *t = (const UINT8 *)h;
    UINT32 starts[64], n, i;
    static const UINT32 fixed[] = {36, 56, 84, 108, 136, 160, 188};

    assert(h->Length == 532);
    assert(!memcmp(&h->Signature, "PPTT", 4));
    assert(h->Revision == EFI_ACPI_6_5_PROCESSOR_PROPERTIES_TOPOLOGY_TABLE_REVISION && h->Revision == 3);
    assert(!memcmp(h->OemId, "OPENBT", 6));
    assert(!memcmp(&h->OemTableId, "PPTT    ", 8));
    n = walk(t, h->Length, starts, 64);
    assert(n == 7 + CPUS);
    for (i = 0; i < 7; i++)
        assert(starts[i] == fixed[i]);
    for (i = 0; i < CPUS; i++)
        assert(starts[7 + i] == 212 + 20 * i);
    /* types and lengths: package, (cache, cluster) x3, leaves */
    assert(t[36] == 0 && t[37] == 20);
    for (i = 0; i < 3; i++) {
        assert(t[56 + 52 * i] == 1 && t[57 + 52 * i] == 28);
        assert(t[84 + 52 * i] == 0 && t[85 + 52 * i] == 24);
    }
    for (i = 0; i < CPUS; i++)
        assert(t[212 + 20 * i] == 0 && t[213 + 20 * i] == 20);
    /* package: flags PhysicalPackage only, no parent, id 0, no resources */
    assert(rd32(t, 40) == 0x1 && rd32(t, 44) == 0 && rd32(t, 48) == 0 && rd32(t, 52) == 0);
    /* reserved bytes are zero everywhere */
    for (i = 0; i < n; i++)
        assert(t[starts[i] + 2] == 0 && t[starts[i] + 3] == 0);
    free(h);
}

static void pptt_leaf_parents(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const UINT8 *t = (const UINT8 *)h;
    UINT32 i;
    static const UINT32 cluster_off[3] = {84, 136, 188};

    for (i = 0; i < CPUS; i++) {
        UINT32 leaf = 212 + 20 * i;
        /* flags: AcpiProcessorIdValid | NodeIsALeaf | IdenticalImplementation = bits 1, 3, 4; not a package, not a thread */
        assert(rd32(t, leaf + 4) == 0x1A);
        assert(rd32(t, leaf + 8) == cluster_off[i < 6 ? 0 : i < 12 ? 1 : 2]);
        assert(rd32(t, leaf + 12) == i);
        assert(rd32(t, leaf + 16) == 0);
    }
    /* cluster nodes: flags 0, parent = package (36), AcpiProcessorId k, one private resource */
    for (i = 0; i < 3; i++) {
        UINT32 c = cluster_off[i];
        assert(rd32(t, c + 4) == 0 && rd32(t, c + 8) == 36 && rd32(t, c + 12) == i && rd32(t, c + 16) == 1);
    }
    free(h);
}

static void pptt_caches(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const UINT8 *t = (const UINT8 *)h;
    UINT32 i;
    static const UINT32 sizes[3] = {8388608, 8388608, 16777216};

    for (i = 0; i < 3; i++) {
        UINT32 c = 56 + 52 * i;
        /* flags: SizeValid (bit 0) | CacheTypeValid (bit 4) | CacheIdValid (bit 7) = 0x91 */
        assert(rd32(t, c + 4) == 0x91);
        assert(rd32(t, c + 8) == 0);      /* NextLevelOfCache: none, L2 is the last level described */
        assert(rd32(t, c + 12) == sizes[i]);
        assert(rd32(t, c + 16) == 0);     /* NumberOfSets, flag clear */
        assert(t[c + 20] == 0);           /* Associativity, flag clear */
        assert(t[c + 21] == 0x08);        /* Attributes: CacheType unified (2) in bits 3:2, allocation 0, write policy 0 */
        assert(rd16(t, c + 22) == 0);     /* LineSize, flag clear */
        assert(rd32(t, c + 24) == i + 1); /* CacheId 1, 2, 3 */
        /* the cluster node that follows owns exactly this cache as its one private resource */
        assert(rd32(t, c + 28 + 20) == c);
    }
    free(h);
}

static void pptt_checksum(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const UINT8 *t = (const UINT8 *)h;
    UINT8 sum = 0;
    UINT32 i;

    for (i = 0; i < h->Length; i++)
        sum = (UINT8)(sum + t[i]);
    assert(sum == 0);
    assert(h->Checksum != 0);
    free(h);
}

/* Cache size unknown (0) must not be published as a valid size. */
static void pptt_unknown_l2_size(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h;
    const UINT8 *t;

    r.Clusters[1].L2CacheSize = 0;
    h = build(&r);
    t = (const UINT8 *)h;
    assert(rd32(t, 56 + 52 + 4) == 0x90 && rd32(t, 56 + 52 + 12) == 0); /* size flag clear, id and type valid */
    assert(rd32(t, 56 + 4) == 0x91 && rd32(t, 56 + 104 + 4) == 0x91);
    free(h);
}

static void pptt_other_shapes(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h;
    const UINT8 *t;
    UINT32 i;

    /* one cluster, one CPU: 36 + 20 + 28 + 24 + 20 */
    memset(r.CpuCluster, 0, sizeof r.CpuCluster);
    r.ClusterCount = 1;
    r.CpuCount = 1;
    h = build(&r);
    t = (const UINT8 *)h;
    assert(h->Length == 36 + 20 + 28 + 24 + 20);
    assert(rd32(t, 36 + 20 + 28 + 24 + 8) == 36 + 20 + 28);
    free(h);

    /* four clusters, 18 CPUs: 36 + 20 + 4 * 52 + 18 * 20 */
    r = record();
    r.ClusterCount = 4;
    r.CpuCount = 18;
    for (i = 0; i < 18; i++)
        r.CpuCluster[i] = (UINT8)(i % 4);
    h = build(&r);
    t = (const UINT8 *)h;
    assert(h->Length == 36 + 20 + 4 * 52 + 18 * 20);
    for (i = 0; i < 18; i++) {
        UINT32 leaf = 36 + 20 + 4 * 52 + 20 * i;
        assert(rd32(t, leaf + 8) == 36 + 20 + 52 * (i % 4) + 28 && rd32(t, leaf + 12) == i);
    }
    free(h);
}

/* The record of all 18 guest CPUs (a boot without the debug core): the P cluster (cluster 2) has six leaves, AcpiProcessorId 12..17, and
 * clusters 0 and 1 keep their six; 36 + 20 + 3 * 52 + 18 * 20. */
static void pptt_18_p_cluster_six_leaves(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h;
    const UINT8 *t;
    UINT32 i, per_cluster[3] = {0, 0, 0};

    r.CpuCount = 18;
    for (i = 0; i < 18; i++)
        r.CpuCluster[i] = (UINT8)(i < 6 ? 0 : i < 12 ? 1 : 2);
    h = build(&r);
    t = (const UINT8 *)h;
    assert(h->Length == 36 + 20 + 3 * 52 + 18 * 20);
    for (i = 0; i < 18; i++) {
        UINT32 leaf = 36 + 20 + 3 * 52 + 20 * i;
        UINT32 parent = rd32(t, leaf + 8);
        UINT32 cl = i < 6 ? 0 : i < 12 ? 1 : 2;

        assert(t[leaf] == 0 && rd32(t, leaf + 12) == i);                  /* a processor node, AcpiProcessorId = index */
        assert(parent == 36 + 20 + 52 * cl + 28);                         /* the cluster node of its cluster */
        per_cluster[cl]++;
    }
    assert(per_cluster[0] == 6 && per_cluster[1] == 6 && per_cluster[2] == 6);
    for (i = 12; i < 18; i++)                                             /* cpu12..17 hang under cluster 2, nothing else does */
        assert(rd32(t, 36 + 20 + 3 * 52 + 20 * i + 8) == 36 + 20 + 52 * 2 + 28);
    free(h);
}

static void pptt_refuses_bad(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = (void *)1;

    assert(PpttBuild(NULL, &h) == EFI_INVALID_PARAMETER && h == NULL);
    assert(PpttBuild(&r, NULL) == EFI_INVALID_PARAMETER);
    r.CpuCount = 0;
    h = (void *)1;
    assert(PpttBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r.CpuCount = 19;
    h = (void *)1;
    assert(PpttBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r = record();
    r.ClusterCount = 0;
    h = (void *)1;
    assert(PpttBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r.ClusterCount = 5;
    h = (void *)1;
    assert(PpttBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
    r = record();
    r.CpuCluster[15] = 3; /* >= ClusterCount: would give a parent offset that is no node */
    h = (void *)1;
    assert(PpttBuild(&r, &h) == EFI_INVALID_PARAMETER && h == NULL);
}

static UINT64 fnv1a(const UINT8 *t, UINT32 n)
{
    UINT64 h = 0xcbf29ce484222325ULL;
    UINT32 i;

    for (i = 0; i < n; i++)
        h = (h ^ t[i]) * 0x100000001b3ULL;
    return h;
}

/* The MADT (real Madt.c, with and without OPENBOOT_MADT_FLAT_EFF_CLASS) against the PPTT of the same record. */
static void pptt_madt_consistent(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h = build(&r);
    const UINT8 *p = (const UINT8 *)h;
    static EFI_ACPI_TABLE_PROTOCOL acpi;
    const EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER *madt;
    const UINT8 *cur, *end;
    UINT32 gicc = 0, i, class1_mask = 0, p_leaf_mask = 0;

    memset(&g_core, 0, sizeof g_core);
    memset(&g_smp, 0, sizeof g_smp);
    memset(&g_aic, 0, sizeof g_aic);
    g_smp.Header.Type = OPENBOOT_EXT_SMP;
    g_smp.Header.Size = sizeof g_smp;
    g_smp.CpuCount = CPUS;
    for (i = 0; i < CPUS; i++)
        g_smp.Cpus[i].Mpidr = k_mpidr[i];
    g_aic.Header.Type = OPENBOOT_EXT_AIC;
    g_aic.Header.Size = sizeof g_aic;
    g_aic.ClusterCount = 3;
    g_aic.VectorCount = 18;
    acpi.InstallAcpiTable = install_table;
    g_table_count = 0;
    assert(InstallMadt(&acpi) == EFI_SUCCESS && g_table_count == 1);
    madt = g_tables[0];
    cur = (const UINT8 *)(madt + 1);
    end = (const UINT8 *)madt + madt->Header.Length;
    while (cur < end && cur[0] == EFI_ACPI_6_5_GIC) {
        const EFI_ACPI_6_5_GIC_STRUCTURE *g = (const void *)cur;
        UINT32 uid = g->AcpiProcessorUid, leaf, parent, k;

        assert(uid < CPUS && uid == gicc);
        /* the PPTT leaf with AcpiProcessorId == uid */
        leaf = 212 + 20 * uid;
        assert(p[leaf] == 0 && rd32(p, leaf + 12) == uid && (rd32(p, leaf + 4) & 0x2));
        parent = rd32(p, leaf + 8);
        assert(parent >= 84 && (parent - 84) % 52 == 0);
        k = (parent - 84) / 52;
        /* assertion over the fixtures only: the fixture MPIDR Aff1 equals the fixture CpuCluster (the hardware relation is INFERRED, see Pptt.c);
         * this shows Pptt.c and Madt.c agree when that already holds */
        assert(((g->MPIDR >> 8) & 0xff) == k);
        assert(r.CpuCluster[uid] == k);
        if (g->ProcessorPowerEfficiencyClass == 1)
            class1_mask |= 1U << uid;
        if (r.Clusters[k].Flags & OPENBOOT_CPUPERF_CL_P)
            p_leaf_mask |= 1U << uid;
        gicc++;
        cur += g->Length;
    }
    assert(gicc == CPUS);
    assert(p_leaf_mask == 0xF000U); /* CPUs 12-15 sit under the P cluster */
#if defined(OPENBOOT_MADT_FLAT_EFF_CLASS)
    assert(class1_mask == 0);       /* A/B build: every GICC class 0 ... */
#else
    assert(class1_mask == p_leaf_mask); /* default: class 1 exactly on the P-cluster leaves */
#endif
    /* ... and the PPTT bytes are the same in both builds (golden hash of the 532 bytes, equal in the default and the flat test). */
    assert(h->Length == 532);
    assert(fnv1a(p, h->Length) == PPTT_GOLDEN_FNV);
    free(g_tables[0]);
    free(h);
}

static void set_smp(void)
{
    UINT32 i;

    memset(&g_smp, 0, sizeof g_smp);
    g_smp.Header.Type = OPENBOOT_EXT_SMP;
    g_smp.Header.Size = sizeof g_smp;
    g_smp.CpuCount = CPUS;
    for (i = 0; i < CPUS; i++)
        g_smp.Cpus[i].Mpidr = k_mpidr[i];
    g_smp_present = 1;
}

/* InstallPptt (final-review S-5, T18 review S1/S2): installs the PPTT when the record and the SMP MPIDRs agree on every CPU's cluster
 * (record CpuCluster[i] == MPIDR Aff1), and installs nothing, returning EFI_SUCCESS so the boot goes on, when they do not or when
 * a record is missing. */
static UINT32 install_count(OPENBOOT_CPUPERF_EXTENSION *r)
{
    static EFI_ACPI_TABLE_PROTOCOL acpi;
    UINT32 n;

    acpi.InstallAcpiTable = install_table;
    g_table_count = 0;
    g_cp = r;
    assert(InstallPptt(&acpi) == EFI_SUCCESS);
    g_cp = NULL;
    n = (UINT32)g_table_count;
    while (g_table_count > 0)
        free(g_tables[--g_table_count]);
    return n;
}

static void pptt_install_cross_check(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    UINT32 i;

    set_smp();
    assert(install_count(&r) == 1);                      /* consistent: installed */
    assert(install_count(NULL) == 0);                    /* no record: no table, EFI_SUCCESS */
    /* Aff0 and Aff2 are free; only Aff1 is the cluster: every CPU, one at a time, moved to a neighbouring cluster */
    for (i = 0; i < CPUS; i++) {
        set_smp();
        g_smp.Cpus[i].Mpidr ^= 0x100ULL;                 /* Aff1 0<->1, 2<->3 */
        assert(install_count(&r) == 0);
        set_smp();
        g_smp.Cpus[i].Mpidr = (g_smp.Cpus[i].Mpidr & ~0xff00ULL) | (UINT64)((r.CpuCluster[i] + 1) << 8);
        assert(install_count(&r) == 0);
    }
    set_smp();
    g_smp.Cpus[0].Mpidr |= 0x8000ULL;                    /* Aff1 0x80: the whole byte is compared, not its low 7 bits */
    assert(install_count(&r) == 0);
    set_smp();
    for (i = 0; i < CPUS; i++)
        g_smp.Cpus[i].Mpidr |= 0xAB0000ULL | (0x7ULL << 24);   /* Aff2 and the bits above Aff1 do not matter */
    assert(install_count(&r) == 1);
    /* a record whose clusters are in another order than Aff1 (T16: ADT cluster-id != Aff1): refused as a whole */
    set_smp();
    for (i = 0; i < CPUS; i++)
        r.CpuCluster[i] = (UINT8)(2 - (i < 6 ? 0 : i < 12 ? 1 : 2));
    assert(install_count(&r) == 0);
    r = record();
    /* no SMP record, or fewer SMP CPUs than the record has */
    set_smp();
    g_smp_present = 0;
    assert(install_count(&r) == 0);
    set_smp();
    g_smp.CpuCount = CPUS - 1;
    assert(install_count(&r) == 0);
    set_smp();
    g_smp.CpuCount = 18;                                 /* more SMP CPUs than the record: the extra ones are not described */
    assert(install_count(&r) == 1);
    /* a record with fewer CPUs than SMP (a partial guest set) is checked for its own CPUs only */
    r.CpuCount = 8;
    for (i = 0; i < 8; i++)
        r.CpuCluster[i] = (UINT8)(i < 6 ? 0 : 1);
    r.ClusterCount = 2;
    assert(install_count(&r) == 1);
    r.CpuCluster[7] = 0;
    assert(install_count(&r) == 0);
    set_smp();
}

/* T18 review N1: a cluster that no CPU references still gets its cache and cluster node. */
static void pptt_empty_cluster(void)
{
    OPENBOOT_CPUPERF_EXTENSION r = record();
    EFI_ACPI_DESCRIPTION_HEADER *h;
    const UINT8 *t;
    UINT32 i;

    for (i = 6; i < 12; i++)
        r.CpuCluster[i] = 0;                             /* cluster 1 has no CPU */
    h = build(&r);
    t = (const UINT8 *)h;
    assert(h->Length == 532);                            /* 3 cluster nodes are still emitted */
    assert(rd32(t, 136 + 12) == 1 && rd32(t, 136 + 16) == 1 && rd32(t, 136 + 20) == 108);
    for (i = 0; i < 12; i++)
        assert(rd32(t, 212 + 20 * i + 8) == 84);
    free(h);
}

int main(void)
{
    pptt_offsets();
    pptt_leaf_parents();
    pptt_caches();
    pptt_checksum();
    pptt_unknown_l2_size();
    pptt_other_shapes();
    pptt_refuses_bad();
    pptt_18_p_cluster_six_leaves();
    pptt_madt_consistent();
    pptt_empty_cluster();
    pptt_install_cross_check();
    puts("OpenBoot PPTT tests OK");
    return 0;
}
