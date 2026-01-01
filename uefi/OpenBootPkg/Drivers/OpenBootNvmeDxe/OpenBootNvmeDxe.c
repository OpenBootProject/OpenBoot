/** @file
  OpenBoot vANS client: the firmware's read-only view of the internal NVMe disk.

  EL2 owns the Apple ANS coprocessor. This driver sees only vANS (include/vans_regs.h): the NVMe register shape EL2 emulates, a
  read-only info page, and linear tag doorbells. It never touches the real ANS, SART or NVMMU, and it never writes the disk:
  WriteBlocks is refused (and counted where EL2 reads it), and there is no flush or format path. Commands are polled, one at a
  time on tag 0, with a bounded wait; a timeout latches the device as failed.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/IoLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/PcdLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Guid/EventGroup.h>

#define VANS_U8   UINT8
#define VANS_U32  UINT32
#define VANS_U64  UINT64
#include "../../../../include/vans_regs.h"

#define NVME_CC_EN            BIT0
#define NVME_CSTS_RDY         BIT0
#define NVME_CSTS_CFS         BIT1
#define NVME_CC_ENABLE        (NVME_CC_EN | (6U << 16) | (4U << 20))  // IOSQES 64 bytes, IOCQES 16 bytes
#define NVME_CREATE_CQ        0x05
#define NVME_CREATE_SQ        0x01
#define NVME_IDENTIFY         0x06
#define NVME_READ             0x02
#define NVME_QUEUE_CONTIG     BIT0
#define NVME_QUEUE_DEPTH      VANS_ADMIN_DEPTH  // both pairs; one command in flight, always on tag 0
#define NVME_MAX_PAGES        256
#define NVME_MAX_TRANSFER     (NVME_MAX_PAGES * SIZE_4KB)  // the mediator's MDTS (info page mdts_bytes)
#define NVME_TIMEOUT_LOOPS    1000000
#define NVME_TIMEOUT_NS       2000000000ULL
#define NVME_WREF_LOG_MAX     8

#pragma pack (1)
typedef struct {
  UINT8   Opcode;
  UINT8   Flags;
  UINT8   Tag;
  UINT8   Reserved;
  UINT32  Nsid;
  UINT32  Cdw2;
  UINT32  Cdw3;
  UINT64  Metadata;
  UINT64  Prp1;
  UINT64  Prp2;
  UINT32  Cdw10;
  UINT32  Cdw11;
  UINT32  Cdw12;
  UINT32  Cdw13;
  UINT32  Cdw14;
  UINT32  Cdw15;
} NVME_COMMAND;

typedef struct {
  UINT64  Result;
  UINT32  Reserved;
  UINT16  Tag;
  UINT16  Status;
} NVME_COMPLETION;
#pragma pack ()

STATIC_ASSERT (sizeof (NVME_COMMAND) == 64, "NVMe SQE size");
STATIC_ASSERT (sizeof (NVME_COMPLETION) == 16, "NVMe CQE size");

// The mediator takes a queue base only if it is page aligned: the ring and the completion array each get one page.
typedef struct {
  NVME_COMMAND     Commands[SIZE_4KB / sizeof (NVME_COMMAND)];
  NVME_COMPLETION  Completions[SIZE_4KB / sizeof (NVME_COMPLETION)];
  UINT32           Head;
  UINT32           Phase;
} NVME_QUEUE;

typedef struct {
  EFI_BLOCK_IO_PROTOCOL  BlockIo;
  EFI_BLOCK_IO_MEDIA     Media;
  UINT64                 Base;
  BOOLEAN                Failed;
  UINT32                 WriteRefused;
} OPENBOOT_NVME_PRIVATE;

STATIC OPENBOOT_NVME_PRIVATE  mNvme;
STATIC NVME_QUEUE  mAdminQueue __attribute__((aligned (SIZE_4KB)));
STATIC NVME_QUEUE  mIoQueue __attribute__((aligned (SIZE_4KB)));
STATIC UINT64  mPrpList[NVME_MAX_PAGES - 1] __attribute__((aligned (SIZE_4KB)));
STATIC UINT8  mIdentifyData[SIZE_4KB] __attribute__((aligned (SIZE_4KB)));

typedef struct {
  VENDOR_DEVICE_PATH       Node;
  EFI_DEVICE_PATH_PROTOCOL  End;
} NVME_DEVICE_PATH;

STATIC NVME_DEVICE_PATH  mDevicePath = {
  {
    { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { sizeof (VENDOR_DEVICE_PATH), 0 } },
    // gOpenBootNvmeDevicePathGuid: each controller needs its own device path.
    { 0xb26dc933, 0xa2e4, 0x4f72, { 0x95, 0xa4, 0x1f, 0x5e, 0x5b, 0x50, 0xcb, 0x95 } }
  },
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

STATIC
VOID
NvmeWrite32 (
  IN UINT64  Offset,
  IN UINT32  Value
  )
{
  MmioWrite32 ((UINTN)(mNvme.Base + Offset), Value);
}

STATIC
UINT32
NvmeRead32 (
  IN UINT64  Offset
  )
{
  return MmioRead32 ((UINTN)(mNvme.Base + Offset));
}

STATIC
VOID
NvmeWrite64 (
  IN UINT64  Offset,
  IN UINT64  Value
  )
{
  NvmeWrite32 (Offset, (UINT32)Value);
  NvmeWrite32 (Offset + 4, (UINT32)(Value >> 32));
}

// One command on tag 0 of a queue pair, polled. Every poll round also reads CSTS: that read traps to EL2, whose exit path reaps the
// completion and writes it into the CQ this loop watches (and CFS, set by EL2 when the coprocessor is gone, ends the wait early).
STATIC
EFI_STATUS
NvmeExec (
  IN NVME_QUEUE    *Queue,
  IN NVME_COMMAND  *Command,
  IN BOOLEAN       Admin
  )
{
  NVME_COMPLETION  *Cqe;
  UINT32           Loop;
  UINT64           StartTime;
  UINT64           Now;
  UINT64           Elapsed;
  UINT16           Status;
  UINT16           Tag;

  CopyMem (&Queue->Commands[0], Command, sizeof (*Command));
  Queue->Commands[0].Tag = 0;
  WriteBackDataCacheRange (&Queue->Commands[0], sizeof (Queue->Commands[0]));
  ArmDataMemoryBarrier ();
  NvmeWrite32 (Admin ? VANS_LINEAR_ASQ_DB : VANS_LINEAR_IOSQ_DB, 0);
  StartTime = GetTimeInNanoSecond (GetPerformanceCounter ());

  for (Loop = 0; Loop < NVME_TIMEOUT_LOOPS; ++Loop) {
    ArmDataMemoryBarrier ();
    Cqe = &Queue->Completions[Queue->Head];
    InvalidateDataCacheRange (Cqe, sizeof (*Cqe));
    if ((Cqe->Status & 1) == Queue->Phase) {
      Tag    = Cqe->Tag;
      Status = Cqe->Status >> 1;
      Queue->Head++;
      if (Queue->Head == NVME_QUEUE_DEPTH) {
        Queue->Head = 0;
        Queue->Phase ^= 1;
      }
      NvmeWrite32 (Admin ? VANS_DB_ACQ : VANS_DB_IOCQ, Queue->Head);
      return ((Tag != 0) || (Status != 0)) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
    }
    if ((NvmeRead32 (VANS_CSTS) & NVME_CSTS_CFS) != 0) {
      mNvme.Failed = TRUE;
      return EFI_DEVICE_ERROR;
    }
    Now = GetTimeInNanoSecond (GetPerformanceCounter ());
    Elapsed = Now >= StartTime ? Now - StartTime : StartTime - Now;
    if (Elapsed >= NVME_TIMEOUT_NS) {
      mNvme.Failed = TRUE;
      return EFI_DEVICE_ERROR;
    }
  }
  mNvme.Failed = TRUE;
  return EFI_DEVICE_ERROR;
}

STATIC
EFI_STATUS
NvmeControllerReady (
  IN BOOLEAN  Enable
  )
{
  UINT32  Loop;

  if (Enable) {
    NvmeWrite32 (VANS_CC, NVME_CC_ENABLE);
  } else {
    NvmeWrite32 (VANS_CC, NvmeRead32 (VANS_CC) & ~NVME_CC_EN);
  }
  for (Loop = 0; Loop < NVME_TIMEOUT_LOOPS; ++Loop) {
    if (((NvmeRead32 (VANS_CSTS) & NVME_CSTS_RDY) != 0) == Enable) {
      return EFI_SUCCESS;
    }
  }
  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
NvmeCreateQueue (
  IN BOOLEAN  Sq
  )
{
  NVME_COMMAND  Command;

  ZeroMem (&Command, sizeof (Command));
  Command.Cdw10 = 1 | ((NVME_QUEUE_DEPTH - 1) << 16);
  if (Sq) {
    Command.Opcode = NVME_CREATE_SQ;
    Command.Prp1 = (UINTN)&mIoQueue.Commands;
    Command.Cdw11 = NVME_QUEUE_CONTIG | (1U << 16);  // PC, completes to CQ 1
  } else {
    Command.Opcode = NVME_CREATE_CQ;
    Command.Prp1 = (UINTN)&mIoQueue.Completions;
    Command.Cdw11 = NVME_QUEUE_CONTIG;  // PC only: no interrupts, completion is polled
  }
  return NvmeExec (&mAdminQueue, &Command, TRUE);
}

// The proven order: controller off, admin queue, controller on and ready, Identify NS 1, IO CQ, IO SQ. All of it is answered by EL2.
STATIC
EFI_STATUS
NvmeInitializeController (
  IN UINT64  Nsze
  )
{
  NVME_COMMAND  Command;
  EFI_STATUS    Status;
  UINT64        IdentifyNsze;

  ZeroMem (&mAdminQueue, sizeof (mAdminQueue));
  ZeroMem (&mIoQueue, sizeof (mIoQueue));
  mAdminQueue.Phase = 1;
  mIoQueue.Phase = 1;

  Status = NvmeControllerReady (FALSE);
  if (EFI_ERROR (Status)) return Status;
  NvmeWrite64 (VANS_ASQ, (UINTN)&mAdminQueue.Commands);
  NvmeWrite64 (VANS_ACQ, (UINTN)&mAdminQueue.Completions);
  NvmeWrite32 (VANS_AQA, (NVME_QUEUE_DEPTH - 1) | ((NVME_QUEUE_DEPTH - 1) << 16));
  Status = NvmeControllerReady (TRUE);
  if (EFI_ERROR (Status)) return Status;

  ZeroMem (&Command, sizeof (Command));
  Command.Opcode = NVME_IDENTIFY;
  Command.Nsid = 1;
  Command.Cdw10 = 0;
  Command.Prp1 = (UINTN)mIdentifyData;
  ZeroMem (mIdentifyData, sizeof (mIdentifyData));
  Status = NvmeExec (&mAdminQueue, &Command, TRUE);
  if (EFI_ERROR (Status)) return Status;
  CopyMem (&IdentifyNsze, mIdentifyData, sizeof (IdentifyNsze));
  if (IdentifyNsze != Nsze) {
    return EFI_DEVICE_ERROR;
  }

  Status = NvmeCreateQueue (FALSE);
  if (EFI_ERROR (Status)) return Status;
  return NvmeCreateQueue (TRUE);
}

STATIC
VOID
EFIAPI
NvmeExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  // Windows brings vANS up itself: leave it reset, and let nothing of ours touch it again.
  mNvme.Failed = TRUE;
  NvmeControllerReady (FALSE);
}

EFI_STATUS
EFIAPI
OpenBootNvmeReset (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN BOOLEAN                ExtendedVerification
  )
{
  return EFI_UNSUPPORTED;
}

// One command of at most NVME_MAX_TRANSFER bytes at a page aligned Address.
STATIC
EFI_STATUS
NvmeReadChunk (
  IN EFI_LBA  Lba,
  IN UINT64   Address,
  IN UINTN    Bytes
  )
{
  NVME_COMMAND  Command;
  EFI_STATUS    Status;
  UINTN         Pages;
  UINTN         Index;

  Pages = (Bytes + SIZE_4KB - 1) / SIZE_4KB;
  ZeroMem (&Command, sizeof (Command));
  Command.Opcode = NVME_READ;
  Command.Nsid = 1;
  Command.Prp1 = Address;
  Command.Cdw10 = (UINT32)Lba;
  Command.Cdw11 = (UINT32)(Lba >> 32);
  Command.Cdw12 = (UINT32)(Bytes / mNvme.Media.BlockSize) - 1;
  if (Pages == 2) {
    Command.Prp2 = Address + SIZE_4KB;
  } else if (Pages > 2) {
    for (Index = 1; Index < Pages; ++Index) {
      mPrpList[Index - 1] = Address + Index * SIZE_4KB;
    }
    WriteBackDataCacheRange (mPrpList, (Pages - 1) * sizeof (UINT64));
    Command.Prp2 = (UINTN)mPrpList;
  }

  Status = NvmeExec (&mIoQueue, &Command, FALSE);
  if (!EFI_ERROR (Status)) {
    InvalidateDataCacheRange ((VOID *)(UINTN)Address, Bytes);
  }
  return Status;
}

EFI_STATUS
EFIAPI
OpenBootNvmeReadBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  OUT VOID                  *Buffer
  )
{
  EFI_STATUS  Status;
  UINTN       Chunk;
  UINT64      Address;
  UINT64      Blocks;

  if (mNvme.Failed) return EFI_DEVICE_ERROR;
  if (MediaId != mNvme.Media.MediaId) return EFI_MEDIA_CHANGED;
  if (!mNvme.Media.MediaPresent) return EFI_NO_MEDIA;
  if (BufferSize == 0) return EFI_SUCCESS;
  if ((Buffer == NULL) || ((BufferSize % mNvme.Media.BlockSize) != 0)) {
    return (Buffer == NULL) ? EFI_INVALID_PARAMETER : EFI_BAD_BUFFER_SIZE;
  }
  if (((UINTN)Buffer & (mNvme.Media.IoAlign - 1)) != 0) {
    return EFI_INVALID_PARAMETER;
  }
  Blocks = BufferSize / mNvme.Media.BlockSize;
  if ((Lba > mNvme.Media.LastBlock) || (Blocks - 1 > mNvme.Media.LastBlock - Lba)) {
    return EFI_INVALID_PARAMETER;
  }

  Address = (UINTN)Buffer;
  while (BufferSize != 0) {
    Chunk = BufferSize < NVME_MAX_TRANSFER ? BufferSize : NVME_MAX_TRANSFER;
    Status = NvmeReadChunk (Lba, Address, Chunk);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    Lba += Chunk / mNvme.Media.BlockSize;
    Address += Chunk;
    BufferSize -= Chunk;
  }
  return EFI_SUCCESS;
}

// The firmware never writes the disk. A refusal is counted where EL2 reads it (monitor nvme).
EFI_STATUS
EFIAPI
OpenBootNvmeWriteBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  )
{
  mNvme.WriteRefused++;
  if (mNvme.WriteRefused <= NVME_WREF_LOG_MAX) {
    DEBUG ((
      DEBUG_ERROR,
      "nvme-dxe: write refused lba=0x%lx blocks=%lu\n",
      (UINT64)Lba,
      (UINT64)(BufferSize / mNvme.Media.BlockSize)
      ));
  }
  NvmeWrite32 (VANS_GSTAT_DXE_WREF, mNvme.WriteRefused);
  return EFI_WRITE_PROTECTED;
}

// Read-only media: there is nothing to flush and no command for it.
EFI_STATUS
EFIAPI
OpenBootNvmeFlushBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  return mNvme.Media.MediaPresent ? EFI_SUCCESS : EFI_NO_MEDIA;
}

EFI_STATUS
EFIAPI
OpenBootNvmeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  CONST OPENBOOT_VANS_EXTENSION  *Vans;
  struct vans_info               Info;
  UINT32                         *Words;
  UINTN                          Index;
  EFI_HANDLE                     Handle;
  EFI_EVENT                      Event;
  EFI_STATUS                     Status;

  ZeroMem (&mNvme, sizeof (mNvme));
  Vans = (VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_VANS);
  if (Vans == NULL) {
    return EFI_UNSUPPORTED;
  }
  mNvme.Base = Vans->Base;

  Words = (UINT32 *)&Info;
  for (Index = 0; Index < sizeof (Info) / sizeof (UINT32); ++Index) {
    Words[Index] = NvmeRead32 (VANS_INFO + Index * sizeof (UINT32));
  }
  if (Info.magic != VANS_INFO_MAGIC) {
    DEBUG ((DEBUG_ERROR, "nvme-dxe: vans info bad magic 0x%x\n", Info.magic));
    return EFI_UNSUPPORTED;
  }
  if (Info.version != VANS_INFO_VERSION) {
    DEBUG ((DEBUG_ERROR, "nvme-dxe: vans info bad version 0x%x\n", Info.version));
    return EFI_UNSUPPORTED;
  }
  if ((Info.lba_bytes < 512) || (Info.lba_bytes > SIZE_4KB) || ((Info.lba_bytes & (Info.lba_bytes - 1)) != 0) || (Info.nsze == 0)) {
    DEBUG ((DEBUG_ERROR, "nvme-dxe: vans info bad geometry lba=%u nsze=0x%lx\n", Info.lba_bytes, Info.nsze));
    return EFI_UNSUPPORTED;
  }
  DEBUG ((DEBUG_INFO, "nvme-dxe: vans lba=%u nsze=0x%lx ro=1\n", Info.lba_bytes, Info.nsze));
  PcdSet64S (PcdOpenBootVansWinFirst, Info.win_first);
  PcdSet64S (PcdOpenBootVansWinLast, Info.win_last);

  Status = NvmeInitializeController (Info.nsze);
  if (!EFI_ERROR (Status)) {
    Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_NOTIFY, NvmeExitBootServices, NULL, &gEfiEventExitBootServicesGuid, &Event);
  }
  if (EFI_ERROR (Status)) {
    NvmeControllerReady (FALSE);
    return Status;
  }

  mNvme.BlockIo.Revision = EFI_BLOCK_IO_PROTOCOL_REVISION;
  mNvme.BlockIo.Media = &mNvme.Media;
  mNvme.BlockIo.Reset = OpenBootNvmeReset;
  mNvme.BlockIo.ReadBlocks = OpenBootNvmeReadBlocks;
  mNvme.BlockIo.WriteBlocks = OpenBootNvmeWriteBlocks;
  mNvme.BlockIo.FlushBlocks = OpenBootNvmeFlushBlocks;
  mNvme.Media.MediaId = 1;
  mNvme.Media.MediaPresent = TRUE;
  mNvme.Media.ReadOnly = TRUE;
  mNvme.Media.BlockSize = Info.lba_bytes;
  mNvme.Media.LastBlock = Info.nsze - 1;
  mNvme.Media.IoAlign = SIZE_4KB;

  Handle = NULL;
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiBlockIoProtocolGuid,
                  &mNvme.BlockIo,
                  &gEfiDevicePathProtocolGuid,
                  &mDevicePath,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    mNvme.Failed = TRUE;
    NvmeControllerReady (FALSE);
  }
  return Status;
}
