// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <PiDxe.h>
#include <IndustryStandard/Acpi65.h>
#include <IndustryStandard/DebugPort2Table.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/AcpiTable.h>

#define OPENBOOT_DBG2_PORT_SUBTYPE_SAMSUNG_UART  0xE501

EFI_BOOT_SERVICES *gBS;
EFI_GUID gEfiAcpiTableProtocolGuid;

static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_SMP_EXTENSION Smp;
    OPENBOOT_AIC_EXTENSION Aic;
    OPENBOOT_SERIAL_EXTENSION Serial;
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
    handoff.Serial.Header.Type = OPENBOOT_EXT_SERIAL;
    handoff.Serial.Header.Size = sizeof(handoff.Serial);
    handoff.Serial.UartBase = 0x505200000ULL;
    handoff.Serial.UartIrq = 1359;
    handoff.Serial.Flags = OPENBOOT_SERIAL_SAMSUNG;
    seal();
}

int main(void)
{
    EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE *fadt;
    UINTN index;
    UINTN cpu;
    UINT8 sum;

    initialize();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
#ifdef OPENBOOT_ACPI_DBG2
    assert(table_count == 3);
#else
    assert(table_count == 2);  // DSDT, FADT: no FACS on HW-reduced, DRAM above 4 GB
#endif
    assert(find_table(EFI_ACPI_6_5_FIRMWARE_ACPI_CONTROL_STRUCTURE_SIGNATURE) == NULL);
    assert(find_table(EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE) == NULL);
    assert(find_table(EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE_SIGNATURE) == NULL);
#ifdef OPENBOOT_ACPI_DBG2
    {
        EFI_ACPI_DEBUG_PORT_2_DESCRIPTION_TABLE *dbg2 =
            find_table(SIGNATURE_32('D', 'B', 'G', '2'));
        EFI_ACPI_DBG2_DEBUG_DEVICE_INFORMATION_STRUCT *device;
        EFI_ACPI_6_5_GENERIC_ADDRESS_STRUCTURE *gas;
        UINT32 *address_size;
        assert(dbg2 != NULL);
        assert(dbg2->Header.Revision == EFI_ACPI_DEBUG_PORT_2_TABLE_REVISION);
        assert(dbg2->OffsetDbgDeviceInfo == sizeof(*dbg2));
        assert(dbg2->NumberDbgDeviceInfo == 1);
        device = (VOID *)((UINT8 *)dbg2 + dbg2->OffsetDbgDeviceInfo);
        assert(device->Length == sizeof(*device) + sizeof(*gas) + sizeof(*address_size));
        assert(device->NumberofGenericAddressRegisters == 1);
        assert(device->NameSpaceStringLength == 0 && device->OemDataLength == 0);
        assert(device->PortType == EFI_ACPI_DBG2_PORT_TYPE_SERIAL);
        assert(device->PortSubtype == OPENBOOT_DBG2_PORT_SUBTYPE_SAMSUNG_UART);
        gas = (VOID *)((UINT8 *)device + device->BaseAddressRegisterOffset);
        assert(gas->AddressSpaceId == EFI_ACPI_6_5_SYSTEM_MEMORY);
        assert(gas->RegisterBitWidth == 32 && gas->RegisterBitOffset == 0);
        assert(gas->AccessSize == EFI_ACPI_6_5_DWORD);
        assert(gas->Address == 0x505200000ULL);
        address_size = (VOID *)((UINT8 *)device + device->AddressSizeOffset);
        assert(*address_size == 0x4000);
    }
#else
    assert(find_table(SIGNATURE_32('D', 'B', 'G', '2')) == NULL);
#endif
    for (index = 0; index < table_count; index++) {
        EFI_ACPI_DESCRIPTION_HEADER *header = tables[index];
        UINTN byte;
        if (header->Signature == EFI_ACPI_6_5_FIRMWARE_ACPI_CONTROL_STRUCTURE_SIGNATURE)
            continue;
        for (byte = 0, sum = 0; byte < header->Length; byte++)
            sum = (UINT8)(sum + ((UINT8 *)header)[byte]);
        assert(sum == 0);
    }
    fadt = find_table(EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE);
    assert(fadt != NULL && fadt->ArmBootArch == 0);
    assert((fadt->Flags & EFI_ACPI_6_5_HW_REDUCED_ACPI) != 0);

#ifdef OPENBOOT_KD_VUART
    /* KD_VUART: the emulated debug UART is published as a standard DBG2 serial port (PL011 0x0003, or SBSA 0x000E), namespace ".", window 0x1000 */
    {
        UINT32 flags[2] = {OPENBOOT_SERIAL_VUART_PL011, OPENBOOT_SERIAL_VUART_SBSA};
        UINT16 want[2] = {0x0003, 0x000E};
        int k;
        for (k = 0; k < 2; k++) {
            EFI_ACPI_DEBUG_PORT_2_DESCRIPTION_TABLE *dbg2;
            EFI_ACPI_DBG2_DEBUG_DEVICE_INFORMATION_STRUCT *device;
            EFI_ACPI_6_5_GENERIC_ADDRESS_STRUCTURE *gas;
            UINT32 *address_size;
            CHAR8 *ns;
            table_count = 0;
            handoff.Serial.UartBase = 0x1F002000000ULL;
            handoff.Serial.UartIrq = 0;
            handoff.Serial.Flags = flags[k];
            seal();
            assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
            assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
            dbg2 = find_table(SIGNATURE_32('D', 'B', 'G', '2'));
            assert(dbg2 != NULL && dbg2->NumberDbgDeviceInfo == 1);
            device = (VOID *)((UINT8 *)dbg2 + dbg2->OffsetDbgDeviceInfo);
            assert(device->PortType == EFI_ACPI_DBG2_PORT_TYPE_SERIAL && device->PortSubtype == want[k]);
            assert(device->NumberofGenericAddressRegisters == 1 && device->OemDataLength == 0);
            assert(device->NameSpaceStringLength == 2);
            ns = (CHAR8 *)device + device->NameSpaceStringOffset;
            assert(ns[0] == '.' && ns[1] == 0);
            gas = (VOID *)((UINT8 *)device + device->BaseAddressRegisterOffset);
            assert(gas->AddressSpaceId == EFI_ACPI_6_5_SYSTEM_MEMORY && gas->RegisterBitWidth == 32 && gas->RegisterBitOffset == 0);
            assert(gas->AccessSize == EFI_ACPI_6_5_DWORD && gas->Address == 0x1F002000000ULL);
            address_size = (VOID *)((UINT8 *)device + device->AddressSizeOffset);
            assert(*address_size == 0x1000);
            assert((UINT8 *)device + device->Length == (UINT8 *)dbg2 + dbg2->Header.Length);
            {
                UINTN byte;
                UINT8 sum2 = 0;
                for (byte = 0; byte < dbg2->Header.Length; byte++)
                    sum2 = (UINT8)(sum2 + ((UINT8 *)dbg2)[byte]);
                assert(sum2 == 0);
            }
        }
        handoff.Serial.UartBase = 0x505200000ULL;
        handoff.Serial.UartIrq = 1359;
        handoff.Serial.Flags = OPENBOOT_SERIAL_SAMSUNG;
        seal();
        table_count = 0;
        assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
        assert(find_table(SIGNATURE_32('D', 'B', 'G', '2')) == NULL); /* a Samsung record without OPENBOOT_ACPI_DBG2 stays unpublished */
    }
#endif

    //
    // PSCI advertisement: a stage-1 HVC conduit must surface as FADT
    // PSCI_COMPLIANT | PSCI_USE_HVC so Windows picks the HVC conduit.
    //
    handoff.Core.PsciConduit = OPENBOOT_PSCI_CONDUIT_HVC;
    handoff.Core.PsciVersion = 0x00010001U;
    seal();
    table_count = 0;
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
    fadt = find_table(EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE);
    assert(fadt != NULL &&
           (fadt->ArmBootArch & (EFI_ACPI_6_5_ARM_PSCI_COMPLIANT |
                                 EFI_ACPI_6_5_ARM_PSCI_USE_HVC)) ==
           (EFI_ACPI_6_5_ARM_PSCI_COMPLIANT | EFI_ACPI_6_5_ARM_PSCI_USE_HVC));
    handoff.Core.PsciConduit = OPENBOOT_PSCI_CONDUIT_NONE;
    handoff.Core.PsciVersion = 0;
    seal();
    assert(handoff.Aic.Revision == 0xb && handoff.Aic.ClusterCount == 3);
    for (cpu = 0; cpu < 18; cpu++) {
        assert(handoff.Aic.Vectors[cpu] == 69 + 32 * (cpu / 6) + 3 * (cpu % 6));
        assert(handoff.Smp.Cpus[cpu].ReleaseAddress != 0);
    }

#ifdef OPENBOOT_ACPI_DBG2
    /* A dockchannel console must not publish DBG2 even with the flag on. */
    for (index = 0; index < table_count; index++)
        free(tables[index]);
    table_count = 0;
    handoff.Serial.Flags = OPENBOOT_SERIAL_DOCKCHANNEL;
    seal();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(table_count == 2);
    assert(find_table(SIGNATURE_32('D', 'B', 'G', '2')) == NULL);
    handoff.Serial.Flags = OPENBOOT_SERIAL_SAMSUNG;
#endif

    /* Debug mode hides the last CPU: 17 of 18 AIC vectors is accepted, fewer vectors than CPUs is not. */
    table_count = 0;
    handoff.Smp.CpuCount = 17;
    seal();
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(find_table(EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE) != NULL);
    table_count = 0;
    handoff.Aic.VectorCount = 16;
    seal();
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_UNSUPPORTED);
    assert(table_count == 0);
    handoff.Aic.VectorCount = 18;
    handoff.Smp.CpuCount = 18;

    handoff.Aic.Vectors[0] = handoff.Aic.Vectors[1];   /* a duplicate vector is corrupt (any other increasing value is a valid topology now) */
    seal();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_INVALID_PARAMETER);
    handoff.Aic.Vectors[0] = 69;
    handoff.Core.TotalSize = sizeof(handoff.Core) + sizeof(handoff.Smp);
    seal();
    table_count = 0;
    assert(OpenBootAcpiInitialize(NULL, NULL) == EFI_UNSUPPORTED);
    assert(table_count == 0);
    for (index = 0; index < 3; index++)
        free(tables[index]);

    puts("OpenBoot custom-AIC/ACPI tests OK");
    return 0;
}
