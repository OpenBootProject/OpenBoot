// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#define _GNU_SOURCE
#include <assert.h>
#include "device_path_check.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <PiDxe.h>
#include <Library/OpenBootDmaLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/PciIo.h>

EFI_BOOT_SERVICES *gBS;
EFI_GUID gEfiPciIoProtocolGuid = {0x4cf5b200, 0x68b8, 0x4ca5, {0x9e, 0xec, 0xb2, 0x3e, 0x3f, 0x50, 0x02, 0x9a}};
EFI_GUID gEfiDevicePathProtocolGuid = {0x09576e91, 0x6d3f, 0x11d2, {0x8e, 0x39, 0, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};

#define RECORDS (OPENBOOT_XHCI_MAX + 1)

static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_XHCI_EXTENSION Ext[RECORDS];
} handoff;
static UINT8 controller[RECORDS][0x4000];
static UINT8 *dart[RECORDS];
// What the driver installed: every PCI I/O in install order, with its device path.
static EFI_PCI_IO_PROTOCOL *instance[RECORDS];
static UINT8 path[RECORDS][64];
static unsigned instances;
static unsigned install_calls, failing_call;
// The instance the single-record assertions run against.
static EFI_PCI_IO_PROTOCOL *pci;
// Every AllocatePages result in order: the first Map builds the L1, then the L2.
static VOID *allocation[16];
static UINTN allocation_pages[16];
static unsigned allocations, frees;
// When set, AllocatePages behaves like the DXE core: exactly Pages pages, top-down, back to back, no slack.
static UINT8 *arena_top;

VOID *EFIAPI ZeroMem(VOID *Buffer, UINTN Length) { return memset(Buffer, 0, Length); }
VOID *EFIAPI CopyMem(VOID *Dest, CONST VOID *Src, UINTN Length) { return memmove(Dest, Src, Length); }
VOID *EFIAPI AllocatePages(UINTN Pages)
{
    if (arena_top != NULL) {
        assert(allocations < 16);
        arena_top -= Pages * 4096;
        allocation_pages[allocations] = Pages;
        allocation[allocations++] = arena_top;
        return arena_top;
    }
    size_t size = Pages * 4096 + 0x4000;
    VOID *memory = mmap(NULL, size, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    assert(memory != MAP_FAILED);
    assert((UINTN)memory < (1ULL << 40));
    assert(allocations < 16);
    allocation[allocations++] = memory;
    return memory;
}
VOID EFIAPI FreePages(VOID *Buffer, UINTN Pages)
{
    if (arena_top == NULL)
        assert(munmap(Buffer, Pages * 4096 + 0x4000) == 0);
    frees++;
}
VOID *EFIAPI AllocateZeroPool(UINTN Size) { return calloc(1, Size); }
VOID EFIAPI FreePool(VOID *Buffer) { free(Buffer); }
static VOID *writeback_address, *invalidate_address;
static UINTN writeback_length, invalidate_length;
static unsigned writeback_calls, invalidate_calls;
VOID *EFIAPI WriteBackDataCacheRange(VOID *Address, UINTN Length)
{
    writeback_address = Address;
    writeback_length = Length;
    writeback_calls++;
    return Address;
}
VOID *EFIAPI InvalidateDataCacheRange(VOID *Address, UINTN Length)
{
    invalidate_address = Address;
    invalidate_length = Length;
    invalidate_calls++;
    return Address;
}
VOID EFIAPI ArmDataSynchronizationBarrier(VOID) {}
VOID EFIAPI ArmDataMemoryBarrier(VOID) {}
// Count device accesses inside the xHCI window: PCI I/O must make exactly one per element.
static unsigned controller_reads, controller_writes, dart_accesses;
static void count_access(UINTN Address, int write)
{
    for (unsigned i = 0; i < RECORDS; i++)
        if (dart[i] != NULL && Address >= (UINTN)dart[i] && Address < (UINTN)dart[i] + 0x4000)
            dart_accesses++;
    if (Address >= (UINTN)controller && Address < (UINTN)controller + sizeof(controller))
        ++*(write ? &controller_writes : &controller_reads);
}
UINT8 EFIAPI MmioRead8(UINTN Address) { count_access(Address, 0); return *(UINT8 *)(uintptr_t)Address; }
UINT8 EFIAPI MmioWrite8(UINTN Address, UINT8 Value) { count_access(Address, 1); return *(UINT8 *)(uintptr_t)Address = Value; }
UINT16 EFIAPI MmioRead16(UINTN Address) { count_access(Address, 0); return *(UINT16 *)(uintptr_t)Address; }
UINT16 EFIAPI MmioWrite16(UINTN Address, UINT16 Value) { count_access(Address, 1); return *(UINT16 *)(uintptr_t)Address = Value; }
UINT32 EFIAPI MmioRead32(UINTN Address) { count_access(Address, 0); return *(UINT32 *)(uintptr_t)Address; }
UINT32 EFIAPI MmioWrite32(UINTN Address, UINT32 Value) { count_access(Address, 1); return *(UINT32 *)(uintptr_t)Address = Value; }
UINT64 EFIAPI MmioRead64(UINTN Address) { count_access(Address, 0); return *(UINT64 *)(uintptr_t)Address; }
UINT64 EFIAPI MmioWrite64(UINTN Address, UINT64 Value) { count_access(Address, 1); return *(UINT64 *)(uintptr_t)Address = Value; }

CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID) { return &handoff.Core; }
VOID EFIAPI OpenBootHandoffSet(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff) {}

