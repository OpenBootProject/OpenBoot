// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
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

EFI_BOOT_SERVICES *gBS;
EFI_GUID gEfiAcpiTableProtocolGuid;

static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_SMP_EXTENSION Smp;
    OPENBOOT_AIC_EXTENSION Aic;
} handoff;
static VOID *tables[8];
static UINTN table_count;
static EFI_ACPI_TABLE_PROTOCOL acpi;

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

static VOID *find_table(UINT32 signature)
{
    UINTN index;
    for (index = 0; index < table_count; index++) {
        if (*(UINT32 *)tables[index] == signature)
            return tables[index];
    }
    return NULL;
}

static void reset_tables(void)
{
    UINTN index;
    for (index = 0; index < table_count; index++)
        free(tables[index]);
    table_count = 0;
}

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
    handoff.Core.TotalSize = sizeof(handoff);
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
    handoff.Smp.CpuCount = 18;
    handoff.Smp.BootCpuIndex = 0;
    for (index = 0; index < 18; index++) {
        handoff.Smp.Cpus[index].Mpidr = 0x80000000ULL + index;
        handoff.Smp.Cpus[index].ImplReg = 0x210000000ULL + index * 0x10000;
        handoff.Smp.Cpus[index].ReleaseAddress = 0x80010000ULL + index * 0x40;
    }
    handoff.Aic.Header.Type = OPENBOOT_EXT_AIC;
    handoff.Aic.Header.Size = sizeof(handoff.Aic);
    handoff.Aic.Revision = 0xb;
    handoff.Aic.ClusterCount = 3;
    handoff.Aic.DieOffsetStride = 0x2100000000ULL;
    handoff.Aic.SocOffsetStride = 0x4000000000ULL;
    handoff.Aic.VectorCount = 18;
    handoff.Aic.Cap0 = 0x800;
    handoff.Aic.MaxNumIrq = 0x800;
    handoff.Aic.IrqCount = 0x800;
    for (index = 0; index < 18; index++)
        handoff.Aic.Vectors[index] = 69 + 32 * (index / 6) + 3 * (index % 6);
    seal();
}

static void checksum_ok(CONST VOID *table, UINTN length)
{
    UINTN byte;
    UINT8 sum = 0;
    for (byte = 0; byte < length; byte++)
        sum = (UINT8)(sum + ((CONST UINT8 *)table)[byte]);
    assert(sum == 0);
}

static void gtdt_fields_ok(CONST EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE *gtdt,
                           UINT32 expected_gsiv, UINT32 expected_flags, UINT32 expected_virtual_gsiv)
{
    assert(gtdt != NULL);
    assert(gtdt->Header.Signature == EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE_SIGNATURE);
    assert(gtdt->Header.Length == sizeof(*gtdt));
    assert(gtdt->Header.Revision == EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE_REVISION);
    checksum_ok(gtdt, gtdt->Header.Length);
    assert(!memcmp(gtdt->Header.OemId, "OPENBT", 6));
    assert(gtdt->CntControlBasePhysicalAddress == 0);
    assert(gtdt->CntReadBasePhysicalAddress == 0);
    assert(gtdt->Reserved == 0);
    assert(gtdt->SecurePL1TimerGSIV == 0 && gtdt->SecurePL1TimerFlags == 0);
    assert(gtdt->NonSecurePL1TimerGSIV == expected_gsiv);
    assert(gtdt->NonSecurePL1TimerFlags == expected_flags);
    assert(gtdt->VirtualTimerGSIV == expected_virtual_gsiv && gtdt->VirtualTimerFlags == 0);
    assert(gtdt->NonSecurePL2TimerGSIV == 0 && gtdt->NonSecurePL2TimerFlags == 0);
    assert(gtdt->VirtualPL2TimerGSIV == 0 && gtdt->VirtualPL2TimerFlags == 0);
    assert(gtdt->PlatformTimerCount == 0 && gtdt->PlatformTimerOffset == 0);
}

#if defined(OPENBOOT_ACPI_MADT)
// OpenBootAcpiDxe calls the vxhci SSDT builder only for a handoff with that record, which these handoffs lack.
EFI_STATUS EFIAPI InstallVxhciSsdt(IN EFI_ACPI_TABLE_PROTOCOL *Acpi, IN CONST OPENBOOT_VXHCI_EXTENSION *Vx)
{
    assert(!"InstallVxhciSsdt without a vxhci record");
    return EFI_UNSUPPORTED;
}

EFI_STATUS EFIAPI InstallVansSsdt(IN EFI_ACPI_TABLE_PROTOCOL *Acpi, IN CONST OPENBOOT_VANS_EXTENSION *Vans)
{
    assert(!"InstallVansSsdt without a vans record");
    return EFI_UNSUPPORTED;
}

EFI_STATUS EFIAPI InstallNativeAnsSsdt(IN EFI_ACPI_TABLE_PROTOCOL *Acpi, IN CONST OPENBOOT_NVME_EXTENSION *Nvme)
{
    assert(!"InstallNativeAnsSsdt without a native nvme record");
    return EFI_UNSUPPORTED;
}

// The WLAN passthrough (WlanPt.c) reads its own record; none of these handoffs carries one.
EFI_STATUS EFIAPI InstallWlanPt(IN EFI_ACPI_TABLE_PROTOCOL *Acpi)
{
    return EFI_SUCCESS;
}

