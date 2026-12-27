// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Host test for the flag-gated MADT generator (OPENBOOT_ACPI_MADT).
// Compiled with the flag on: verifies the table describes the virtual-GIC
// emulator window (never AIC MMIO relabeled as GIC). The flag-off case is
// covered by test_acpi.c, which requires the absence of MADT/GTDT/DBG2.

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <PiDxe.h>
#include <IndustryStandard/Acpi65.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/AcpiTable.h>

/* The default is the EL2 synthetic window (Madt.c), host-validated by tests/dbg_host/check_agx_vgic_ipa.sh. */
#ifndef EXPECT_GICD_BASE
#define EXPECT_GICD_BASE 0x1F000000000ULL
#endif
#ifndef EXPECT_GICR_BASE
#define EXPECT_GICR_BASE 0x1F000010000ULL
#endif

EFI_BOOT_SERVICES *gBS;
EFI_GUID gEfiAcpiTableProtocolGuid;

typedef struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_SMP_EXTENSION Smp;
    OPENBOOT_AIC_EXTENSION Aic;
    OPENBOOT_VXHCI_EXTENSION Vx; // present only when TotalSize covers it
    OPENBOOT_VANS_EXTENSION Vans; // likewise, after Vx
    OPENBOOT_USBPT_EXTENSION Pt[3]; // likewise, after Vans: the MTP pair around a record of a Kind nobody consumes
    OPENBOOT_AGX_EXTENSION Agx; // likewise, after Pt: the last record of this fixture
} HANDOFF_FIXTURE;
#define OFFSET_OF_HANDOFF(Field)  ((UINT32)((UINTN)&((HANDOFF_FIXTURE *)0)->Field))
static HANDOFF_FIXTURE handoff;
static VOID *tables[8];
static UINTN table_count;
static EFI_ACPI_TABLE_PROTOCOL acpi;

/* The SSDT builder is Ssdt.c's (test_ssdt.c); here only the call that OpenBootAcpiDxe makes is observed. */
static UINTN ssdt_calls;
static OPENBOOT_VXHCI_EXTENSION ssdt_seen;
static UINTN vans_calls;
static OPENBOOT_VANS_EXTENSION vans_seen;
EFI_STATUS EFIAPI InstallVansSsdt(IN EFI_ACPI_TABLE_PROTOCOL *Acpi, IN CONST OPENBOOT_VANS_EXTENSION *Vans)
{
    assert(Acpi == &acpi && Vans != NULL);
    vans_calls++;
    vans_seen = *Vans;
    return EFI_SUCCESS;
}
static UINTN native_calls;
static OPENBOOT_NVME_EXTENSION native_seen;
EFI_STATUS EFIAPI InstallNativeAnsSsdt(IN EFI_ACPI_TABLE_PROTOCOL *Acpi, IN CONST OPENBOOT_NVME_EXTENSION *Nvme)
{
    assert(Acpi == &acpi && Nvme != NULL);
    native_calls++;
    native_seen = *Nvme;
    return EFI_SUCCESS;
}
EFI_STATUS EFIAPI InstallVxhciSsdt(IN EFI_ACPI_TABLE_PROTOCOL *Acpi, IN CONST OPENBOOT_VXHCI_EXTENSION *Vx)
{
    assert(Acpi == &acpi && Vx != NULL);
    ssdt_calls++;
    ssdt_seen = *Vx;
    return EFI_SUCCESS;
}
static UINTN usbpt_calls;
static UINTN usbpt_count;
static OPENBOOT_USBPT_EXTENSION usbpt_seen[10];
// The WLAN passthrough (WlanPt.c) reads its own record; none of these handoffs carries one.
EFI_STATUS EFIAPI InstallWlanPt(IN EFI_ACPI_TABLE_PROTOCOL *Acpi)
{
    return EFI_SUCCESS;
}

EFI_STATUS EFIAPI UsbptSsdtBuild(IN CONST OPENBOOT_USBPT_EXTENSION *CONST *Records, IN UINTN Count, OUT EFI_ACPI_DESCRIPTION_HEADER **Table)
{
    UINTN index;
    EFI_ACPI_DESCRIPTION_HEADER *header;

    assert(Count != 0 && Count <= 10 && "UsbptSsdtBuild without a usbpt record");
    usbpt_calls++;
    usbpt_count = Count;
    for (index = 0; index < Count; index++)
        usbpt_seen[index] = *Records[index];
    header = calloc(1, sizeof(*header));
    assert(header != NULL);
    header->Signature = SIGNATURE_32('S', 'S', 'D', 'T');
    header->Length = sizeof(*header);
    *Table = header;
    return EFI_SUCCESS;
}

