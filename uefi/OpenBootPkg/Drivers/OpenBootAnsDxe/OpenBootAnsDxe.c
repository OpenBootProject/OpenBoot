/** @file
  OpenBoot native ANS driver: the firmware's read-only view of the internal NVMe disk when the guest owns the real Apple ANS coprocessor.

  An ANS_NATIVE launch (the EXT_NVME record has OPENBOOT_NVME_F_NATIVE): EL2 audited the GPT, serves the read-only info page of include/ans_native.h and
  released the controller in the QUIESCE form. This driver starts it (RTKit, then the NVMe queues) with the obans core that the Windows driver runs,
  reads through the core's SCSI layer, one command at a time and polled, serves the coprocessor's mailbox from a 10 ms timer, and at
  ExitBootServices releases the controller in the QUIESCE form again, so that the Windows driver finds it as this driver found it.
  It never writes the disk: the core is compiled without a WRITE or FLUSH builder, WriteBlocks is refused.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <Uefi.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/PcdLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Guid/EventGroup.h>

#include "AnsCoreTypes.h"

#define ANS_SLOT           0x4000U                 // queues, TCB arrays and the Identify page: one 16 KiB slot each
#define ANS_SLOTS          7U
#define ANS_SLOT_UNITS     9U                      // asq, acq, iosq, iocq, ident (one each), the two TCB arrays (two each: 256 TCBs of 128 bytes)
#define ANS_PRP_BYTES      (OBANS_MAX_TAGS * SIZE_4KB)
#define ANS_RTK_BYTES      SIZE_4MB                // the coprocessor's buffers (the Windows driver's budget)
#define ANS_MAX_TRANSFER   SIZE_1MB
#define ANS_POOL_BYTES     (ANS_SLOT_UNITS * ANS_SLOT + ANS_PRP_BYTES + ANS_RTK_BYTES + ANS_MAX_TRANSFER)
#define ANS_POLL_US        5U
#define ANS_IO_WAIT_US     5000000U
#define ANS_SERVICE_100NS  100000U                 // 10 ms
#define ANS_WREF_LOG_MAX   8U

typedef struct {
  EFI_BLOCK_IO_PROTOCOL  BlockIo;
  EFI_BLOCK_IO_MEDIA     Media;
  UINT64                 Base[3];                  // ANSN_R_NVME, ANSN_R_ASC, ANSN_R_SART
  struct obans           Core;
  struct obans_mem       Mem;
  struct ansn_info       Info;
  EFI_EVENT              Timer;
  BOOLEAN                Up;
  UINT32                 WriteRefused;
} OPENBOOT_ANS_PRIVATE;

STATIC OPENBOOT_ANS_PRIVATE  mAns;

typedef struct {
  VENDOR_DEVICE_PATH        Node;
  EFI_DEVICE_PATH_PROTOCOL  End;
} ANS_DEVICE_PATH;

// Each driver has its own device path (uefi/tests/test_firmware.py): this is not OpenBootNvmeDxe's. The boot policy names a partition by its GUID, not
// by the disk's path, so it finds the same ESP under either driver.
STATIC ANS_DEVICE_PATH  mDevicePath = {
  {
    { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { sizeof (VENDOR_DEVICE_PATH), 0 } },
    { 0x5d0f6c1a, 0x7b3e, 0x4c62, { 0x8a, 0x41, 0x2e, 0x9b, 0x1c, 0x77, 0xd0, 0x34 } }
  },
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

// ---- the core's register access ----

STATIC
u32
AnsRd32 (
  void  *Ctx,
  u32   Region,
  u32   Off
  )
{
  return MmioRead32 ((UINTN)(mAns.Base[Region] + Off));
}

STATIC
void
AnsWr32 (
  void  *Ctx,
  u32   Region,
  u32   Off,
  u32   Value
  )
{
  MmioWrite32 ((UINTN)(mAns.Base[Region] + Off), Value);
}

STATIC
u64
AnsRd64 (
  void  *Ctx,
  u32   Region,
  u32   Off
  )
{
  return MmioRead64 ((UINTN)(mAns.Base[Region] + Off));
}

STATIC
void
AnsWr64 (
  void  *Ctx,
  u32   Region,
  u32   Off,
  u64   Value
  )
{
  MmioWrite64 ((UINTN)(mAns.Base[Region] + Off), Value);
}

STATIC
void
AnsStall (
  void  *Ctx,
  u32   Us
  )
{
  MicroSecondDelay (Us);
}

// ---- service and release ----

// The coprocessor's mailbox (syslog lines to acknowledge), every 10 ms. Runs at TPL_NOTIFY, as every entry into the core does.
STATIC
VOID
EFIAPI
AnsService (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mAns.Up && !obans_service (&mAns.Core)) {
    mAns.Up = FALSE;
    DEBUG ((DEBUG_ERROR, "ans-dxe: the coprocessor crashed (why %u)\n", mAns.Core.rtk.why));
  }
}

// The Windows driver starts the controller itself and needs it as EL2 left it for us: queues deleted, CC.EN 0, RTKit QUIESCED.
STATIC
VOID
EFIAPI
AnsExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  int  Rc;

  if (mAns.Timer != NULL) {
    gBS->SetTimer (mAns.Timer, TimerCancel, 0);
  }
  if (mAns.Core.tags != 0) {
    Rc = obans_release (&mAns.Core, OBANS_REL_QUIESCE);
    DEBUG ((Rc == 0 ? DEBUG_INFO : DEBUG_ERROR, "ans-dxe: released (quiesce) rc=%d\n", Rc));
  }
  mAns.Up = FALSE;
}

// ---- Block I/O ----

EFI_STATUS
EFIAPI
OpenBootAnsReset (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN BOOLEAN                ExtendedVerification
  )
{
  return EFI_UNSUPPORTED;
}

// One READ(16) of at most ANS_MAX_TRANSFER bytes into a 4 KiB aligned buffer (identity mapped: the address is what the controller is given).
STATIC
EFI_STATUS
AnsReadChunk (
  IN EFI_LBA  Lba,
  IN UINT64   Address,
  IN UINT32   Bytes
  )
{
  struct obans_req  Req;
  struct obans_sg   Sg;
  u8                Cdb[16];
  u8                Sense[18];
  u8                Scsi;
  u32               Tag;
  u64               Done[OBANS_MASK_WORDS];
  u32               Blocks;
  u32               Waited;
  UINTN             Index;
  enum obans_rc     Rc;
  EFI_TPL           Tpl;

  Blocks = Bytes / mAns.Media.BlockSize;
  ZeroMem (Cdb, sizeof (Cdb));
  Cdb[0] = 0x88;
  for (Index = 0; Index < 8; ++Index) {
    Cdb[2 + Index] = (u8)RShiftU64 (Lba, 56 - 8 * Index);
  }
  Cdb[10] = (u8)(Blocks >> 24);
  Cdb[11] = (u8)(Blocks >> 16);
  Cdb[12] = (u8)(Blocks >> 8);
  Cdb[13] = (u8)Blocks;
  Sg.pa = Address;
  Sg.len = Bytes;
  ZeroMem (&Req, sizeof (Req));
  Req.cdb = Cdb;
  Req.cdb_len = sizeof (Cdb);
  Req.sg = &Sg;
  Req.n_sg = 1;
  Req.bytes = Bytes;
  Req.data_in = TRUE;
  Req.sense = Sense;
  Req.sense_cap = sizeof (Sense);
  Req.buf_va = (u8 *)(UINTN)Address;

  Scsi = 0;
  Tag = 0;
  ZeroMem (Done, sizeof (Done));
  Tpl = gBS->RaiseTPL (TPL_NOTIFY);
  Rc = mAns.Up ? obans_scsi (&mAns.Core, &Req, &Tag, &Scsi) : OBANS_ERR;
  if (Rc == OBANS_SUBMITTED) {
    for (Waited = 0; (Done[Tag / 64U] & (1ULL << (Tag % 64U))) == 0; Waited += ANS_POLL_US) {
      if (obans_poll (&mAns.Core, Done) != 0) {
        continue;
      }
      if ((Waited >= ANS_IO_WAIT_US) || (((Waited + ANS_POLL_US) % 1000U < ANS_POLL_US) && !obans_service (&mAns.Core))) {
        break;
      }
      MicroSecondDelay (ANS_POLL_US);
    }
    if ((Done[Tag / 64U] & (1ULL << (Tag % 64U))) == 0) {
      // no completion: the controller is not usable; the tag stays taken, nothing more is sent
      mAns.Up = FALSE;
      Rc = OBANS_ERR;
      DEBUG ((DEBUG_ERROR, "ans-dxe: read lba=0x%lx timed out\n", (UINT64)Lba));
    } else {
      obans_complete (&mAns.Core, Tag, &Scsi, Sense, sizeof (Sense));
      Rc = OBANS_DONE;
    }
  }
  gBS->RestoreTPL (Tpl);
  if ((Rc != OBANS_DONE) || (Scsi != OBANS_SC_GOOD)) {
    return EFI_DEVICE_ERROR;
  }
  InvalidateDataCacheRange ((VOID *)(UINTN)Address, Bytes);
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
OpenBootAnsReadBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  OUT VOID                  *Buffer
  )
{
  EFI_STATUS  Status;
  UINT32      Chunk;
  UINT64      Address;
  UINT64      Blocks;

  if (!mAns.Up) return EFI_DEVICE_ERROR;
  if (MediaId != mAns.Media.MediaId) return EFI_MEDIA_CHANGED;
  if (BufferSize == 0) return EFI_SUCCESS;
  if ((Buffer == NULL) || ((BufferSize % mAns.Media.BlockSize) != 0)) {
    return (Buffer == NULL) ? EFI_INVALID_PARAMETER : EFI_BAD_BUFFER_SIZE;
  }
  if (((UINTN)Buffer & (mAns.Media.IoAlign - 1)) != 0) {
    return EFI_INVALID_PARAMETER;
  }
  Blocks = BufferSize / mAns.Media.BlockSize;
  if ((Lba > mAns.Media.LastBlock) || (Blocks - 1 > mAns.Media.LastBlock - Lba)) {
    return EFI_INVALID_PARAMETER;
  }

  Address = (UINTN)Buffer;
  while (BufferSize != 0) {
    Chunk = BufferSize < ANS_MAX_TRANSFER ? (UINT32)BufferSize : ANS_MAX_TRANSFER;
    Status = AnsReadChunk (Lba, Address, Chunk);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    Lba += Chunk / mAns.Media.BlockSize;
    Address += Chunk;
    BufferSize -= Chunk;
  }
  return EFI_SUCCESS;
}

// The firmware never writes the disk.
EFI_STATUS
EFIAPI
OpenBootAnsWriteBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  )
{
  mAns.WriteRefused++;
  if (mAns.WriteRefused <= ANS_WREF_LOG_MAX) {
    DEBUG ((DEBUG_ERROR, "ans-dxe: write refused lba=0x%lx bytes=%lu\n", (UINT64)Lba, (UINT64)BufferSize));
  }
  return EFI_WRITE_PROTECTED;
}

EFI_STATUS
EFIAPI
OpenBootAnsFlushBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  return EFI_SUCCESS;
}

// ---- start ----

STATIC
VOID
AnsBuf (
  OUT struct obans_buf  *Buf,
  IN  UINT8             *Va,
  IN  UINT32            Len
  )
{
  Buf->va = Va;
  Buf->pa = (UINTN)Va;
  Buf->len = Len;
}

EFI_STATUS
EFIAPI
OpenBootAnsInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  CONST OPENBOOT_NVME_EXTENSION  *Nvme;
  struct ans_io                  Io;
  struct obans_buf               *Slot[ANS_SLOTS];
  UINT8                          *Pool;
  UINT32                         *Words;
  UINTN                          Index;
  EFI_HANDLE                     Handle;
  EFI_EVENT                      Event;
  EFI_STATUS                     Status;
  int                            Rc;

  ZeroMem (&mAns, sizeof (mAns));
  Nvme = (VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_NVME);
  if ((Nvme == NULL) || ((Nvme->Flags & OPENBOOT_NVME_F_NATIVE) == 0)) {
    return EFI_UNSUPPORTED;
  }
  mAns.Base[ANSN_R_NVME] = Nvme->NvmeBase;
  mAns.Base[ANSN_R_ASC] = Nvme->AscBase;
  mAns.Base[ANSN_R_SART] = Nvme->SartBase;

  // the info page: EL2 answers every read; the copy is what the core is started with
  Words = (UINT32 *)&mAns.Info;
  for (Index = 0; Index < sizeof (mAns.Info) / sizeof (UINT32); ++Index) {
    Words[Index] = MmioRead32 ((UINTN)(OPENBOOT_NVME_NATIVE_INFO_BASE + Index * sizeof (UINT32)));
  }
  if ((mAns.Info.magic != ANSN_MAGIC) || (mAns.Info.version != ANSN_VERSION)) {
    DEBUG ((DEBUG_ERROR, "ans-dxe: no info page (magic 0x%x version %u): EL2 did not hand the controller over\n", mAns.Info.magic, mAns.Info.version));
    return EFI_UNSUPPORTED;
  }
  if ((mAns.Info.nvme_pa != Nvme->NvmeBase) || (mAns.Info.asc_pa != Nvme->AscBase) || (mAns.Info.sart_pa != Nvme->SartBase)) {
    DEBUG ((DEBUG_ERROR, "ans-dxe: the handoff's addresses are not the info page's\n"));
    return EFI_UNSUPPORTED;
  }
  // polled: the firmware has no use for the completion line, and an IO CQ with interrupts would raise a line nobody here takes
  mAns.Info.flags &= ~(UINT32)ANSN_F_IRQ;
  // the firmware keeps the depth it has always run: an EL2 image that publishes more tags (the Windows driver's 253) is not taken up here
  if (mAns.Info.hw_tags > 32) {
    mAns.Info.hw_tags = 32;
  }

  Pool = AllocateAlignedPages (EFI_SIZE_TO_PAGES (ANS_POOL_BYTES), ANS_SLOT);
  if (Pool == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  ZeroMem (Pool, ANS_POOL_BYTES);
  Slot[0] = &mAns.Mem.asq;
  Slot[1] = &mAns.Mem.acq;
  Slot[2] = &mAns.Mem.iosq;
  Slot[3] = &mAns.Mem.iocq;
  Slot[4] = &mAns.Mem.ident;
  Slot[5] = &mAns.Mem.atcb;
  Slot[6] = &mAns.Mem.iotcb;
  for (Index = 0; Index < ANS_SLOTS; ++Index) {
    UINTN  Units = (Index >= 5) ? 2U : 1U;
    UINTN  At    = (Index >= 5) ? 5U + (Index - 5U) * 2U : Index;

    AnsBuf (Slot[Index], Pool + At * ANS_SLOT, Units * ANS_SLOT);
  }
  for (Index = 0; Index < OBANS_MAX_TAGS; ++Index) {
    AnsBuf (&mAns.Mem.prp[Index], Pool + ANS_SLOT_UNITS * ANS_SLOT + Index * SIZE_4KB, SIZE_4KB);
  }
  AnsBuf (&mAns.Mem.rtkpool, Pool + ANS_SLOT_UNITS * ANS_SLOT + ANS_PRP_BYTES, ANS_RTK_BYTES);
  AnsBuf (&mAns.Mem.bounce, Pool + ANS_SLOT_UNITS * ANS_SLOT + ANS_PRP_BYTES + ANS_RTK_BYTES, ANS_MAX_TRANSFER);

  ZeroMem (&Io, sizeof (Io));
  Io.rd32 = AnsRd32;
  Io.wr32 = AnsWr32;
  Io.rd64 = AnsRd64;
  Io.wr64 = AnsWr64;
  Io.stall_us = AnsStall;
  Rc = obans_native_start (&mAns.Core, &Io, &mAns.Mem, &mAns.Info);
  DEBUG ((
    Rc == 0 ? DEBUG_INFO : DEBUG_ERROR,
    "ans-dxe: start rc=%d rtk-why=%u rx=%u pool=0x%x lba=%u nsze=0x%lx ro=1\n",
    Rc,
    mAns.Core.rtk.why,
    mAns.Core.rtk.n_rx,
    mAns.Core.rtk.pool_used,
    mAns.Info.lba_bytes,
    mAns.Info.nsze
    ));
  if (Rc != 0) {
    // a session that started and a controller that did not come up: leave the coprocessor as the next owner needs it
    if (mAns.Core.rtk.up) {
      obans_release (&mAns.Core, OBANS_REL_QUIESCE);
    }
    return EFI_DEVICE_ERROR;
  }
  mAns.Up = TRUE;
  PcdSet64S (PcdOpenBootVansWinFirst, mAns.Info.win_first);
  PcdSet64S (PcdOpenBootVansWinLast, mAns.Info.win_last);

  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_NOTIFY, AnsExitBootServices, NULL, &gEfiEventExitBootServicesGuid, &Event);
  if (!EFI_ERROR (Status)) {
    Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_NOTIFY, AnsService, NULL, &mAns.Timer);
  }
  if (!EFI_ERROR (Status)) {
    Status = gBS->SetTimer (mAns.Timer, TimerPeriodic, ANS_SERVICE_100NS);
  }
  if (EFI_ERROR (Status)) {
    AnsExitBootServices (NULL, NULL);
    return Status;
  }

  mAns.BlockIo.Revision = EFI_BLOCK_IO_PROTOCOL_REVISION;
  mAns.BlockIo.Media = &mAns.Media;
  mAns.BlockIo.Reset = OpenBootAnsReset;
  mAns.BlockIo.ReadBlocks = OpenBootAnsReadBlocks;
  mAns.BlockIo.WriteBlocks = OpenBootAnsWriteBlocks;
  mAns.BlockIo.FlushBlocks = OpenBootAnsFlushBlocks;
  mAns.Media.MediaId = 1;
  mAns.Media.MediaPresent = TRUE;
  mAns.Media.ReadOnly = TRUE;
  mAns.Media.BlockSize = mAns.Info.lba_bytes;
  mAns.Media.LastBlock = mAns.Info.nsze - 1;
  mAns.Media.IoAlign = SIZE_4KB;

  Handle = NULL;
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiBlockIoProtocolGuid,
                  &mAns.BlockIo,
                  &gEfiDevicePathProtocolGuid,
                  &mDevicePath,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    AnsExitBootServices (NULL, NULL);
  }
  return Status;
}