EFI_STATUS EFIAPI UsbptSsdtBuild(IN CONST OPENBOOT_USBPT_EXTENSION *CONST *Records, IN UINTN Count, OUT EFI_ACPI_DESCRIPTION_HEADER **Table)
{
    assert(!"UsbptSsdtBuild without a usbpt record");
    return EFI_UNSUPPORTED;
}

EFI_STATUS EFIAPI SsdtAgxBuild(IN CONST OPENBOOT_AGX_EXTENSION *Ext, OUT EFI_ACPI_DESCRIPTION_HEADER **Table)
{
    assert(!"SsdtAgxBuild without an agx record");
    return EFI_UNSUPPORTED;
}

EFI_STATUS EFIAPI SsdtAgxBuildEx(IN CONST OPENBOOT_AGX_EXTENSION *Ext, IN CONST OPENBOOT_AGX_GUEST_EXTENSION *Guest, OUT EFI_ACPI_DESCRIPTION_HEADER **Table)
{
    assert(!"SsdtAgxBuildEx without an agx record");
    return EFI_UNSUPPORTED;
}

EFI_STATUS EFIAPI SsdtAgxBuildEx3(IN CONST OPENBOOT_AGX_EXTENSION *Ext, IN CONST OPENBOOT_AGX_GUEST_EXTENSION *Guest, IN CONST OPENBOOT_SMCTELEM_EXTENSION *Telem, OUT EFI_ACPI_DESCRIPTION_HEADER **Table)
{
    assert(!"SsdtAgxBuildEx3 without an smctelem record");
    return EFI_UNSUPPORTED;
}

EFI_STATUS EFIAPI SmcTelemSsdtBuild(IN CONST OPENBOOT_SMCTELEM_EXTENSION *Telem, OUT EFI_ACPI_DESCRIPTION_HEADER **Table)
{
    assert(!"SmcTelemSsdtBuild without an smctelem record");
    return EFI_UNSUPPORTED;
}

EFI_STATUS EFIAPI SmcBatterySsdtBuild(IN CONST OPENBOOT_SMCTELEM_EXTENSION *Telem, OUT EFI_ACPI_DESCRIPTION_HEADER **Table)
{
    assert(!"SmcBatterySsdtBuild without an smctelem record");
    return EFI_UNSUPPORTED;
}

// The virtual-GIC build: the guest timers are PPIs of the EL2 vGIC (spec 6.5),
// CNTP PPI 30 and CNTV PPI 27, level-triggered and active-high (flags 0). The
// GTDT is published whatever the AIC extension carries: no AIC line is named.
int main(void)
{
    EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE *gtdt;

    initialize();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(table_count == 4); // DSDT, FADT, GTDT, MADT
    gtdt = find_table(EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE_SIGNATURE);
    gtdt_fields_ok(gtdt, 30, 0, 27);

    // A confirmed AIC timer vector does not change it.
    handoff.Aic.TimerVector = 69;
    handoff.Aic.TimerFlags = OPENBOOT_AIC_TIMER_VALID | OPENBOOT_AIC_TIMER_EDGE;
    seal();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
    reset_tables();
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
    gtdt = find_table(EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE_SIGNATURE);
    gtdt_fields_ok(gtdt, 30, 0, 27);
    reset_tables();

    puts("OpenBoot GTDT (virtual GIC) tests OK");
    return 0;
}
#else
int main(void)
{
    EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE *gtdt;

    initialize();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(table_count == 2);
    assert(find_table(EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE_SIGNATURE) == NULL);

    // Confirmed timer vector: GTDT appears and is well formed.
    handoff.Aic.TimerVector = 69;
    handoff.Aic.TimerFlags = OPENBOOT_AIC_TIMER_VALID;
    seal();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
    reset_tables();
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(table_count == 3);
    gtdt = find_table(EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE_SIGNATURE);
    gtdt_fields_ok(gtdt, 69, 0, 0);

    // Edge-triggered delivery is carried from the handoff flags.
    handoff.Aic.TimerFlags = OPENBOOT_AIC_TIMER_VALID | OPENBOOT_AIC_TIMER_EDGE;
    seal();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
    reset_tables();
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
    gtdt = find_table(EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE_SIGNATURE);
    gtdt_fields_ok(gtdt, 69, EFI_ACPI_6_5_GTDT_TIMER_FLAG_TIMER_INTERRUPT_MODE, 0);

    // Negative: VALID flag without a vector is rejected before the DXE runs.
    handoff.Aic.TimerVector = 0;
    handoff.Aic.TimerFlags = OPENBOOT_AIC_TIMER_VALID;
    seal();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_INVALID_PARAMETER);

    // Negative: vector without the VALID flag is rejected too.
    handoff.Aic.TimerVector = 69;
    handoff.Aic.TimerFlags = 0;
    seal();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_INVALID_PARAMETER);

    // Negative: unknown timer flag bits are rejected.
    handoff.Aic.TimerFlags = OPENBOOT_AIC_TIMER_VALID | BIT2;
    seal();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_INVALID_PARAMETER);

    // Back to the default: no timer source, no GTDT.
    handoff.Aic.TimerVector = 0;
    handoff.Aic.TimerFlags = 0;
    seal();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
    reset_tables();
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(table_count == 2);
    assert(find_table(EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE_SIGNATURE) == NULL);
    reset_tables();

    puts("OpenBoot GTDT tests OK");
    return 0;
}
#endif