/* The AGX SSDT builder is SsdtAgx.c's (run_agx.sh); here only the call InstallAgxSsdt makes is observed. */
static UINTN agx_calls;
static OPENBOOT_AGX_EXTENSION agx_seen;
EFI_STATUS EFIAPI SsdtAgxBuild(IN CONST OPENBOOT_AGX_EXTENSION *Ext, OUT EFI_ACPI_DESCRIPTION_HEADER **Table)
{
    EFI_ACPI_DESCRIPTION_HEADER *header;

    agx_calls++;
    agx_seen = *Ext;
    header = calloc(1, sizeof(*header));
    assert(header != NULL);
    header->Signature = SIGNATURE_32('S', 'S', 'D', 'T');
    header->Length = sizeof(*header);
    *Table = header;
    return EFI_SUCCESS;
}
/* the DXE calls the Ex form only with a type 29 record in the handoff, which no test here carries */
EFI_STATUS EFIAPI SsdtAgxBuildEx(IN CONST OPENBOOT_AGX_EXTENSION *Ext, IN CONST OPENBOOT_AGX_GUEST_EXTENSION *Guest, OUT EFI_ACPI_DESCRIPTION_HEADER **Table)
{
    (void)Guest;
    return SsdtAgxBuild(Ext, Table);
}

/* the DXE calls the Ex3 form and builds the thermal zones only with a type 30 record in the handoff, which no test here carries */
EFI_STATUS EFIAPI SsdtAgxBuildEx3(IN CONST OPENBOOT_AGX_EXTENSION *Ext, IN CONST OPENBOOT_AGX_GUEST_EXTENSION *Guest, IN CONST OPENBOOT_SMCTELEM_EXTENSION *Telem, OUT EFI_ACPI_DESCRIPTION_HEADER **Table)
{
    (void)Telem;
    return SsdtAgxBuildEx(Ext, Guest, Table);
}
EFI_STATUS EFIAPI SmcTelemSsdtBuild(IN CONST OPENBOOT_SMCTELEM_EXTENSION *Telem, OUT EFI_ACPI_DESCRIPTION_HEADER **Table)
{
    (void)Telem;
    (void)Table;
    assert(!"SmcTelemSsdtBuild without an smctelem record");
    return EFI_UNSUPPORTED;
}
EFI_STATUS EFIAPI SmcBatterySsdtBuild(IN CONST OPENBOOT_SMCTELEM_EXTENSION *Telem, OUT EFI_ACPI_DESCRIPTION_HEADER **Table)
{
    (void)Telem;
    (void)Table;
    assert(!"SmcBatterySsdtBuild without an smctelem record");
    return EFI_UNSUPPORTED;
}

VOID *EFIAPI ZeroMem(VOID *Buffer, UINTN Length) { return memset(Buffer, 0, Length); }
VOID *EFIAPI CopyMem(VOID *Dest, CONST VOID *Src, UINTN Length) { return memmove(Dest, Src, Length); }
VOID *EFIAPI AllocateZeroPool(UINTN Size) { return calloc(1, Size); }
VOID EFIAPI FreePool(VOID *Buffer) { free(Buffer); }
CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID) { return &handoff.Core; }
VOID EFIAPI OpenBootHandoffSet(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff) {}

