// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdio.h>
#include <PiPei.h>
#include <Library/ArmMmuLib.h>
#include <Library/ArmPlatformLib.h>
#include <Library/HobLib.h>
#include <Library/OpenBootHandoffLib.h>

#define FeaturePcdGet(x) 0
#include "../OpenBootPkg/Library/OpenBootMemoryInitPeiLib/OpenBootMemoryInitPeiLib.c"

/* core plus room for one AGX record appended at HeaderSize, as the producer emits it */
static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_AGX_EXTENSION Agx;
} storage;
static OPENBOOT_UEFI_HANDOFF *handoff = &storage.Core;

static EFI_HOB_MEMORY_ALLOCATION root_hob, other_hob;
static EFI_HOB_GENERIC_HEADER end_hob;

CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID) { return handoff; }
VOID EFIAPI OpenBootHandoffSet(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff) {}

VOID *EFIAPI GetFirstHob(IN UINT16 Type)
{
    return Type == EFI_HOB_TYPE_MEMORY_ALLOCATION ? (VOID *)&root_hob : (VOID *)&end_hob;
}

VOID *EFIAPI GetNextHob(IN UINT16 Type, IN CONST VOID *HobStart)
{
    if (Type != EFI_HOB_TYPE_MEMORY_ALLOCATION)
        return &end_hob;
    if (HobStart == &root_hob)
        return &other_hob;
    if (HobStart == &other_hob)
        return &end_hob;
    return &end_hob;
}

VOID EFIAPI ArmPlatformGetVirtualMemoryMap(OUT ARM_MEMORY_REGION_DESCRIPTOR **MemoryTable)
{
    static ARM_MEMORY_REGION_DESCRIPTOR table[] = {{0}};
    *MemoryTable = table;
}

EFI_STATUS EFIAPI ArmConfigureMmu(IN ARM_MEMORY_REGION_DESCRIPTOR *MemoryTable,
                                  OUT VOID **TranslationTableBase,
                                  OUT UINTN *TranslationTableSize)
{
    *TranslationTableBase = (VOID *)(UINTN)handoff->StackBase - SIZE_4KB;
    *TranslationTableSize = SIZE_4KB;
    return EFI_SUCCESS;
}

#define MAX_RESOURCE_HOBS 16
static struct {
    EFI_RESOURCE_TYPE            Type;
    EFI_RESOURCE_ATTRIBUTE_TYPE  Attributes;
    EFI_PHYSICAL_ADDRESS         Base;
    UINT64                       Size;
} resource_hobs[MAX_RESOURCE_HOBS];
static unsigned resource_hob_count;

VOID EFIAPI BuildResourceDescriptorHob(IN EFI_RESOURCE_TYPE ResourceType,
                                       IN EFI_RESOURCE_ATTRIBUTE_TYPE ResourceAttribute,
                                       IN EFI_PHYSICAL_ADDRESS PhysicalStart,
                                       IN UINT64 NumberOfBytes)
{
    if (resource_hob_count < MAX_RESOURCE_HOBS) {
        resource_hobs[resource_hob_count].Type       = ResourceType;
        resource_hobs[resource_hob_count].Attributes = ResourceAttribute;
        resource_hobs[resource_hob_count].Base       = PhysicalStart;
        resource_hobs[resource_hob_count].Size       = NumberOfBytes;
        resource_hob_count++;
    }
}

VOID EFIAPI BuildMemoryTypeInformationHob(VOID) {}

VOID EFIAPI BuildMemoryAllocationHob(IN EFI_PHYSICAL_ADDRESS BaseAddress,
                                     IN UINT64 Length,
                                     IN EFI_MEMORY_TYPE MemoryType)
{
}

static void no_agx_record_claims_the_whole_system_memory(void)
{
    resource_hob_count = 0;
    assert(MemoryPeim(handoff->UefiMemoryBase, handoff->UefiMemorySize) == EFI_SUCCESS);
    assert(root_hob.AllocDescriptor.MemoryType == EfiBootServicesData);
    assert(other_hob.AllocDescriptor.MemoryType == EfiBootServicesData);
    /* two descriptors: the FD segment and the tail (the head before the FD is empty here) */
    assert(resource_hob_count == 2);
    assert(resource_hobs[0].Type == EFI_RESOURCE_SYSTEM_MEMORY);
    assert(resource_hobs[0].Base == handoff->FirmwareBase);
    assert(resource_hobs[0].Size == handoff->FirmwareSize);
    assert(resource_hobs[1].Base == handoff->FirmwareBase + handoff->FirmwareSize);
    assert(resource_hobs[1].Size == handoff->SystemMemoryBase + handoff->SystemMemorySize -
                                    handoff->FirmwareBase - handoff->FirmwareSize);
}

