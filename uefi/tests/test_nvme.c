// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include "device_path_check.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <PiDxe.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include "vans_host.h"

/* OpenBootNvmeDxe against the real EL2 mediator (nvme_med*.c) over a fake ANS and a fake disk, see vans_host.c. */

#define VANS_BASE 0x1F001100000ULL
#define VANS_SIZE 0x40000U
#define VANS_INFO_OFF 0x3F000U
#define VANS_CSTS_OFF 0x1CU
#define VANS_WREF_OFF 0x3E004U
#define MIB (1024U * 1024U)

EFI_BOOT_SERVICES *gBS;
UINT64 test_win_first, test_win_last;  // what the DXE publishes through the PCDs
EFI_GUID gEfiBlockIoProtocolGuid = {0x964e5b21, 0x6459, 0x11d2, {0x8e, 0x39, 0, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
EFI_GUID gEfiDevicePathProtocolGuid = {0x09576e91, 0x6d3f, 0x11d2, {0x8e, 0x39, 0, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
EFI_GUID gEfiEventExitBootServicesGuid = {0x27abf055, 0xb1b8, 0x4c26, {0x80, 0x48, 0x74, 0x8f, 0x37, 0xba, 0xa2, 0xdf}};

static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_VANS_EXTENSION Ext;
} handoff;
static EFI_BLOCK_IO_PROTOCOL *block;
static EFI_EVENT_NOTIFY ebs_notify;
static UINT64 fake_counter;
static char lines[64][160];
static unsigned n_lines;
static uint8_t disk[4 * MIB];

VOID *EFIAPI ZeroMem(VOID *Buffer, UINTN Length) { return memset(Buffer, 0, Length); }
VOID *EFIAPI CopyMem(VOID *Dest, CONST VOID *Src, UINTN Length) { return memmove(Dest, Src, Length); }
VOID *EFIAPI WriteBackDataCacheRange(VOID *Address, UINTN Length) { return Address; }
VOID *EFIAPI InvalidateDataCacheRange(VOID *Address, UINTN Length) { return Address; }
VOID EFIAPI ArmDataMemoryBarrier(VOID) {}
UINT64 EFIAPI GetPerformanceCounter(VOID)
{
    fake_counter += 1000000000ULL;
    return fake_counter;
}
UINT64 EFIAPI GetTimeInNanoSecond(UINT64 Ticks) { return Ticks; }
CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID) { return &handoff.Core; }
VOID EFIAPI OpenBootHandoffSet(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff) {}
BOOLEAN EFIAPI DebugPrintEnabled(VOID) { return TRUE; }
BOOLEAN EFIAPI DebugPrintLevelEnabled(IN CONST UINTN ErrorLevel) { return TRUE; }

VOID EFIAPI DebugPrint(IN UINTN ErrorLevel, IN CONST CHAR8 *Format, ...)
{
    va_list args;

    assert(n_lines < sizeof(lines) / sizeof(lines[0]));
    va_start(args, Format);
    vsnprintf(lines[n_lines], sizeof(lines[0]), Format, args);
    va_end(args);
    lines[n_lines][strcspn(lines[n_lines], "\n")] = 0;
    n_lines++;
}

/* every access the driver makes must land in the vANS window: the real ANS, SART and ASC are not there to touch */
UINT32 EFIAPI MmioRead32(UINTN Address)
{
    assert(Address >= VANS_BASE && Address - VANS_BASE + 4 <= VANS_SIZE);
    return (UINT32)vans_host_read((uint32_t)(Address - VANS_BASE), 4);
}

UINT32 EFIAPI MmioWrite32(UINTN Address, UINT32 Value)
{
    assert(Address >= VANS_BASE && Address - VANS_BASE + 4 <= VANS_SIZE);
    vans_host_write((uint32_t)(Address - VANS_BASE), 4, Value);
    return Value;
}

static EFI_STATUS EFIAPI install(EFI_HANDLE *Handle, ...)
{
    va_list args;
    EFI_GUID *guid;
    VOID *interface;
    va_start(args, Handle);
    guid = va_arg(args, EFI_GUID *);
    interface = va_arg(args, VOID *);
    if (guid->Data1 == 0x964e5b21)
        block = interface;
    for (EFI_GUID *g = guid; g != NULL; g = va_arg(args, EFI_GUID *)) {
        VOID *i = (g == guid) ? interface : va_arg(args, VOID *);
        if (g->Data1 == DEVICE_PATH_GUID_DATA1)
            check_device_path(i);
    }
    va_end(args);
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI create_event_ex(UINT32 Type, EFI_TPL Tpl, EFI_EVENT_NOTIFY Fn, CONST VOID *Ctx, CONST EFI_GUID *Group, EFI_EVENT *Event)
{
    assert(Type == EVT_NOTIFY_SIGNAL && Group->Data1 == gEfiEventExitBootServicesGuid.Data1);
    ebs_notify = Fn;
    *Event = (EFI_EVENT)(UINTN)1;
    return EFI_SUCCESS;
}

extern EFI_STATUS EFIAPI OpenBootNvmeInitialize(EFI_HANDLE, EFI_SYSTEM_TABLE *);

static unsigned count_lines(const char *text)
{
    unsigned n = 0;

    for (unsigned i = 0; i < n_lines; i++)
        if (strcmp(lines[i], text) == 0)
            n++;
    return n;
}

static unsigned count_prefix(const char *prefix)
{
    unsigned n = 0;

    for (unsigned i = 0; i < n_lines; i++)
        if (strncmp(lines[i], prefix, strlen(prefix)) == 0)
            n++;
    return n;
}

static void fill_disk(void)
{
    for (uint32_t i = 0; i < sizeof(disk); i++)
        disk[i] = (uint8_t)((i * 2654435761u) >> 13);
}

static void fresh(uint32_t lba_bytes)
{
    static EFI_BOOT_SERVICES services;

    memset(&services, 0, sizeof(services));
    services.InstallMultipleProtocolInterfaces = install;
    services.CreateEventEx = create_event_ex;
    gBS = &services;
    memset(&handoff, 0, sizeof(handoff));
    handoff.Core.TotalSize = sizeof(handoff);
    handoff.Ext.Header.Type = OPENBOOT_EXT_VANS;
    handoff.Ext.Header.Size = sizeof(handoff.Ext);
    handoff.Ext.Base = VANS_BASE;
    handoff.Ext.Size = VANS_SIZE;
    handoff.Ext.Intid = 97;
    handoff.Ext.Cca = 1;
    block = NULL;
    ebs_notify = NULL;
    fake_counter = 0;
    n_lines = 0;
    fill_disk();
    vans_host_init(disk, lba_bytes, sizeof(disk) / lba_bytes);
}

static EFI_STATUS bring_up(uint32_t lba_bytes)
{
    fresh(lba_bytes);
    return OpenBootNvmeInitialize(NULL, NULL);
}

static void *aligned(size_t size)
{
    return aligned_alloc(4096, size);
}

static void dxe_vans_bringup_and_read(void)
{
    struct vans_host_stats st;
    uint8_t *out = aligned(8192);

    assert(bring_up(512) == EFI_SUCCESS);
    assert(block != NULL);
    assert(block->Media->ReadOnly && block->Media->MediaPresent);
    assert(block->Media->BlockSize == 512 && block->Media->LastBlock == sizeof(disk) / 512 - 1 && block->Media->IoAlign == 4096);
    assert(count_lines("nvme-dxe: vans lba=512 nsze=0x2000 ro=1") == 1);
    vans_host_stats_get(&st);
    assert(st.iosq_on && st.iocq_on && st.admin == 3 && st.n_submit == 0);  // Identify NS, Create IO CQ, Create IO SQ; nothing on the hardware yet

    memset(out, 0, 8192);
    assert(block->ReadBlocks(block, block->Media->MediaId, 0, 8192, out) == EFI_SUCCESS);
    assert(memcmp(out, disk, 8192) == 0);
    vans_host_stats_get(&st);
    assert(st.n_submit == 1 && st.n_read == 1 && st.n_nonread == 0 && st.bad_dma == 0);  // the hardware saw one READ and nothing else
    assert(block->ReadBlocks(block, 1, 7, 4096, out) == EFI_SUCCESS && memcmp(out, disk + 7 * 512, 4096) == 0);

    assert(block->ReadBlocks(block, 1, block->Media->LastBlock, 1024, out) == EFI_INVALID_PARAMETER);
    assert(block->ReadBlocks(block, 2, 0, 512, out) == EFI_MEDIA_CHANGED);
    assert(block->ReadBlocks(block, 1, 0, 512, out + 512) == EFI_INVALID_PARAMETER);  // IoAlign 4096
    vans_host_stats_get(&st);
    assert(st.n_submit == 2);
    free(out);
}

static void dxe_read_1mib_and_split_2mib(void)
{
    struct vans_host_stats st;
    uint8_t *out = aligned(2 * MIB);

    assert(bring_up(512) == EFI_SUCCESS);
    memset(out, 0, 2 * MIB);
    assert(block->ReadBlocks(block, 1, 0, MIB, out) == EFI_SUCCESS);
    assert(memcmp(out, disk, MIB) == 0);
    vans_host_stats_get(&st);
    assert(st.n_submit == 1 && st.last_pages == 256);  // one command, a PRP list of 255 entries

    memset(out, 0, 2 * MIB);
    assert(block->ReadBlocks(block, 1, 5, 2 * MIB, out) == EFI_SUCCESS);
    assert(memcmp(out, disk + 5 * 512, 2 * MIB) == 0);
    vans_host_stats_get(&st);
    assert(st.n_submit == 3 && st.last_pages == 256 && st.n_nonread == 0 && st.bad_dma == 0);  // split into two 1 MiB commands
    free(out);
}

static void dxe_writeblocks_refused(void)
{
    struct vans_host_stats st;
    uint8_t *buf = aligned(4096);

    assert(bring_up(512) == EFI_SUCCESS);
    memset(buf, 0, 4096);
    assert(block->WriteBlocks(block, 1, 5, 1024, buf) == EFI_WRITE_PROTECTED);
    assert(count_lines("nvme-dxe: write refused lba=0x5 blocks=2") == 1);
    vans_host_stats_get(&st);
    assert(st.dxe_wref == 1 && st.n_submit == 0);  // counted where EL2 sees it, nothing submitted

    for (unsigned i = 0; i < 8; i++)  // eight lines in all, then only the count
        assert(block->WriteBlocks(block, 1, 100 + i, 512, buf) == EFI_WRITE_PROTECTED);
    assert(count_prefix("nvme-dxe: write refused") == 8);
    vans_host_stats_get(&st);
    assert(st.dxe_wref == 9 && st.n_submit == 0);
    free(buf);
}

static void dxe_publishes_vans_window_in_pcds(void)
{
    fresh(512);
    vans_host_set_window(100, 199);
    assert(OpenBootNvmeInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(test_win_first == 100 && test_win_last == 199);
}

static void dxe_bad_info_magic_no_blockio(void)
{
    struct vans_host_stats st;

    fresh(512);
    vans_host_corrupt_magic(0x12345678);
    assert(OpenBootNvmeInitialize(NULL, NULL) != EFI_SUCCESS);
    assert(block == NULL && ebs_notify == NULL);
    assert(count_lines("nvme-dxe: vans info bad magic 0x12345678") == 1);
    vans_host_stats_get(&st);
    assert(st.admin == 0 && st.n_submit == 0);

    fresh(512);
    vans_host_corrupt_version(1);
    assert(OpenBootNvmeInitialize(NULL, NULL) != EFI_SUCCESS);
    assert(block == NULL);
    assert(count_lines("nvme-dxe: vans info bad version 0x1") == 1);

    fresh(1000);  // a block size that is not a power of two between 512 and 4096
    assert(OpenBootNvmeInitialize(NULL, NULL) != EFI_SUCCESS);
    assert(block == NULL);
    assert(count_prefix("nvme-dxe: vans info bad geometry lba=1000") == 1);
}

static void dxe_ebs_resets_vans(void)
{
    struct vans_host_stats st;
    uint8_t *out = aligned(4096);

    assert(bring_up(512) == EFI_SUCCESS);
    assert(ebs_notify != NULL);
    vans_host_stats_get(&st);
    assert((st.csts & 1) == 1 && st.resets == 0);
    ebs_notify(NULL, NULL);
    vans_host_stats_get(&st);
    assert((st.csts & 1) == 0 && st.resets == 1);
    assert(block->ReadBlocks(block, 1, 0, 512, out) == EFI_DEVICE_ERROR);
    vans_host_stats_get(&st);
    assert(st.n_submit == 0);
    free(out);
}

static void dxe_timeout_latches_failed(void)
{
    struct vans_host_stats st;
    uint8_t *out = aligned(4096);

    assert(bring_up(512) == EFI_SUCCESS);
    vans_host_set_hang(1);
    assert(block->ReadBlocks(block, 1, 0, 4096, out) == EFI_DEVICE_ERROR);
    vans_host_stats_get(&st);
    assert(st.n_submit == 1);
    assert(block->ReadBlocks(block, 1, 0, 4096, out) == EFI_DEVICE_ERROR);
    vans_host_stats_get(&st);
    assert(st.n_submit == 1);  // failed at once, nothing submitted
    free(out);
}

int main(void)
{
    dxe_vans_bringup_and_read();
    dxe_read_1mib_and_split_2mib();
    dxe_writeblocks_refused();
    dxe_publishes_vans_window_in_pcds();
    dxe_bad_info_magic_no_blockio();
    dxe_ebs_resets_vans();
    dxe_timeout_latches_failed();
    assert(device_paths_checked > 0);
    puts("OpenBoot NVMe tests OK");
    return 0;
}
