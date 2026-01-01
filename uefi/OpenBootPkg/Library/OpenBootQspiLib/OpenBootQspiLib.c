/** @file
  Apple QSPI MC polled PIO transport and SPI NOR operations.

  Register layout and transfer encoding follow AppleQSPIMC; NOR opcodes and
  bounded busy polling follow AppleARMPlatform's SPI flash implementation.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Library/BaseMemoryLib.h>
#include <Library/IoLib.h>
#include <Library/OpenBootQspiLib.h>
#include <Library/TimerLib.h>

#define QSPI_P_TX_FIFO       0x18
#define QSPI_P_RX_FIFO       0x1C
#define QSPI_P_FIFO_STATUS   0x20
#define QSPI_P_FIFO_CONFIG   0x24
#define QSPI_P_IRQ_STATUS    0x30
#define QSPI_C_CONTROL       0x00
#define QSPI_C_IRQ_STATUS    0x2C
#define QSPI_C_FIFO_DEPTHS   0x38
#define QSPI_C_CLOCK_DIVIDER 0x64
#define QSPI_C_COMPLETE      BIT0
#define QSPI_TX_FILL(status) (((status) >> 8) & 0xFF)
#define QSPI_RX_FILL(status) (((status) >> 24) & 0xFF)
#define QSPI_TRANSFER_RX     BIT3
#define QSPI_TRANSFER_FLAGS  (BIT4 | BIT5)
#define QSPI_SINGLE          1U
#define QSPI_QUAD            3U
#define QSPI_TRANSFER_LOOPS  1000000
#define QSPI_FIFO_LOOPS      100000
#define QSPI_WEL_POLLS       10
#define QSPI_PROGRAM_POLLS   4
#define QSPI_SECTOR_POLLS    7
#define QSPI_BLOCK_POLLS     100
#define QSPI_READ_CHUNK      SIZE_4KB
#define QSPI_JEDEC_M5        0xC88317U

STATIC_ASSERT (QSPI_P_IRQ_STATUS + 4 <= OPENBOOT_QSPI_P_WINDOW_SIZE, "QSPI P register outside the mapped window");
STATIC_ASSERT (QSPI_C_CLOCK_DIVIDER + 4 <= OPENBOOT_QSPI_C_WINDOW_SIZE, "QSPI C register outside the mapped window");

STATIC UINT32  mTxDepth;
STATIC UINT32  mSequence;

STATIC
EFI_STATUS
QspiWaitTxSpace (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension
  )
{
  UINT32  Spin;

  for (Spin = 0; Spin < QSPI_FIFO_LOOPS; ++Spin) {
    if (QSPI_TX_FILL (MmioRead32 ((UINTN)(Extension->ControllerPBase + QSPI_P_FIFO_STATUS))) < mTxDepth) {
      return EFI_SUCCESS;
    }
    MicroSecondDelay (1);
  }
  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
QspiPutWord (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension,
  IN UINT32                            Value
  )
{
  EFI_STATUS  Status;

  Status = QspiWaitTxSpace (Extension);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  MmioWrite32 ((UINTN)(Extension->ControllerPBase + QSPI_P_TX_FIFO), Value);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
QspiTransfer (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension,
  IN CONST UINT8                       *Command,
  IN UINT32                            CommandSize,
  IN CONST UINT8                       *TxData OPTIONAL,
  IN UINT32                            TxSize,
  OUT UINT8                            *RxData OPTIONAL,
  IN UINT32                            RxSize,
  IN UINT32                            Turnaround,
  IN UINT32                            WireMode
  )
{
  UINT32      Header;
  UINT32      PayloadSize;
  UINT32      TotalSize;
  UINT32      TxIndex;
  UINT32      RxIndex;
  UINT32      Status;
  UINT32      Spin;
  UINT32      Index;
  UINT32      Bytes;
  UINT32      Value;
  UINT32      DataIndex;
  EFI_STATUS  Result;

  if ((Command == NULL) || (CommandSize == 0) || (CommandSize > 15) ||
      ((TxSize != 0) && (TxData == NULL)) || ((RxSize != 0) && (RxData == NULL)) ||
      ((TxSize != 0) && (RxSize != 0)) || (Turnaround > 255))
  {
    return EFI_INVALID_PARAMETER;
  }
  PayloadSize = (TxSize > RxSize) ? TxSize : RxSize;
  if (CommandSize > MAX_UINT32 - PayloadSize) {
    return EFI_INVALID_PARAMETER;
  }
  TotalSize = CommandSize + PayloadSize;

  Header = (CommandSize << 16) | (Turnaround << 24) |
           ((mSequence & 0xF) << 12) | QSPI_TRANSFER_FLAGS | WireMode;
  if (RxSize != 0) {
    Header |= QSPI_TRANSFER_RX;
  }
  mSequence = (mSequence + 1) & 0xF;
  Result = QspiPutWord (Extension, Header);
  if (EFI_ERROR (Result)) return Result;
  Result = QspiPutWord (Extension, PayloadSize);
  if (EFI_ERROR (Result)) return Result;

  TxIndex = 0;
  RxIndex = 0;
  while ((TxIndex < TotalSize) &&
         (QSPI_TX_FILL (MmioRead32 ((UINTN)(Extension->ControllerPBase + QSPI_P_FIFO_STATUS))) < mTxDepth))
  {
    Value = 0;
    Bytes = MIN (4, TotalSize - TxIndex);
    for (Index = 0; Index < Bytes; ++Index) {
      if (TxIndex + Index < CommandSize) {
        Value |= (UINT32)Command[TxIndex + Index] << (Index * 8);
      } else if (TxData != NULL) {
        DataIndex = TxIndex + Index - CommandSize;
        if (DataIndex < TxSize) {
          Value |= (UINT32)TxData[DataIndex] << (Index * 8);
        }
      }
    }
    Result = QspiPutWord (Extension, Value);
    if (EFI_ERROR (Result)) return Result;
    TxIndex += Bytes;
  }

  MmioWrite32 ((UINTN)(Extension->ControllerCBase + QSPI_C_CONTROL), 1);
  for (Spin = 0; Spin < QSPI_TRANSFER_LOOPS; ++Spin) {
    Status = MmioRead32 ((UINTN)(Extension->ControllerPBase + QSPI_P_FIFO_STATUS));
    while ((RxIndex < RxSize) && (QSPI_RX_FILL (Status) != 0)) {
      Value = MmioRead32 ((UINTN)(Extension->ControllerPBase + QSPI_P_RX_FIFO));
      Bytes = MIN (4, RxSize - RxIndex);
      for (Index = 0; Index < Bytes; ++Index) {
        RxData[RxIndex + Index] = (UINT8)(Value >> (Index * 8));
      }
      RxIndex += Bytes;
      Status = MmioRead32 ((UINTN)(Extension->ControllerPBase + QSPI_P_FIFO_STATUS));
    }
    while ((TxIndex < TotalSize) && (QSPI_TX_FILL (Status) < mTxDepth)) {
      Value = 0;
      Bytes = MIN (4, TotalSize - TxIndex);
      for (Index = 0; Index < Bytes; ++Index) {
        if (TxIndex + Index < CommandSize) {
          Value |= (UINT32)Command[TxIndex + Index] << (Index * 8);
        } else if (TxData != NULL) {
          DataIndex = TxIndex + Index - CommandSize;
          if (DataIndex < TxSize) {
            Value |= (UINT32)TxData[DataIndex] << (Index * 8);
          }
        }
      }
      MmioWrite32 ((UINTN)(Extension->ControllerPBase + QSPI_P_TX_FIFO), Value);
      TxIndex += Bytes;
      Status = MmioRead32 ((UINTN)(Extension->ControllerPBase + QSPI_P_FIFO_STATUS));
    }

    Status = MmioRead32 ((UINTN)(Extension->ControllerCBase + QSPI_C_IRQ_STATUS));
    if ((Status & QSPI_C_COMPLETE) != 0) {
      Status = MmioRead32 ((UINTN)(Extension->ControllerPBase + QSPI_P_FIFO_STATUS));
      while ((RxIndex < RxSize) && (QSPI_RX_FILL (Status) != 0)) {
        Value = MmioRead32 ((UINTN)(Extension->ControllerPBase + QSPI_P_RX_FIFO));
        Bytes = MIN (4, RxSize - RxIndex);
        for (Index = 0; Index < Bytes; ++Index) {
          RxData[RxIndex + Index] = (UINT8)(Value >> (Index * 8));
        }
        RxIndex += Bytes;
        Status = MmioRead32 ((UINTN)(Extension->ControllerPBase + QSPI_P_FIFO_STATUS));
      }
      Status = MmioRead32 ((UINTN)(Extension->ControllerCBase + QSPI_C_IRQ_STATUS));
      MmioWrite32 ((UINTN)(Extension->ControllerCBase + QSPI_C_IRQ_STATUS), Status);
      Status = MmioRead32 ((UINTN)(Extension->ControllerPBase + QSPI_P_IRQ_STATUS));
      MmioWrite32 ((UINTN)(Extension->ControllerPBase + QSPI_P_IRQ_STATUS), Status);
      return ((TxIndex == TotalSize) && (RxIndex == RxSize)) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
    }
  }
  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
QspiReadStatus (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension,
  OUT UINT8                            *Status
  )
{
  UINT8  Command = 0x05;

  return QspiTransfer (Extension, &Command, 1, NULL, 0, Status, 1, 0, QSPI_SINGLE);
}

STATIC
EFI_STATUS
QspiWaitReady (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension,
  IN UINT32                            PollCount,
  IN UINT32                            DelayUs
  )
{
  UINT32      Poll;
  UINT8       Status;
  EFI_STATUS  Result;

  for (Poll = 0; Poll < PollCount; ++Poll) {
    Result = QspiReadStatus (Extension, &Status);
    if (EFI_ERROR (Result)) return Result;
    if ((Status & BIT0) == 0) return EFI_SUCCESS;
    MicroSecondDelay (DelayUs);
  }
  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
QspiWriteEnable (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension
  )
{
  UINT8       Command = 0x06;
  UINT8       Status;
  UINT32      Poll;
  EFI_STATUS  Result;

  Result = QspiTransfer (Extension, &Command, 1, NULL, 0, NULL, 0, 0, QSPI_SINGLE);
  if (EFI_ERROR (Result)) return Result;
  for (Poll = 0; Poll < QSPI_WEL_POLLS; ++Poll) {
    Result = QspiReadStatus (Extension, &Status);
    if (EFI_ERROR (Result)) return Result;
    if ((Status & (BIT0 | BIT1)) == BIT1) return EFI_SUCCESS;
    MicroSecondDelay (5000);
  }
  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
QspiWriteDisable (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension
  )
{
  UINT8       Command = 0x04;
  UINT8       Status;
  UINT32      Poll;
  EFI_STATUS  Result;

  Result = QspiTransfer (Extension, &Command, 1, NULL, 0, NULL, 0, 0, QSPI_SINGLE);
  if (EFI_ERROR (Result)) return Result;
  for (Poll = 0; Poll < QSPI_WEL_POLLS; ++Poll) {
    Result = QspiReadStatus (Extension, &Status);
    if (EFI_ERROR (Result)) return Result;
    if ((Status & (BIT0 | BIT1)) == 0) return EFI_SUCCESS;
    MicroSecondDelay (5000);
  }
  return EFI_TIMEOUT;
}

STATIC
UINT32
QspiCapacity (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension
  )
{
  UINT64  Capacity;

  Capacity = (UINT64)Extension->SectorCount * Extension->EraseSize;
  return (Capacity <= MAX_UINT32) ? (UINT32)Capacity : 0;
}

STATIC
BOOLEAN
QspiRangeValid (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension,
  IN UINT32                            Address,
  IN UINTN                             Length
  )
{
  UINT32  Capacity;

  Capacity = QspiCapacity (Extension);
  return (Capacity != 0) && (Address < Capacity) &&
         (Length <= Capacity - Address);
}

EFI_STATUS
EFIAPI
OpenBootQspiInitialize (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension
  )
{
  UINT32      Status;
  UINT8       Command;
  UINT8       Id[3];
  EFI_STATUS  Result;

  if ((Extension == NULL) || (Extension->JedecId != QSPI_JEDEC_M5) ||
      (Extension->PageSize != 256) || (Extension->SectorCount != 2048) ||
      (Extension->EraseSize != SIZE_4KB) || (Extension->BlockEraseSize != SIZE_64KB) ||
      (Extension->ClockReserved != 0) ||
      ((Extension->Flags & ~(OPENBOOT_NVSTORE_WRITE_ENABLE |
                             OPENBOOT_NVSTORE_CLOCK_CONFIGURED)) != 0))
  {
    return EFI_INVALID_PARAMETER;
  }
  mTxDepth = MmioRead32 ((UINTN)(Extension->ControllerCBase + QSPI_C_FIFO_DEPTHS)) & 0xFF;
  if ((mTxDepth < 4) || (mTxDepth > 64)) return EFI_DEVICE_ERROR;
  MmioWrite32 ((UINTN)(Extension->ControllerPBase + QSPI_P_FIFO_CONFIG),
               ((mTxDepth >> 1) << 8) | 1);
  if ((Extension->Flags & OPENBOOT_NVSTORE_CLOCK_CONFIGURED) != 0) {
    UINT64  NclkPeriodNs;
    UINT32  Divider;

    // Fail closed: a configured flag with inconsistent fields means the
    // handoff is untrusted, so refuse to attach at all.
    if (!OpenBootNvStoreClocksValid (Extension->NclkHz,
                                     Extension->SpiClockPeriodNs,
                                     Extension->SpiClockHz))
    {
      return EFI_INVALID_PARAMETER;
    }
    NclkPeriodNs = (1000000000ULL + Extension->NclkHz - 1) / Extension->NclkHz;
    Divider = (UINT32)((Extension->SpiClockPeriodNs + NclkPeriodNs - 1) / NclkPeriodNs) - 1;
    if ((Divider < 1) || (Divider > 255)) return EFI_INVALID_PARAMETER;
    // AppleQSPIMCController::setSPIConfig: C+0x64 = ceil(clock/period) - 1.
    MmioWrite32 ((UINTN)(Extension->ControllerCBase + QSPI_C_CLOCK_DIVIDER), Divider);
  }
  Status = MmioRead32 ((UINTN)(Extension->ControllerCBase + QSPI_C_IRQ_STATUS));
  MmioWrite32 ((UINTN)(Extension->ControllerCBase + QSPI_C_IRQ_STATUS), Status);
  Status = MmioRead32 ((UINTN)(Extension->ControllerPBase + QSPI_P_IRQ_STATUS));
  MmioWrite32 ((UINTN)(Extension->ControllerPBase + QSPI_P_IRQ_STATUS), Status);
  mSequence = 0;
  Command = 0x9F;
  Result = QspiTransfer (Extension, &Command, 1, NULL, 0, Id, 3, 0, QSPI_SINGLE);
  if (EFI_ERROR (Result)) return Result;
  if ((Id[0] != 0xC8) || (Id[1] != 0x83) || (Id[2] != 0x17)) {
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
OpenBootQspiRead (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension,
  IN UINT32                            Address,
  OUT VOID                             *Buffer,
  IN UINTN                             Length
  )
{
  UINT8       Command[4];
  UINT8       *Output;
  UINTN       Chunk;
  EFI_STATUS  Status;

  if ((Extension == NULL) || ((Length != 0) && (Buffer == NULL)) ||
      !QspiRangeValid (Extension, Address, Length))
  {
    return EFI_INVALID_PARAMETER;
  }
  Output = Buffer;
  while (Length != 0) {
    Chunk = MIN (Length, QSPI_READ_CHUNK);
    Command[0] = 0x6B;
    Command[1] = (UINT8)(Address >> 16);
    Command[2] = (UINT8)(Address >> 8);
    Command[3] = (UINT8)Address;
    Status = QspiTransfer (Extension, Command, 4, NULL, 0, Output,
                           (UINT32)Chunk, 8, QSPI_QUAD);
    if (EFI_ERROR (Status)) return Status;
    Output += Chunk;
    Address += (UINT32)Chunk;
    Length -= Chunk;
  }
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
OpenBootQspiWrite (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension,
  IN UINT32                            Address,
  IN CONST VOID                        *Buffer,
  IN UINTN                             Length
  )
{
  CONST UINT8  *Input;
  UINT8        Command[4];
  UINTN        Chunk;
  EFI_STATUS   Status;
  EFI_STATUS   DisableStatus;

  if ((Extension == NULL) || ((Length != 0) && (Buffer == NULL)) ||
      !QspiRangeValid (Extension, Address, Length))
  {
    return EFI_INVALID_PARAMETER;
  }
  if (!OPENBOOT_NVSTORE_WRITE_ALLOWED (Extension->Flags)) {
    return EFI_WRITE_PROTECTED;
  }
  Input = Buffer;
  while (Length != 0) {
    Chunk = MIN (Length, Extension->PageSize - (Address & (Extension->PageSize - 1)));
    Status = QspiWriteEnable (Extension);
    if (EFI_ERROR (Status)) return Status;
    Command[0] = 0x02;
    Command[1] = (UINT8)(Address >> 16);
    Command[2] = (UINT8)(Address >> 8);
    Command[3] = (UINT8)Address;
    Status = QspiTransfer (Extension, Command, 4, Input, (UINT32)Chunk,
                           NULL, 0, 0, QSPI_SINGLE);
    if (EFI_ERROR (Status)) {
      QspiWriteDisable (Extension);
      return Status;
    }
    Status = QspiWaitReady (Extension, QSPI_PROGRAM_POLLS, 800);
    DisableStatus = QspiWriteDisable (Extension);
    if (EFI_ERROR (Status)) return Status;
    if (EFI_ERROR (DisableStatus)) return DisableStatus;
    Input += Chunk;
    Address += (UINT32)Chunk;
    Length -= Chunk;
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
QspiEraseUnit (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension,
  IN UINT32                            Address,
  IN BOOLEAN                           BlockErase
  )
{
  UINT8       Command[4];
  UINT32      Unit;
  UINT32      PollCount;
  EFI_STATUS  Status;
  EFI_STATUS  DisableStatus;

  if (Extension == NULL) return EFI_INVALID_PARAMETER;
  Unit = BlockErase ? Extension->BlockEraseSize : Extension->EraseSize;
  PollCount = BlockErase ? QSPI_BLOCK_POLLS : QSPI_SECTOR_POLLS;
  if ((Extension == NULL) || !QspiRangeValid (Extension, Address, Unit) ||
      ((Address & (Unit - 1)) != 0) ||
      ((Unit != SIZE_4KB) && (Unit != SIZE_64KB)))
  {
    return EFI_INVALID_PARAMETER;
  }
  if (!OPENBOOT_NVSTORE_WRITE_ALLOWED (Extension->Flags)) {
    return EFI_WRITE_PROTECTED;
  }
  Status = QspiWriteEnable (Extension);
  if (EFI_ERROR (Status)) return Status;
  Command[0] = BlockErase ? 0xD8 : 0x20;
  Command[1] = (UINT8)(Address >> 16);
  Command[2] = (UINT8)(Address >> 8);
  Command[3] = (UINT8)Address;
  Status = QspiTransfer (Extension, Command, 4, NULL, 0, NULL, 0, 0, QSPI_SINGLE);
  if (EFI_ERROR (Status)) {
    QspiWriteDisable (Extension);
    return Status;
  }
  Status = QspiWaitReady (Extension, PollCount, 60000);
  DisableStatus = QspiWriteDisable (Extension);
  if (EFI_ERROR (Status)) return Status;
  return DisableStatus;
}

EFI_STATUS
EFIAPI
OpenBootQspiErase (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension,
  IN UINT32                            Address
  )
{
  return QspiEraseUnit (Extension, Address, FALSE);
}

EFI_STATUS
EFIAPI
OpenBootQspiEraseBlock (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension,
  IN UINT32                            Address
  )
{
  return QspiEraseUnit (Extension, Address, TRUE);
}
