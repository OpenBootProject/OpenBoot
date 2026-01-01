/** @file
  Apple ANS (ANS3CGv2) ASC cold-start state machine.

  Brings the ANS coprocessor from a halted ASC to the boot-ready
  DEVICE_ACTIVE magic 0xDE71CE55 that OpenBootNvmeDxe requires. The sequence
  and every register/message encoding follow the observed behaviour
  (subsystems/storage-NVMe-ANS, IONVMeFamily, AppleA7IOP-ASCWrap-v6, RTBuddy);
  see uefi/notes/ans-cold-start.md for citations and open questions.

  The state machine is fail-closed: any missing mandatory input (firmware
  image, reset-vector offset or NVMe endpoint) returns EFI_UNSUPPORTED, an
  inconsistent preflight state returns EFI_DEVICE_ERROR, and every bounded
  wait (mailbox drain, DEVICE_ACTIVE poll) returns EFI_TIMEOUT on expiry.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/
#ifndef OPENBOOT_ANS_START_LIB_H_
#define OPENBOOT_ANS_START_LIB_H_

#include <OpenBootHandoff.h>

// Register windows OpenBootNvmeDxe and this library touch from the NVME record's
// NvmeBase and AscBase. The ADT reg sizes can be smaller (m2a-t7h: NvmeBase + 0x24908
// faulted), so SEC maps at least these; the users STATIC_ASSERT their offsets fit.
#define OPENBOOT_NVME_WINDOW_SIZE  0x2A000U
#define OPENBOOT_ASC_WINDOW_SIZE   0x9000U

typedef struct {
  UINT32 (EFIAPI *Read32)(UINT64 Address, VOID *Context);
  VOID   (EFIAPI *Write32)(UINT64 Address, UINT32 Value, VOID *Context);
  VOID   (EFIAPI *DelayMicroseconds)(UINTN MicroSeconds, VOID *Context);
  EFI_STATUS (EFIAPI *SartMap)(UINT64 Address, UINT64 Length, VOID *Context);
  VOID *Context;
} OPENBOOT_ANS_START_IO;

typedef struct {
  UINT64  AscBase;       // ASC core + mailbox block (arm-io/ans ADT reg[0])
  UINT64  RvbarBase;     // ASC reset-vector block (arm-io/ans ADT reg[1])
  UINT64  NvmeBase;      // NVMe register file base (arm-io/ans ADT reg[3])
  UINT32  RvbarOffset;   // offset of the 64-bit RVBAR register in RvbarBase; 0 = unknown
  UINT64  FirmwareBase;  // ASC image physical base; 0 = no image
  UINT64  FirmwareSize;  // ASC image size in bytes
  UINT64  FirmwareEntry; // ASC image entry point
  UINT32  NvmeEndpoint;  // RTKit endpoint index of the NVMe management endpoint
  UINT32  HelloVersion;  // RTKit management version to ack (12 on M5)
  UINT32  MailboxPolls;  // bound of mailbox wait iterations
  UINT32  MailboxPollMicroSeconds;
  UINT32  DeviceActivePolls; // bound of the 0x1300 poll (macOS uses 100000)
  UINT32  DeviceActivePollMicroSeconds;
} OPENBOOT_ANS_START_CONFIG;

EFI_STATUS
EFIAPI
OpenBootAnsColdStart (
  IN CONST OPENBOOT_ANS_START_CONFIG  *Config,
  IN CONST OPENBOOT_ANS_START_IO      *Io
  );

BOOLEAN
EFIAPI
OpenBootAnsDeviceActive (
  IN UINT64                        NvmeBase,
  IN CONST OPENBOOT_ANS_START_IO  *Io
  );

#endif
