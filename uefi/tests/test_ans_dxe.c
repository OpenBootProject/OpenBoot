// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "device_path_check.h"
#include <PiDxe.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include "nrig.h"

/* OpenBootAnsDxe (the firmware's driver of the real ANS in a NATIVE launch) with the obans core it compiles, against the register-level fake of
 * tests/obans_host/nrig.c. Guest RAM is mapped at its own address (NRIG_RAM_IDENTITY): the driver uses a pointer as the physical address. */

#define NVME_BASE 0x45dcc0000ULL
#define ASC_BASE 0x419600000ULL
#define SART_BASE 0x41dc50000ULL
#define POOL_BASE (NRAM_BASE + 0xA00000) /* what AllocateAlignedPages hands out */
#define READ_BASE (NRAM_BASE + 0x400000) /* the caller's read buffers */

EFI_BOOT_SERVICES *gBS;
UINT64 test_win_first, test_win_last;
EFI_GUID gEfiBlockIoProtocolGuid = {0x964e5b21, 0x6459, 0x11d2, {0x8e, 0x39, 0, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
EFI_GUID gEfiDevicePathProtocolGuid = {0x09576e91, 0x6d3f, 0x11d2, {0x8e, 0x39, 0, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
EFI_GUID gEfiEventExitBootServicesGuid = {0x27abf055, 0xb1b8, 0x4c26, {0x80, 0x48, 0x74, 0x8f, 0x37, 0xba, 0xa2, 0xdf}};

static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_NVME_EXTENSION Ext;
} handoff;
static EFI_BLOCK_IO_PROTOCOL *block;
static EFI_EVENT_NOTIFY ebs_notify, timer_notify;
static unsigned n_timer_set, n_info_rd, tpl_depth;
static char lines[32][200];
static unsigned n_lines;

/* the rig's CHECK (nrig.c) is an assert here */
void dbg_check(int ok, const char *file, int line, const char *expr)
{
    if (!ok) {
        fprintf(stderr, "%s:%d: %s\n", file, line, expr);
        abort();
    }
}

VOID *EFIAPI ZeroMem(VOID *Buffer, UINTN Length) { return memset(Buffer, 0, Length); }
VOID *EFIAPI SetMem(VOID *Buffer, UINTN Length, UINT8 Value) { return memset(Buffer, Value, Length); }
VOID *EFIAPI CopyMem(VOID *Dest, CONST VOID *Src, UINTN Length) { return memmove(Dest, Src, Length); }
INTN EFIAPI CompareMem(CONST VOID *A, CONST VOID *B, UINTN Length) { return memcmp(A, B, Length); }
VOID EFIAPI MemoryFence(VOID) {}
UINT64 EFIAPI RShiftU64(UINT64 Operand, UINTN Count) { return Operand >> Count; }
VOID *EFIAPI InvalidateDataCacheRange(VOID *Address, UINTN Length) { return Address; }
UINTN EFIAPI MicroSecondDelay(UINTN MicroSeconds) { return MicroSeconds; }
CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID) { return &handoff.Core; }
VOID EFIAPI OpenBootHandoffSet(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff) {}
BOOLEAN EFIAPI DebugPrintEnabled(VOID) { return TRUE; }
BOOLEAN EFIAPI DebugPrintLevelEnabled(IN CONST UINTN ErrorLevel) { return TRUE; }
VOID *EFIAPI AllocateAlignedPages(UINTN Pages, UINTN Alignment)
{
    assert(Alignment == 0x4000 && Pages * 4096 <= NRAM_SIZE - 0xA00000);
    return (VOID *)(UINTN)POOL_BASE;
}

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

/* every access lands in one of the node's windows or in the info page */
static int region_of(UINTN a, UINT32 *off)
{
    if (a >= NVME_BASE && a - NVME_BASE < OPENBOOT_NVME_NATIVE_BAR_SIZE)
        return *off = (UINT32)(a - NVME_BASE), ANSN_R_NVME;
    if (a >= ASC_BASE && a - ASC_BASE < OPENBOOT_NVME_NATIVE_ASC_SIZE)
        return *off = (UINT32)(a - ASC_BASE), ANSN_R_ASC;
    if (a >= SART_BASE && a - SART_BASE < OPENBOOT_NVME_NATIVE_SART_SIZE)
        return *off = (UINT32)(a - SART_BASE), ANSN_R_SART;
    assert(0);
    return -1;
}

UINT32 EFIAPI MmioRead32(UINTN Address)
{
    UINT32 off, v = 0;

    if (Address >= OPENBOOT_NVME_NATIVE_INFO_BASE && Address - OPENBOOT_NVME_NATIVE_INFO_BASE < OPENBOOT_NVME_NATIVE_INFO_SIZE) {
        off = (UINT32)(Address - OPENBOOT_NVME_NATIVE_INFO_BASE);
        n_info_rd++;
        if (off + 4 <= sizeof(N.info))
            memcpy(&v, (const char *)&N.info + off, 4);
        return v;
    }
    return N.io.rd32(N.io.ctx, (u32)region_of(Address, &off), off);
}

UINT32 EFIAPI MmioWrite32(UINTN Address, UINT32 Value)
{
    UINT32 off;
    int r = region_of(Address, &off);

    N.io.wr32(N.io.ctx, (u32)r, off, Value);
    return Value;
}

UINT64 EFIAPI MmioRead64(UINTN Address)
{
    UINT32 off;
    int r = region_of(Address, &off);

    return N.io.rd64(N.io.ctx, (u32)r, off);
}

UINT64 EFIAPI MmioWrite64(UINTN Address, UINT64 Value)
{
    UINT32 off;
    int r = region_of(Address, &off);

    N.io.wr64(N.io.ctx, (u32)r, off, Value);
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

static EFI_STATUS EFIAPI create_event(UINT32 Type, EFI_TPL Tpl, EFI_EVENT_NOTIFY Fn, VOID *Ctx, EFI_EVENT *Event)
{
    assert(Type == (EVT_TIMER | EVT_NOTIFY_SIGNAL) && Tpl == TPL_NOTIFY);
    timer_notify = Fn;
    *Event = (EFI_EVENT)(UINTN)2;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI set_timer(EFI_EVENT Event, EFI_TIMER_DELAY Type, UINT64 Time)
{
    assert(Event == (EFI_EVENT)(UINTN)2);
    n_timer_set += Type == TimerPeriodic && Time == 100000;
    return EFI_SUCCESS;
}

static EFI_TPL EFIAPI raise_tpl(EFI_TPL NewTpl)
{
    assert(NewTpl == TPL_NOTIFY);
    tpl_depth++;
    return TPL_APPLICATION;
}

static VOID EFIAPI restore_tpl(EFI_TPL OldTpl)
{
    assert(tpl_depth);
    tpl_depth--;
}

extern EFI_STATUS EFIAPI OpenBootAnsInitialize(EFI_HANDLE, EFI_SYSTEM_TABLE *);

static void fresh(UINT32 nvme_flags)
{
    static EFI_BOOT_SERVICES services;

    memset(&services, 0, sizeof(services));
    services.InstallMultipleProtocolInterfaces = install;
    services.CreateEventEx = create_event_ex;
    services.CreateEvent = create_event;
    services.SetTimer = set_timer;
    services.RaiseTPL = raise_tpl;
    services.RestoreTPL = restore_tpl;
    gBS = &services;
    memset(&handoff, 0, sizeof(handoff));
    handoff.Core.TotalSize = sizeof(handoff);
    handoff.Ext.Header.Type = OPENBOOT_EXT_NVME;
    handoff.Ext.Header.Size = sizeof(handoff.Ext);
    handoff.Ext.NvmeBase = NVME_BASE;
    handoff.Ext.AscBase = ASC_BASE;
    handoff.Ext.SartBase = SART_BASE;
    handoff.Ext.Flags = nvme_flags;
    block = NULL;
    ebs_notify = timer_notify = NULL;
    n_timer_set = n_info_rd = n_lines = tpl_depth = 0;
    test_win_first = test_win_last = 0;
    nrig_init(&N, ANSN_F_IRQ); /* EL2 offers the interrupt; the firmware must not take it */
    N.info.nvme_pa = NVME_BASE, N.info.asc_pa = ASC_BASE, N.info.sart_pa = SART_BASE;
}

static unsigned bad_bytes(const UINT8 *p, UINT64 lba, UINT32 bytes)
{
    unsigned bad = 0;

    for (UINT32 i = 0; i < bytes; i++)
        bad += p[i] != nrig_disk_byte(lba * 4096 + i);
    return bad;
}

static void dxe_starts_reads_and_releases(void)
{
    UINT8 *out = (UINT8 *)(UINTN)READ_BASE;

    fresh(OPENBOOT_NVME_F_NATIVE | OPENBOOT_NVME_F_CCA);
    assert(OpenBootAnsInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(block != NULL && device_paths_checked >= 1);
    assert(N.viol == 0);
    assert(N.sess == NS_UP && N.sq_on && N.cq_on);
    assert(!N.cq_ien); /* polled: no interrupt asked for although the info page offers one */
    assert(block->Media->ReadOnly && block->Media->BlockSize == 4096 && block->Media->LastBlock == NNSZE - 1 && block->Media->IoAlign == 4096);
    assert(test_win_first == NWIN_FIRST && test_win_last == NWIN_LAST);
    assert(n_timer_set == 1 && timer_notify != NULL && ebs_notify != NULL);

    /* one page, then 3 MiB (three commands), each compared with the disk */
    assert(block->ReadBlocks(block, 1, 5, 4096, out) == EFI_SUCCESS && bad_bytes(out, 5, 4096) == 0);
    assert(N.n_io == 1);
    assert(block->ReadBlocks(block, 1, 1000, 3 * 1024 * 1024, out) == EFI_SUCCESS && bad_bytes(out, 1000, 3 * 1024 * 1024) == 0);
    assert(N.n_io == 4 && N.n_wr == 0 && N.n_flush == 0);
    assert(tpl_depth == 0);
    assert(block->ReadBlocks(block, 1, NNSZE - 1, 8192, out) == EFI_INVALID_PARAMETER);
    assert(block->ReadBlocks(block, 2, 0, 4096, out) == EFI_MEDIA_CHANGED);
    assert(block->ReadBlocks(block, 1, 0, 4096, out + 512) == EFI_INVALID_PARAMETER);
    assert(block->WriteBlocks(block, 1, NWIN_FIRST, 4096, out) == EFI_WRITE_PROTECTED);
    assert(N.n_io == 4);

    /* the mailbox service acknowledges a syslog line */
    nrig_push(&N, ((UINT64)ANSN_MSG_SYSLOG_LOG << 52) | 1, ANSN_EP_SYSLOG);
    timer_notify(NULL, NULL);
    assert(N.n_syslog_acked == 1);

    /* ExitBootServices: the controller as the Windows driver needs it */
    ebs_notify(NULL, NULL);
    assert(N.viol == 0);
    assert(N.sess == NS_QUIESCED && !(N.cc & 1) && !N.sq_on && !N.cq_on && N.cpu_control == ANSN_ASC_CPU_RUN);
    for (unsigned i = 2; i < 16; i++)
        assert(N.sart_cfg[i] == 0);
    assert(block->ReadBlocks(block, 1, 0, 4096, out) == EFI_DEVICE_ERROR);
    /* and the next owner starts */
    assert(nrig_start(&N) == 0 && N.viol == 0 && N.n_hello == 2);
}

static void dxe_does_nothing_without_native_or_without_an_info_page(void)
{
    fresh(0); /* an EXT_NVME record that is not NATIVE */
    assert(OpenBootAnsInitialize(NULL, NULL) == EFI_UNSUPPORTED);
    assert(block == NULL && N.n_a2i == 0 && N.n_nvme_wr == 0 && n_info_rd == 0);

    fresh(OPENBOOT_NVME_F_NATIVE);
    N.info.magic = 0; /* EL2 did not hand the controller over */
    assert(OpenBootAnsInitialize(NULL, NULL) == EFI_UNSUPPORTED);
    assert(block == NULL && N.n_a2i == 0 && N.n_nvme_wr == 0);

    fresh(OPENBOOT_NVME_F_NATIVE);
    N.info.asc_pa = ASC_BASE + 0x4000; /* the handoff and the info page disagree */
    assert(OpenBootAnsInitialize(NULL, NULL) == EFI_UNSUPPORTED);
    assert(N.n_a2i == 0 && N.n_nvme_wr == 0);
}

static void dxe_start_failure_leaves_no_block_io(void)
{
    fresh(OPENBOOT_NVME_F_NATIVE);
    N.sess = NS_UP; /* the previous owner left its session up: no HELLO */
    assert(OpenBootAnsInitialize(NULL, NULL) == EFI_DEVICE_ERROR);
    assert(block == NULL && N.n_nvme_wr == 0);
}

int main(void)
{
    dxe_starts_reads_and_releases();
    dxe_does_nothing_without_native_or_without_an_info_page();
    dxe_start_failure_leaves_no_block_io();
    puts("OpenBootAnsDxe tests OK");
    return 0;
}