static EFI_STATUS EFIAPI install(EFI_HANDLE *Handle, ...)
{
    va_list args;
    EFI_GUID *guid;
    VOID *interface;

    if (++install_calls == failing_call)
        return EFI_OUT_OF_RESOURCES;
    va_start(args, Handle);
    guid = va_arg(args, EFI_GUID *);
    interface = va_arg(args, VOID *);
    assert(instances < RECORDS);
    if (guid->Data1 == 0x4cf5b200)
        instance[instances] = interface;
    for (EFI_GUID *g = guid; g != NULL; g = va_arg(args, EFI_GUID *)) {
        VOID *i = (g == guid) ? interface : va_arg(args, VOID *);
        if (g->Data1 == DEVICE_PATH_GUID_DATA1) {
            check_device_path(i);
            memcpy(path[instances], i, device_path_size(i, sizeof(path[0])));
        }
    }
    va_end(args);
    instances++;
    return EFI_SUCCESS;
}

// Record i: its own controller window and DART, stream i + 1.
static void initialize(unsigned records)
{
    static EFI_BOOT_SERVICES services;
    memset(&services, 0, sizeof(services));
    services.InstallMultipleProtocolInterfaces = install;
    gBS = &services;
    memset(&handoff, 0, sizeof(handoff));
    handoff.Core.TotalSize = sizeof(handoff.Core) + records * sizeof(handoff.Ext[0]);
    for (unsigned i = 0; i < records; i++) {
        dart[i] = calloc(1, 0x4000);
        handoff.Ext[i].Header.Type = OPENBOOT_EXT_XHCI;
        handoff.Ext[i].Header.Size = sizeof(handoff.Ext[i]);
        handoff.Ext[i].ControllerBase = (UINTN)controller[i];
        handoff.Ext[i].ControllerSize = sizeof(controller[i]);
        handoff.Ext[i].DartBase = (UINTN)dart[i];
        handoff.Ext[i].DartVmBase = 0x10000004000ULL;
        handoff.Ext[i].DartSid = i + 1;
    }
    memset(instance, 0, sizeof(instance));
    instances = install_calls = failing_call = 0;
}

extern EFI_STATUS EFIAPI OpenBootXhciPciInitialize(EFI_HANDLE, EFI_SYSTEM_TABLE *);

// The T8110 formats the hardware-proven USB1 host path writes (openboot_usb_raw.c: pte, SEQ_DART_TTBR).
static UINT64 pte(UINT64 pa) { return (0xfffULL << 40) | ((pa >> 4) & 0x3ffffffc00ULL) | 1; }
static UINT64 ttbr(UINT64 table) { return 1 | (((table >> 14) & 0xfffffffULL) << 2); }
static UINT64 align_16k(VOID *p) { return ((UINTN)p + 0x3fff) & ~0x3fffULL; }