static unsigned crc_update(unsigned crc, const unsigned char *data, UINTN size)
{
    UINTN index;
    unsigned bit;
    for (index = 0; index < size; index++) {
        crc ^= data[index];
        for (bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
    }
    return crc;
}
static void seal(void)
{
    unsigned crc = 0xffffffffU;
    handoff.Core.HandoffCrc32 = 0;
    crc = ~crc_update(crc, (const unsigned char *)&handoff.Core,
                      OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    crc = ~crc_update(crc, (const unsigned char *)&handoff.Smp,
                      handoff.Core.TotalSize - sizeof(handoff.Core));
    handoff.Core.HandoffCrc32 = crc;
}

static EFI_STATUS EFIAPI install_table(EFI_ACPI_TABLE_PROTOCOL *This,
    VOID *Buffer, UINTN Size, UINTN *Key)
{
    assert(table_count < 8 && Buffer != NULL && Key != NULL);
    tables[table_count] = malloc(Size);
    assert(tables[table_count] != NULL);
    memcpy(tables[table_count], Buffer, Size);
    *Key = table_count++;
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI locate(EFI_GUID *Guid, VOID *Registration, VOID **Interface)
{
    *Interface = &acpi;
    return EFI_SUCCESS;
}

extern EFI_STATUS EFIAPI OpenBootAcpiInitialize(EFI_HANDLE, EFI_SYSTEM_TABLE *);

// The held cores (debug cpu17, service cpu16) are hidden from the OS: the handoff carries 16 guest CPUs
// (18 ADT nodes minus both), AIC keeps 18 vectors. The single-vCPU
// publish still receives the full handoff and must cap the table itself.
// A build with -DSMP_CPU_COUNT=18U (test.sh, madt_18_p_class_one) is the boot that hands every core to the guest: 18 GICCs, UIDs 0..17.
#ifndef SMP_CPU_COUNT
#define SMP_CPU_COUNT (16U)
#endif
#ifdef OPENBOOT_VGIC_SINGLE_CPU
/* Single-vCPU publish: exactly the boot GICC and one 0x20000 discovery frame. */
#define GICC_EXPECTED (1U)
#else
#define GICC_EXPECTED SMP_CPU_COUNT
#endif
#define VECTOR_COUNT (18U)

static void initialize(void)
{
    static EFI_BOOT_SERVICES services;
    UINTN index;
    memset(&services, 0, sizeof(services));
    services.LocateProtocol = locate;
    gBS = &services;
    memset(&handoff, 0, sizeof(handoff));
    memset(&acpi, 0, sizeof(acpi));
    acpi.InstallAcpiTable = install_table;
    handoff.Core.Signature = OPENBOOT_UEFI_HANDOFF_SIGNATURE;
    handoff.Core.Version = OPENBOOT_UEFI_HANDOFF_VERSION;
    handoff.Core.HeaderSize = sizeof(handoff.Core);
    handoff.Core.TotalSize = OFFSET_OF_HANDOFF(Vx); /* Core, Smp, Aic: no optional record */
    /* a valid AGX record: every TotalSize that covers its slot validates, and InstallAgxSsdt then fires; cases count it */
    handoff.Agx.Header.Type = OPENBOOT_EXT_AGX;
    handoff.Agx.Header.Size = sizeof(handoff.Agx);
    handoff.Agx.Version = OPENBOOT_AGX_VERSION;
    handoff.Agx.GpuBase = 0x2300000000ULL;
    handoff.Agx.GpuSize = 0x3fdc000ULL;
    handoff.Agx.IntidOutbox = 140;
    handoff.Agx.IntidMcw = 141;
    handoff.Agx.IntidSapt = 142;
    handoff.Core.FirmwareBase = 0x100000000ULL;
    handoff.Core.FirmwareSize = 0x800000;
    handoff.Core.FvBase = handoff.Core.FirmwareBase + 0x20000;
    handoff.Core.FvSize = 0x7e0000;
    handoff.Core.SystemMemoryBase = handoff.Core.FirmwareBase;
    handoff.Core.SystemMemorySize = 0x4000000;
    handoff.Core.UefiMemoryBase = handoff.Core.FirmwareBase + 0x800000;
    handoff.Core.UefiMemorySize = 0x2000000;
    handoff.Core.StackBase = handoff.Core.UefiMemoryBase + 0x1000000;
    handoff.Core.StackSize = 0x10000;
    handoff.Smp.Header.Type = OPENBOOT_EXT_SMP;
    handoff.Smp.Header.Size = sizeof(handoff.Smp);
    handoff.Smp.CpuCount = SMP_CPU_COUNT;
    handoff.Smp.BootCpuIndex = 0;
    for (index = 0; index < SMP_CPU_COUNT; index++) {
        // Realistic topology: Aff1 = cluster (0..2), Aff0 = core in cluster.
        handoff.Smp.Cpus[index].Mpidr =
            ((UINT64)(index / 6) << 8) | (index % 6);
        handoff.Smp.Cpus[index].ImplReg = 0x210000000ULL + index * 0x10000;
        handoff.Smp.Cpus[index].ReleaseAddress = 0x80010000ULL + index * 0x40;
    }
    handoff.Aic.Header.Type = OPENBOOT_EXT_AIC;
    handoff.Aic.Header.Size = sizeof(handoff.Aic);
    handoff.Aic.Revision = 0xb;
    handoff.Aic.ClusterCount = 3;
    handoff.Aic.DieOffsetStride = 0x2100000000ULL;
    handoff.Aic.SocOffsetStride = 0x4000000000ULL;
    handoff.Aic.VectorCount = VECTOR_COUNT;
    handoff.Aic.Cap0 = 0x800;
    handoff.Aic.MaxNumIrq = 0x800;
    handoff.Aic.IrqCount = 0x800;
    for (index = 0; index < VECTOR_COUNT; index++)
        handoff.Aic.Vectors[index] = 69 + 32 * (index / 6) + 3 * (index % 6);
    seal();
}

int main(void)
{
    EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER *madt;
    UINT8 *cursor;
    UINT8 *end;
    UINTN gicc_count;
    UINTN gicd_count;
    UINTN gicr_count;
    UINTN index;
    UINT8 sum;

    initialize();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(table_count == 4); // DSDT, FADT, GTDT (test_gtdt.c), MADT

    madt = NULL;
    for (index = 0; index < table_count; index++) {
        if (*(UINT32 *)tables[index] == EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE)
            madt = tables[index];
    }
    assert(madt != NULL);
    assert(madt->Header.Length ==
           sizeof(*madt) + GICC_EXPECTED * sizeof(EFI_ACPI_6_5_GIC_STRUCTURE) +
           sizeof(EFI_ACPI_6_5_GIC_DISTRIBUTOR_STRUCTURE) +
           sizeof(EFI_ACPI_6_5_GICR_STRUCTURE));
    assert(madt->LocalApicAddress == 0);
    for (index = 0, sum = 0; index < madt->Header.Length; index++)
        sum = (UINT8)(sum + ((UINT8 *)madt)[index]);
    assert(sum == 0);

    gicc_count = gicd_count = gicr_count = 0;
    cursor = (UINT8 *)(madt + 1);
    end = (UINT8 *)madt + madt->Header.Length;
    while (cursor < end) {
        UINT8 type = cursor[0];
        UINT8 length = cursor[1];
        assert(length >= 8 && cursor + length <= end);
        if (type == EFI_ACPI_6_5_GIC) {
            EFI_ACPI_6_5_GIC_STRUCTURE *gicc = (VOID *)cursor;
            UINTN cpu = gicc_count++;
            assert(gicc->Length == sizeof(*gicc));
            assert(gicc->AcpiProcessorUid == cpu);
            assert(gicc->CPUInterfaceNumber == cpu);
            assert(gicc->Flags ==
                   (EFI_ACPI_6_5_GIC_ENABLED | EFI_ACPI_6_5_GIC_ONLINE_CAPABLE));
            assert(gicc->ParkedAddress == 0); // PSCI is the start method; no spin-table address is published
            assert(gicc->ParkingProtocolVersion == 0);
            assert(gicc->MPIDR == handoff.Smp.Cpus[cpu].Mpidr);
            assert((gicc->MPIDR & ~0xFFFFFFULL) == 0); // affinity only, the value PSCI registers (smp.c masks 0xFFFFFF)
#if defined(OPENBOOT_VGIC_SINGLE_CPU)
            /* the one published GICC is the boot vCPU */
            assert(cpu == 0 && handoff.Smp.BootCpuIndex == 0);
            assert(gicc->MPIDR == handoff.Smp.Cpus[handoff.Smp.BootCpuIndex].Mpidr);
#endif
            assert(gicc->PerformanceInterruptGsiv == 0); // no sourced PMU GSIV
            assert(gicc->PhysicalBaseAddress == 0);      // system-register interface
            assert(gicc->GICV == 0 && gicc->GICH == 0);
            assert(gicc->VGICMaintenanceInterrupt == 0);
            // ProcessorPowerEfficiencyClass: the last cluster (the wider core, G1's loop8/loop 1.407 against 2.286) is 1, the others 0
            // (madt_sixteen_vcpus_no_held_core: 16 GICCs, UIDs 0..15, no cpu16/cpu17).
            #if defined(OPENBOOT_MADT_FLAT_EFF_CLASS)
            assert(gicc->ProcessorPowerEfficiencyClass == 0); // MADT_FLAT_EFF_CLASS=1: every GICC in class 0
#else
            assert(gicc->ProcessorPowerEfficiencyClass == (cpu / 6 == 2 ? 1 : 0));
#if SMP_CPU_COUNT == 18 && !defined(OPENBOOT_VGIC_SINGLE_CPU)
            // madt_18_p_class_one: the P cluster is cpu12..17, class 1; cpu0..11 are class 0
            assert(gicc->ProcessorPowerEfficiencyClass == (cpu >= 12 ? 1 : 0));
            assert((gicc->MPIDR >> 8) == (cpu >= 12 ? 2 : cpu >= 6 ? 1 : 0));
#endif
#endif
        } else if (type == EFI_ACPI_6_5_GICD) {
            EFI_ACPI_6_5_GIC_DISTRIBUTOR_STRUCTURE *gicd = (VOID *)cursor;
            gicd_count++;
            assert(gicd->Length == sizeof(*gicd));
            assert(gicd->PhysicalBaseAddress == EXPECT_GICD_BASE);
            assert(gicd->GicVersion == EFI_ACPI_6_5_GIC_V3);
        } else if (type == EFI_ACPI_6_5_GICR) {
            EFI_ACPI_6_5_GICR_STRUCTURE *gicr = (VOID *)cursor;
            gicr_count++;
            assert(gicr->Length == sizeof(*gicr));
            assert(gicr->DiscoveryRangeBaseAddress == EXPECT_GICR_BASE);
            assert(gicr->DiscoveryRangeLength == GICC_EXPECTED * 0x20000U);
        }
        cursor += length;
    }
    assert(cursor == end);
    assert(gicc_count == GICC_EXPECTED && gicd_count == 1 && gicr_count == 1);
#if SMP_CPU_COUNT == 18 && !defined(OPENBOOT_VGIC_SINGLE_CPU)
    assert(gicc_count == 18);
#endif

    // No DBG2 leaks in with the flag on either.
    for (index = 0; index < table_count; index++)
        assert(*(UINT32 *)tables[index] != SIGNATURE_32('D', 'B', 'G', '2'));

    for (index = 0; index < table_count; index++)
        free(tables[index]);
    // No vxhci record: no SSDT call.
    assert(ssdt_calls == 0 && vans_calls == 0);

    // With the record (and the HVC conduit EL2 launches carry) the SSDT is installed from it, once.
    table_count = 0;
    handoff.Core.TotalSize = OFFSET_OF_HANDOFF(Vans); /* through Vx */
    handoff.Core.Flags |= OPENBOOT_HANDOFF_HAS_PSCI;
    handoff.Core.PsciConduit = OPENBOOT_PSCI_CONDUIT_HVC;
    handoff.Core.PsciVersion = 0x00010001U;
    handoff.Vx.Header.Type = OPENBOOT_EXT_VXHCI;
    handoff.Vx.Header.Size = sizeof(handoff.Vx);
    handoff.Vx.Version = OPENBOOT_VXHCI_VERSION;
    handoff.Vx.Intid = 96;
    handoff.Vx.Base = 0x1F001000000ULL;
    handoff.Vx.Size = 0x10000;
    seal();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(ssdt_calls == 1 && vans_calls == 0); // the xHCI record alone installs no NVM0
    assert(agx_calls == 0);                     // the AGX slot is outside this TotalSize
    assert(ssdt_seen.Intid == 96 && ssdt_seen.Base == 0x1F001000000ULL && ssdt_seen.Size == 0x10000);
    for (index = 0; index < table_count; index++)
        free(tables[index]);

    // With the vANS record too, its SSDT is installed from it, once, and the xHCI one is installed as before.
    table_count = 0;
    handoff.Core.TotalSize = OFFSET_OF_HANDOFF(Pt); /* through Vans */
    handoff.Vans.Header.Type = OPENBOOT_EXT_VANS;
    handoff.Vans.Header.Size = sizeof(handoff.Vans);
    handoff.Vans.Base = 0x1F001100000ULL;
    handoff.Vans.Size = OPENBOOT_VANS_SIZE;
    handoff.Vans.Intid = 97;
    handoff.Vans.Cca = 1;
    seal();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(ssdt_calls == 2 && vans_calls == 1);
    assert(agx_calls == 0); /* the AGX slot is outside this TotalSize too */
    assert(vans_seen.Base == 0x1F001100000ULL && vans_seen.Size == 0x40000 && vans_seen.Intid == 97 && vans_seen.Cca == 1);
    assert(usbpt_calls == 0);
    for (index = 0; index < table_count; index++)
        free(tables[index]);

    // The NVME record: only a NATIVE one is installed (NVM1), once, and never next to a vANS record. The record is written over the
    // Vans and USBPT slots (the framing is by TotalSize), so no other record follows it.
    {
        OPENBOOT_NVME_EXTENSION nvme;
        UINT8 *slot = (UINT8 *)&handoff.Vans;

        _Static_assert(sizeof(handoff.Vans) + sizeof(handoff.Pt) >= sizeof(OPENBOOT_NVME_EXTENSION) + sizeof(OPENBOOT_VANS_EXTENSION), "slots too small for the NVME and vANS records");
        memset(&nvme, 0, sizeof(nvme));
        nvme.Header.Type = OPENBOOT_EXT_NVME;
        nvme.Header.Size = sizeof(nvme);
        nvme.NvmeBase = 0x45dcc0000ULL;
        nvme.NvmeSize = 0x20000;
        nvme.AscBase = 0x419600000ULL;
        nvme.AscSize = 0x8000;
        nvme.SartBase = 0x41dc50000ULL;
        nvme.SartSize = 0x1000;
        nvme.SartVersion = 4;
        nvme.SartEntries = 8;
        nvme.QueueEntries = 16;
        nvme.Flags = OPENBOOT_NVME_F_NATIVE | OPENBOOT_NVME_F_CCA | (97U << OPENBOOT_NVME_F_INTID_SHIFT);

        table_count = 0;
        native_calls = 0;
        memset(slot, 0, sizeof(handoff.Vans) + sizeof(handoff.Pt));
        memcpy(slot, &nvme, sizeof(nvme));
        handoff.Core.TotalSize = (UINT32)(slot - (UINT8 *)&handoff + sizeof(nvme));
        seal();
        assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
        assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
        assert(native_calls == 1 && vans_calls == 1 /* unchanged from the vANS case */);
        assert(native_seen.NvmeBase == 0x45dcc0000ULL && native_seen.Flags == nvme.Flags);
        for (index = 0; index < table_count; index++)
            free(tables[index]);

        // Without NATIVE the record describes no node.
        table_count = 0;
        native_calls = 0;
        ((OPENBOOT_NVME_EXTENSION *)slot)->Flags = 0;
        seal();
        assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
        assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
        assert(native_calls == 0);
        for (index = 0; index < table_count; index++)
            free(tables[index]);

        // Next to a vANS record (which the validator refuses) the DXE builds NVM0 only: the vANS record sits right before the NVME one.
        table_count = 0;
        native_calls = 0;
        vans_calls = 0;
        memmove(slot + sizeof(handoff.Vans), slot, sizeof(nvme));
        memset(slot, 0, sizeof(handoff.Vans));
        handoff.Vans.Header.Type = OPENBOOT_EXT_VANS;
        handoff.Vans.Header.Size = sizeof(handoff.Vans);
        handoff.Vans.Base = 0x1F001100000ULL;
        handoff.Vans.Size = OPENBOOT_VANS_SIZE;
        handoff.Vans.Intid = 97;
        handoff.Vans.Cca = 1;
        ((OPENBOOT_NVME_EXTENSION *)(slot + sizeof(handoff.Vans)))->Flags = OPENBOOT_NVME_F_NATIVE;
        handoff.Core.TotalSize += sizeof(handoff.Vans);
        seal();
        assert(OpenBootHandoffValidate(&handoff.Core) == EFI_INVALID_PARAMETER);
        assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
        assert(native_calls == 0 && vans_calls == 1);
        for (index = 0; index < table_count; index++)
            free(tables[index]);

        // Restore the slots for the USBPT case below: the vANS record as it was, the USBPT slots empty.
        memset(slot, 0, sizeof(handoff.Vans) + sizeof(handoff.Pt));
        handoff.Vans.Header.Type = OPENBOOT_EXT_VANS;
        handoff.Vans.Header.Size = sizeof(handoff.Vans);
        handoff.Vans.Base = 0x1F001100000ULL;
        handoff.Vans.Size = OPENBOOT_VANS_SIZE;
        handoff.Vans.Intid = 97;
        handoff.Vans.Cca = 1;
    }

    // The MTP pair (Kind 1) is collected for the USBPT table, in handoff order, with the record of a Kind from 2 up skipped between
    // them: one UsbptSsdtBuild call with the two Kind 1 records, and the table it returns is installed once.
    table_count = 0;
    handoff.Core.TotalSize = OFFSET_OF_HANDOFF(Agx); /* through Pt; the Agx slot stays outside */
    assert(agx_calls == 0); /* unchanged by this case: the record stays outside */
    for (index = 0; index < 3; index++) {
        handoff.Pt[index].Header.Type = OPENBOOT_EXT_USBPT;
        handoff.Pt[index].Header.Size = sizeof(handoff.Pt[index]);
        handoff.Pt[index].Version = OPENBOOT_USBPT_VERSION;
        handoff.Pt[index].Kind = index == 1 ? 2 : OPENBOOT_USBPT_KIND_MTP;
        handoff.Pt[index].Port = index == 2 ? 1 : 0;
        handoff.Pt[index].Hid = OPENBOOT_USBPT_HID_OBHD0001;
    }
    handoff.Pt[0].Base = 0x294608000ULL;
    handoff.Pt[0].Size = 0x4000;
    handoff.Pt[0].Intid = 98;
    handoff.Pt[0].Flags = OPENBOOT_USBPT_MTP_TP_LOADED;
    handoff.Pt[2].Base = 0x294b34000ULL;
    handoff.Pt[2].Size = 0x1000;
    seal();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(usbpt_calls == 1 && usbpt_count == 2);
    assert(usbpt_seen[0].Kind == OPENBOOT_USBPT_KIND_MTP && usbpt_seen[0].Port == 0 && usbpt_seen[0].Base == 0x294608000ULL);
    assert(usbpt_seen[1].Kind == OPENBOOT_USBPT_KIND_MTP && usbpt_seen[1].Port == 1 && usbpt_seen[1].Base == 0x294b34000ULL);
    {
        UINTN found = 0;
        for (index = 0; index < table_count; index++)
            found += *(UINT32 *)tables[index] == SIGNATURE_32('S', 'S', 'D', 'T');
        assert(found == 1);                                // the USBPT table (the xHCI and vANS installers are stubs here)
    }
    for (index = 0; index < table_count; index++)
        free(tables[index]);

    // The AGX record installs the GPU0/DSP0 SSDT from it, once, with the record's window and INTIDs; only this case
    // covers the slot (the cases above keep it outside their TotalSize).
    assert(agx_calls == 0);
    table_count = 0;
    handoff.Core.TotalSize = sizeof(handoff);
    handoff.Vx.Header.Type = OPENBOOT_EXT_VXHCI;
    handoff.Vx.Header.Size = sizeof(handoff.Vx);
    handoff.Vx.Version = OPENBOOT_VXHCI_VERSION;
    handoff.Vx.Intid = 96;
    handoff.Vx.Base = 0x1F001000000ULL;
    handoff.Vx.Size = 0x10000;
    handoff.Vans.Header.Type = OPENBOOT_EXT_VANS;
    handoff.Vans.Header.Size = sizeof(handoff.Vans);
    handoff.Vans.Base = 0x1F001100000ULL;
    handoff.Vans.Size = OPENBOOT_VANS_SIZE;
    handoff.Vans.Intid = 97;
    handoff.Vans.Cca = 1;
    memset(handoff.Pt, 0, sizeof(handoff.Pt));
    /* the USBPT pair stays valid: the whole handoff is validated, and a zeroed record is a refused one */
    handoff.Pt[0].Header.Type = OPENBOOT_EXT_USBPT;
    handoff.Pt[0].Header.Size = sizeof(handoff.Pt[0]);
    handoff.Pt[0].Version = OPENBOOT_USBPT_VERSION;
    handoff.Pt[0].Kind = OPENBOOT_USBPT_KIND_MTP;
    handoff.Pt[0].Port = 0;
    handoff.Pt[0].Hid = OPENBOOT_USBPT_HID_OBHD0001;
    handoff.Pt[0].Base = 0x294608000ULL;
    handoff.Pt[0].Size = 0x4000;
    handoff.Pt[0].Intid = 98;
    handoff.Pt[1] = handoff.Pt[0];
    handoff.Pt[1].Port = 1;
    handoff.Pt[1].Intid = 0;
    handoff.Pt[1].Flags = 0;
    handoff.Pt[1].Base = 0x294b34000ULL;
    handoff.Pt[1].Size = 0x1000;
    handoff.Pt[2].Header.Type = OPENBOOT_EXT_USBPT; /* the Kind-nobody-consumes record between the pair, as above */
    handoff.Pt[2].Header.Size = sizeof(handoff.Pt[2]);
    handoff.Pt[2].Version = OPENBOOT_USBPT_VERSION;
    handoff.Pt[2].Kind = 2;
    handoff.Agx.Header.Type = OPENBOOT_EXT_AGX;
    handoff.Agx.Header.Size = sizeof(handoff.Agx);
    handoff.Agx.Version = OPENBOOT_AGX_VERSION;
    handoff.Agx.Flags = OPENBOOT_AGX_FLAG_REGIONS_FROM_ADT;
    handoff.Agx.GpuBase = 0x2300000000ULL;
    handoff.Agx.GpuSize = 0x3fdc000ULL;
    handoff.Agx.IntidOutbox = 140;
    handoff.Agx.IntidMcw = 141;
    handoff.Agx.IntidSapt = 142;
    handoff.Agx.Region[0][0] = 0x10bfff20000ULL;
    handoff.Agx.Region[0][1] = 0x4000;
    seal();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(agx_calls == 1);
    assert(agx_seen.GpuBase == 0x2300000000ULL && agx_seen.GpuSize == 0x3fdc000ULL);
    assert(agx_seen.IntidOutbox == 140 && agx_seen.IntidMcw == 141 && agx_seen.IntidSapt == 142);
    assert(agx_seen.Region[0][0] == 0x10bfff20000ULL && agx_seen.Region[0][1] == 0x4000);
    for (index = 0; index < table_count; index++)
        free(tables[index]);
    // The WLAN record's MSI frame (D6): the MADT's GIC MSI frame is the record's count (0 = 32), from SPI 160, at EcamBase + 1 MiB; a count that would end
    // above SPI 255 or a record without OPENBOOT_WLAN_HAS_MSI_FRAME publishes no frame. The record sits in the Vx slot (framing by TotalSize).
    {
        static const struct { UINT32 Flags, Count, Expect; } cases[] = {
            {OPENBOOT_WLAN_HAS_MSI_FRAME, 0, 32}, {OPENBOOT_WLAN_HAS_MSI_FRAME, 32, 32}, {OPENBOOT_WLAN_HAS_MSI_FRAME, 96, 96},
            {OPENBOOT_WLAN_HAS_MSI_FRAME, 97, 0}, {0, 96, 0},
        };
        UINTN c;

        _Static_assert(sizeof(handoff.Vx) + sizeof(handoff.Vans) + sizeof(handoff.Pt) >= sizeof(OPENBOOT_WLAN_EXTENSION), "slots too small for the WLAN record");
        for (c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
            OPENBOOT_WLAN_EXTENSION wlan;
            UINT8 *slot = (UINT8 *)&handoff.Vx;
            EFI_ACPI_6_5_GIC_MSI_FRAME_STRUCTURE *frame = NULL;

            initialize();
            memset(&wlan, 0, sizeof(wlan));
            wlan.Header.Type = OPENBOOT_EXT_WLAN;
            wlan.Header.Size = sizeof(wlan);
            wlan.Version = OPENBOOT_WLAN_VERSION;
            wlan.Flags = cases[c].Flags;
            wlan.EcamBase = 0x1F001400000ULL;
            wlan.EcamSize = OPENBOOT_WLAN_ECAM_SIZE;
            wlan.HvcFid = 0xC6000005U;
            wlan.BarBase = 0x1F001600000ULL;
            wlan.BarSize = 0x100000ULL;
            wlan.MsiSpiCount = cases[c].Count;
            memset(slot, 0, sizeof(handoff.Vx) + sizeof(handoff.Vans) + sizeof(handoff.Pt));
            memcpy(slot, &wlan, sizeof(wlan));
            handoff.Core.TotalSize = (UINT32)(slot - (UINT8 *)&handoff + sizeof(wlan));
            seal();
            assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
            table_count = 0;
            assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
            madt = NULL;
            for (index = 0; index < table_count; index++) {
                if (*(UINT32 *)tables[index] == EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE)
                    madt = tables[index];
            }
            assert(madt != NULL);
            for (cursor = (UINT8 *)(madt + 1), end = (UINT8 *)madt + madt->Header.Length; cursor < end; cursor += cursor[1]) {
                assert(cursor[1] >= 8);
                if (cursor[0] == EFI_ACPI_6_5_GIC_MSI_FRAME)
                    frame = (VOID *)cursor;
            }
            if (cases[c].Expect == 0) {
                assert(frame == NULL);
            } else {
                assert(frame != NULL && frame->Flags == BIT0 && frame->SPIBase == OPENBOOT_WLAN_MSI_SPI_BASE && frame->SPICount == cases[c].Expect);
                assert(frame->PhysicalBaseAddress == wlan.EcamBase + OPENBOOT_WLAN_ECAM_SIZE);
            }
            for (index = 0; index < table_count; index++)
                free(tables[index]);
        }
    }
#if defined(OPENBOOT_VGIC_SINGLE_CPU)
    puts("OpenBoot MADT (virtual GIC, single vCPU) tests OK");
#else
    puts("OpenBoot MADT (virtual GIC, flag-gated) tests OK");
#endif
    return 0;
}