static void agx_dram_regions_are_reserved_and_the_claim_splits(void)
{
    static const OPENBOOT_AGX_EXTENSION agx = {
        .Header  = { .Type = OPENBOOT_EXT_AGX, .Size = sizeof(OPENBOOT_AGX_EXTENSION) },
        .Version = OPENBOOT_AGX_VERSION,
        .Region  = {
            [2] = { 0x10020400000ULL, 0x4000 },              /* gfx-shared-l2: inside the FD segment */
            [4] = { 0x10021000000ULL, 0xc0000 },             /* gfx-data: inside the tail segment */
            [8] = { 0xfffffc0000000000ULL, 0x2000000000ULL }, /* rtkit-private-vm, a VA: never reserved */
        },
    };

    storage.Agx = agx;
    handoff->TotalSize = sizeof(*handoff) + sizeof(storage.Agx);

    resource_hob_count = 0;
    assert(MemoryPeim(handoff->UefiMemoryBase, handoff->UefiMemorySize) == EFI_SUCCESS);
    /* the claim splits into: FD-segment head, the shared-l2 reservation, the FD rest, the tail head, the gfx-data
     * reservation, the tail rest. The VA entry reserves nothing. */
    assert(resource_hob_count == 6);
    assert(resource_hobs[0].Type == EFI_RESOURCE_SYSTEM_MEMORY);
    assert(resource_hobs[0].Base == handoff->SystemMemoryBase);
    assert(resource_hobs[0].Size == 0x10020400000ULL - handoff->SystemMemoryBase);
    assert(resource_hobs[1].Type == EFI_RESOURCE_MEMORY_RESERVED);
    assert(resource_hobs[1].Base == 0x10020400000ULL && resource_hobs[1].Size == 0x4000);
    assert((resource_hobs[1].Attributes & EFI_RESOURCE_ATTRIBUTE_TESTED) == 0);
    assert(resource_hobs[2].Type == EFI_RESOURCE_SYSTEM_MEMORY);
    assert(resource_hobs[2].Base == 0x10020404000ULL);
    assert(resource_hobs[2].Size == handoff->FirmwareBase + handoff->FirmwareSize - 0x10020404000ULL);
    assert(resource_hobs[3].Type == EFI_RESOURCE_SYSTEM_MEMORY);
    assert(resource_hobs[3].Base == handoff->FirmwareBase + handoff->FirmwareSize);
    assert(resource_hobs[3].Size == 0x10021000000ULL - resource_hobs[3].Base);
    assert(resource_hobs[4].Type == EFI_RESOURCE_MEMORY_RESERVED);
    assert(resource_hobs[4].Base == 0x10021000000ULL && resource_hobs[4].Size == 0xc0000);
    assert((resource_hobs[4].Attributes & EFI_RESOURCE_ATTRIBUTE_TESTED) == 0);
    assert(resource_hobs[5].Type == EFI_RESOURCE_SYSTEM_MEMORY);
    assert(resource_hobs[5].Base == 0x100210c0000ULL);
    assert(resource_hobs[5].Size == handoff->SystemMemoryBase + handoff->SystemMemorySize - 0x100210c0000ULL);
}

int main(void)
{
    *handoff = (OPENBOOT_UEFI_HANDOFF){
        .FirmwareBase = 0x10020000000ULL,
        .FirmwareSize = SIZE_8MB,
        .SystemMemoryBase = 0x10020000000ULL,
        .SystemMemorySize = SIZE_1GB,
        .UefiMemoryBase = 0x10020800000ULL,
        .UefiMemorySize = SIZE_32MB,
        .StackBase = 0x10021800000ULL,
        .StackSize = 0x40000,
    };
    handoff->HeaderSize = sizeof(*handoff);
    handoff->TotalSize = sizeof(*handoff); /* no extensions */
    root_hob.Header.HobType = EFI_HOB_TYPE_MEMORY_ALLOCATION;
    root_hob.Header.HobLength = sizeof(root_hob);
    root_hob.AllocDescriptor.MemoryBaseAddress = handoff->StackBase - SIZE_4KB;
    root_hob.AllocDescriptor.MemoryLength = SIZE_4KB;
    root_hob.AllocDescriptor.MemoryType = EfiBootServicesData;
    other_hob.Header.HobType = EFI_HOB_TYPE_MEMORY_ALLOCATION;
    other_hob.Header.HobLength = sizeof(other_hob);
    other_hob.AllocDescriptor.MemoryBaseAddress = 0x10010000000ULL;
    other_hob.AllocDescriptor.MemoryLength = SIZE_4KB;
    other_hob.AllocDescriptor.MemoryType = EfiBootServicesData;
    end_hob.HobType = EFI_HOB_TYPE_END_OF_HOB_LIST;
    end_hob.HobLength = sizeof(end_hob);

    no_agx_record_claims_the_whole_system_memory();
    agx_dram_regions_are_reserved_and_the_claim_splits();
    puts("test_memory_init: ALL PASS");
    return 0;
}