int main(void)
{
    UINT8 buffer[19000];
    UINTN bytes;
    EFI_PHYSICAL_ADDRESS device;
    VOID *mapping;
    VOID *common;
    VOID *resources;
    UINT64 attributes;
    UINT32 value;

    initialize(2);
    assert(OpenBootXhciPciInitialize(NULL, NULL) == EFI_SUCCESS);

    /* two_records_two_instances */
    assert(instances == 2);
    {
        UINTN segment, bus, function, device0, device1;

        assert(instance[0]->GetLocation(instance[0], &segment, &bus, &device0, &function) == EFI_SUCCESS);
        assert(instance[1]->GetLocation(instance[1], &segment, &bus, &device1, &function) == EFI_SUCCESS);
        assert(device0 != device1);
        assert(memcmp(path[0], path[1], sizeof(path[0])) != 0);
    }

    /* class_code_is_xhci */
    for (unsigned i = 0; i < 2; i++) {
        UINT8 class_code[3] = {0};
        UINT8 revision = 0xff;

        assert(instance[i]->Pci.Read(instance[i], EfiPciIoWidthUint8, 0x09, 3, class_code) == EFI_SUCCESS);
        assert(class_code[0] == 0x30 && class_code[1] == 0x03 && class_code[2] == 0x0c);
        assert(instance[i]->Pci.Read(instance[i], EfiPciIoWidthUint8, 0x08, 1, &revision) == EFI_SUCCESS);
        assert(revision == 0);
    }

    pci = instance[0];

    value = 0x12345678;
    controller_reads = controller_writes = 0;
    assert(pci->Mem.Write(pci, EfiPciIoWidthUint32, 0, 0x44, 1, &value) == EFI_SUCCESS);
    assert(controller_writes == 1 && controller_reads == 0);  // one doorbell-safe store
    value = 0;
    assert(pci->Mem.Read(pci, EfiPciIoWidthUint32, 0, 0x44, 1, &value) == EFI_SUCCESS);
    assert(value == 0x12345678 && controller_reads == 1);
    {
        UINT16 half = 0;
        UINT64 wide[2] = {0x1111222233334444ULL, 0x5555666677778888ULL};
        assert(pci->Mem.Read(pci, EfiPciIoWidthUint16, 0, 0x46, 1, &half) == EFI_SUCCESS);
        assert(half == 0x1234 && controller_reads == 2);
        assert(pci->Mem.Write(pci, EfiPciIoWidthUint64, 0, 0x100, 2, wide) == EFI_SUCCESS);
        assert(controller_writes == 3 && *(UINT64 *)(controller[0] + 0x108) == wide[1]);
        assert(pci->CopyMem(pci, EfiPciIoWidthUint64, 0, 0x104, 0, 0x100, 2) == EFI_SUCCESS);
        assert(*(UINT64 *)(controller[0] + 0x10c) == wide[1]);  // overlapping copy, backwards
    }
    assert(pci->Mem.Read(pci, EfiPciIoWidthUint32, 1, 0x44, 1, &value) == EFI_UNSUPPORTED);
    assert(pci->Mem.Read(pci, EfiPciIoWidthUint32, 0, 0x3ffc, 2, &value) == EFI_INVALID_PARAMETER);

    bytes = sizeof(buffer) - 17;
    mapping = NULL;
    device = 0;
    assert(pci->Map(pci, EfiPciIoOperationBusMasterRead, buffer + 37, &bytes, &device, &mapping) == EFI_SUCCESS);
    assert((device & 0x3fff) == ((UINTN)(buffer + 37) & 0x3fff));
    /* cache_maintenance_uses_the_requested_range_not_the_dart_granule: a 16 KiB mapping may
     * share its first granule with a read-only DXE image page, which must not be invalidated. */
    assert(writeback_calls == 1);
    assert(writeback_address == buffer + 37);
    assert(writeback_length == sizeof(buffer) - 17);
    {
        UINT64 iova = device & ~0x3fffULL;
        UINT64 *l1 = (UINT64 *)(UINTN)align_16k(allocation[0]);
        UINT64 *l2 = (UINT64 *)(UINTN)align_16k(allocation[1]);

        assert(allocations == 2);
        assert(*(UINT32 *)(dart[0] + 0x1404) == ttbr((UINTN)l1));
        assert(l1[(iova >> 25) & 0x7ff] == pte((UINTN)l2));
        assert(l2[(iova >> 14) & 0x7ff] == pte((UINTN)(buffer + 37) & ~0x3fffULL));
    }
    assert(pci->Unmap(pci, mapping) == EFI_SUCCESS);
    assert(invalidate_calls == 0);

    bytes = 97;
    assert(pci->Map(pci, EfiPciIoOperationBusMasterWrite, buffer + 41, &bytes, &device, &mapping) == EFI_SUCCESS);
    assert(invalidate_calls == 1);
    assert(invalidate_address == buffer + 41 && invalidate_length == 97);
    assert(pci->Unmap(pci, mapping) == EFI_SUCCESS);
    assert(invalidate_calls == 2);
    assert(invalidate_address == buffer + 41 && invalidate_length == 97);

    common = NULL;
    assert(pci->AllocateBuffer(pci, AllocateAnyPages, EfiBootServicesData, 2, &common, 0) == EFI_SUCCESS);
    assert(((UINTN)common & 0x3fff) == 0);
    bytes = 8000;
    assert(pci->Map(pci, EfiPciIoOperationBusMasterCommonBuffer, common, &bytes, &device, &mapping) == EFI_SUCCESS);
    assert(pci->Unmap(pci, mapping) == EFI_SUCCESS);
    assert(pci->FreeBuffer(pci, 2, common) == EFI_SUCCESS);

    /* repeated_urb_unmap_reuses_the_latest_iova: boot.wim is read through more than 160 MiB of
     * short-lived mappings, past the five L2 tables, without leaking an IOVA on every round. */
    {
        UINT64 repeated_device = 0;

        for (unsigned round = 0; round < 11000; round++) {
            bytes = 512;
            assert(pci->Map(pci, EfiPciIoOperationBusMasterRead, buffer, &bytes, &device, &mapping) == EFI_SUCCESS);
            if (round == 0)
                repeated_device = device;
            else
                assert(device == repeated_device);
            assert(pci->Unmap(pci, mapping) == EFI_SUCCESS);
        }
    }

    /* out_of_order_urb_unmap_does_not_exhaust_the_dart: A,B, unmap A, C, unmap B,C must not leak A. */
    {
        VOID *first, *second;

        for (unsigned round = 0; round < 11000; round++) {
            bytes = 512;
            assert(pci->Map(pci, EfiPciIoOperationBusMasterRead, buffer, &bytes, &device, &first) == EFI_SUCCESS);
            assert(pci->Map(pci, EfiPciIoOperationBusMasterRead, buffer, &bytes, &device, &second) == EFI_SUCCESS);
            assert(pci->Unmap(pci, first) == EFI_SUCCESS);
            assert(pci->Map(pci, EfiPciIoOperationBusMasterRead, buffer, &bytes, &device, &first) == EFI_SUCCESS);
            assert(pci->Unmap(pci, second) == EFI_SUCCESS);
            assert(pci->Unmap(pci, first) == EFI_SUCCESS);
        }
    }

    attributes = 0;
    assert(pci->Attributes(pci, EfiPciIoAttributeOperationSupported, 0, &attributes) == EFI_SUCCESS);
    assert((attributes & EFI_PCI_DEVICE_ENABLE) == EFI_PCI_DEVICE_ENABLE);
    resources = NULL;
    assert(pci->GetBarAttributes(pci, 0, &attributes, &resources) == EFI_SUCCESS);
    assert(resources != NULL);
    free(resources);
    assert(pci->GetBarAttributes(pci, 1, &attributes, NULL) == EFI_UNSUPPORTED);
    assert(pci->Io.Read(pci, EfiPciIoWidthUint8, 0, 0, 1, &value) == EFI_UNSUPPORTED);
    assert(pci->SetBarAttributes(pci, 0, 0, NULL, NULL) == EFI_UNSUPPORTED);

    /* map_uses_its_own_dart: instance 1 programs dart 1 at its stream and leaves dart 0 alone */
    {
        UINT8 dart0[0x4000];
        unsigned first = allocations;

        memcpy(dart0, dart[0], sizeof(dart0));
        bytes = 100;
        assert(instance[1]->Map(instance[1], EfiPciIoOperationBusMasterRead, buffer, &bytes, &device, &mapping) == EFI_SUCCESS);
        assert(allocations == first + 2);
        assert(*(UINT32 *)(dart[1] + 0x1400 + 4 * 2) == ttbr(align_16k(allocation[first])));
        assert(memcmp(dart0, dart[0], sizeof(dart0)) == 0);
        assert(instance[1]->Unmap(instance[1], mapping) == EFI_SUCCESS);
        /* dma_reports_tree_origin, fresh: nothing was in the TTBR */
        assert(!OpenBootDartTreeAdopted(&handoff.Ext[1]));
    }

    /* A reset frees the L1 and the L2 of its own DART only, once. */
    {
        unsigned before = frees;

        OpenBootDmaReset(&handoff.Ext[1]);
        OpenBootDmaReset(&handoff.Ext[1]);
        assert(frees == before + 2);
    }

    /* dma_reports_tree_origin, adopted: a valid TTBR stays and only an L2 is allocated */
    initialize(1);
    assert(OpenBootXhciPciInitialize(NULL, NULL) == EFI_SUCCESS);
    {
        UINT64 *l1 = (UINT64 *)(UINTN)align_16k(AllocatePages(8));
        UINT32 preset = ttbr((UINTN)l1);
        unsigned first = allocations;

        *(UINT32 *)(dart[0] + 0x1400 + 4 * 1) = preset;
        bytes = 100;
        assert(instance[0]->Map(instance[0], EfiPciIoOperationBusMasterRead, buffer, &bytes, &device, &mapping) == EFI_SUCCESS);
        assert(allocations == first + 1);
        assert(*(UINT32 *)(dart[0] + 0x1400 + 4 * 1) == preset);
        assert(l1[((device & ~0x3fffULL) >> 25) & 0x7ff] == pte(align_16k(allocation[first])));
        assert(OpenBootDartTreeAdopted(&handoff.Ext[0]));
    }

    /* A failed install leaves the other instances installed; with none installed it is the error. */
    initialize(2);
    failing_call = 2;
    assert(OpenBootXhciPciInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(instances == 1);
    initialize(1);
    failing_call = 1;
    assert(OpenBootXhciPciInitialize(NULL, NULL) == EFI_OUT_OF_RESOURCES);

    /* Records past OPENBOOT_XHCI_MAX get no instance. */
    initialize(RECORDS);
    assert(OpenBootXhciPciInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(instances == OPENBOOT_XHCI_MAX);

    /* allocate_buffer_stays_inside_its_pages: XhcInitSched (PAGESIZE 4 KB, 3 scratchpads) asks for four 1-page
     * buffers in a row, the scratchpad array and the scratchpads, right after DmaLib's L2 table. Whatever the
     * 4 KB alignment of the first page, every buffer and the whole 16 KB granule the DART maps for it lie inside
     * its own allocation, so no two buffers share a page and none lands on the L2 table above them. */
    {
        UINT8 *arena = mmap(NULL, 0x40000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);

        assert(arena != MAP_FAILED);
        for (UINTN skew = 0; skew < 0x4000; skew += 0x1000) {
            for (UINTN pages = 1; pages <= 2; pages++) {
                VOID *host[4];

                arena_top = (UINT8 *)(((UINTN)arena + 0x3c000) & ~0x3fffULL) - skew;
                allocations = 0;
                for (unsigned i = 0; i < 4; i++) {
                    UINT8 *start;
                    UINT8 *end;

                    host[i] = NULL;
                    assert(instance[0]->AllocateBuffer(instance[0], AllocateAnyPages, EfiBootServicesData, pages,
                                                       &host[i], 0) == EFI_SUCCESS);
                    assert(allocations == i + 1);
                    start = allocation[i];
                    end = start + allocation_pages[i] * 4096;
                    assert(((UINTN)host[i] & 0x3fff) == 0);
                    assert((UINT8 *)host[i] >= start && (UINT8 *)host[i] + 0x4000 <= end);
                }
                for (unsigned i = 0; i < 4; i++)
                    assert(instance[0]->FreeBuffer(instance[0], pages, host[i]) == EFI_SUCCESS);
            }
        }
        arena_top = NULL;
        assert(munmap(arena, 0x40000) == 0);
    }

    /* A record flagged OPENBOOT_XHCI_EL2_DART: EL2 owns the DART, the driver maps by identity and never touches it. */
    {
        static const UINT64 system_base = 0x900000000ULL, system_size = 0x10000000ULL;
        VOID *host = (VOID *)(UINTN)0x900001230ULL;
        unsigned calls[2][2];
        UINT64 mapped[2];

        initialize(2);
        handoff.Core.SystemMemoryBase = system_base;
        handoff.Core.SystemMemorySize = system_size;
        handoff.Ext[0].Flags = OPENBOOT_XHCI_EL2_DART;
        assert(OpenBootXhciPciInitialize(NULL, NULL) == EFI_SUCCESS);

        /* identity_map_returns_host: the cache work of a flagged map equals an unflagged map of the same buffer */
        for (unsigned i = 0; i < 2; i++) {
            unsigned wb = writeback_calls, inv = invalidate_calls;

            bytes = 0x300;
            assert(instance[i]->Map(instance[i], EfiPciIoOperationBusMasterRead, host, &bytes, &device, &mapping) == EFI_SUCCESS);
            mapped[i] = device;
            assert(writeback_calls == wb + 1 && writeback_address == host && writeback_length == 0x300);
            assert(instance[i]->Unmap(instance[i], mapping) == EFI_SUCCESS);
            assert(invalidate_calls == inv);
            assert(instance[i]->Map(instance[i], EfiPciIoOperationBusMasterWrite, host, &bytes, &device, &mapping) == EFI_SUCCESS);
            assert(invalidate_calls == inv + 1 && invalidate_address == host && invalidate_length == 0x300);
            assert(instance[i]->Unmap(instance[i], mapping) == EFI_SUCCESS);
            assert(invalidate_calls == inv + 2);
            calls[i][0] = writeback_calls - wb;
            calls[i][1] = invalidate_calls - inv;
        }
        assert(mapped[0] == 0x900001230ULL);
        assert(calls[0][0] == calls[1][0] && calls[0][1] == calls[1][1]);
        /* flag_per_record: the unflagged record still goes through its DART */
        assert(mapped[1] != mapped[0] && *(UINT32 *)(dart[1] + 0x1400 + 4 * 2) != 0);

        /* identity_never_touches_dart */
        dart_accesses = 0;
        bytes = 0x300;
        for (unsigned round = 0; round < 1000; round++) {
            assert(instance[0]->Map(instance[0], EfiPciIoOperationBusMasterCommonBuffer, host, &bytes, &device, &mapping) == EFI_SUCCESS);
            assert(device == 0x900001230ULL);
            assert(instance[0]->Unmap(instance[0], mapping) == EFI_SUCCESS);
        }
        common = NULL;
        assert(instance[0]->AllocateBuffer(instance[0], AllocateAnyPages, EfiBootServicesData, 2, &common, 0) == EFI_SUCCESS);
        assert(instance[0]->FreeBuffer(instance[0], 2, common) == EFI_SUCCESS);
        assert(dart_accesses == 0);

        /* identity_map_outside_refused: below the system range, across its end, and wrapping */
        {
            UINTN cases[3][2] = {
                {(UINTN)(system_base - 0x1000), 0x100},
                {(UINTN)(system_base + system_size - 0x80), 0x100},
                {(UINTN)(0 - 0x40ULL), 0x100},
            };

            for (unsigned c = 0; c < 3; c++) {
                bytes = cases[c][1];
                assert(instance[0]->Map(instance[0], EfiPciIoOperationBusMasterRead, (VOID *)cases[c][0], &bytes, &device, &mapping) == EFI_DEVICE_ERROR);
            }
            /* a refused map leaks no slot: all 256 are still free */
            for (unsigned n = 0; n < 256; n++) {
                bytes = 0x100;
                assert(instance[0]->Map(instance[0], EfiPciIoOperationBusMasterRead, host, &bytes, &device, &mapping) == EFI_SUCCESS);
            }
        }
    }

    puts("OpenBoot DMA/PciIo tests OK");
    return 0;
}
