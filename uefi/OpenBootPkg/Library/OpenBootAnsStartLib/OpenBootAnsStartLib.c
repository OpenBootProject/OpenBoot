/** @file
  Apple ANS (ANS3CGv2) ASC cold-start state machine.

  Sequence (uefi/notes/ans-cold-start.md, documented):
    0. Validate inputs. Fail closed: no firmware image, no reset-vector
       offset or no NVMe endpoint -> EFI_UNSUPPORTED. If 0x1300 already
       reads 0xDE71CE55 -> EFI_ALREADY_STARTED with no device writes.
    1. Preflight: CPU_CONTROL RUN set without the magic is an inconsistent
       state -> EFI_DEVICE_ERROR.
    2. SART-map the firmware image (injected backend; SART is the only IOMMU
       on the Mac17,8 ANS path).
    3. Enable the outbox, write RVBAR = entry | 1, then CPU_CONTROL RUN;
       RUN is the last device write (ASCWrap-v6 pass 6).
    4. RTKit management handshake on the 16-byte mailbox: the host sends
       AP_PWR_STATE ON, the IOP posts HELLO, the host replies HELLO_ACK
       (version 12), the IOP posts EP_ROLLCALL group(s), the host replies
       with DONE/MORE, then the host sends START_EP (enable) for the NVMe
       endpoint. Each send is followed by the NMI doorbell kick. Unexpected
       messages are a protocol error; every wait is bounded.
    5. Poll DEVICE_ACTIVE (0x1300) for 0xDE71CE55 (macOS bound: 100000
       polls), then write AUTO_QUEUE_CFG 0x13c8 = 1, the only post-boot
       ANS register write on the Mac17,8 branch.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Library/OpenBootAnsStartLib.h>

#define ANS_ASC_CPU_CONTROL      0x44
#define ANS_ASC_CPU_RUN          (1U << 4)
#define ANS_ASC_INBOX_CTRL       0x8110
#define ANS_ASC_INBOX_EMPTY      (1U << 17)
#define ANS_ASC_OUTBOX_CTRL      0x8114
#define ANS_ASC_OUTBOX_ENABLE    (1U << 0)
#define ANS_ASC_OUTBOX_PENDING   0x00F00000U
#define ANS_ASC_INBOX_DATA0      0x8800
#define ANS_ASC_INBOX_DATA1      0x8808
#define ANS_ASC_OUTBOX_DATA0     0x8830
#define ANS_ASC_OUTBOX_DATA1     0x8838
#define ANS_ASC_NMI_TIMER_LO     0x1004
#define ANS_ASC_NMI_TIMER_HI     0x1014
#define ANS_NVME_DEVICE_ACTIVE   0x1300
#define ANS_NVME_BOOT_MAGIC      0xDE71CE55U
#define ANS_NVME_AUTO_QUEUE_CFG  0x13C8

STATIC_ASSERT (ANS_ASC_OUTBOX_DATA1 + 4 <= OPENBOOT_ASC_WINDOW_SIZE, "ASC register outside the mapped window");
STATIC_ASSERT (ANS_ASC_INBOX_DATA1 + 8 <= OPENBOOT_ASC_WINDOW_SIZE, "ASC register outside the mapped window");
STATIC_ASSERT (ANS_NVME_AUTO_QUEUE_CFG + 4 <= OPENBOOT_NVME_WINDOW_SIZE, "NVMe register outside the mapped window");

#define RTKIT_TYPE_HELLO         0x1U
#define RTKIT_TYPE_HELLO_ACK     0x2U
#define RTKIT_TYPE_START_EP      0x5U
#define RTKIT_TYPE_POWER_ACK     0x7U
#define RTKIT_TYPE_EP_ROLLCALL   0x8U
#define RTKIT_TYPE_AP_PWR_STATE  0xBU
#define RTKIT_TYPE(t)            ((UINT64)(t) << 52)
#define RTKIT_ROLLCALL_DONE      (1ULL << 51)
#define RTKIT_ROLLCALL_MORE      (1ULL << 0)
#define RTKIT_START_EP_ENABLE    0x2U
#define RTKIT_AP_PWR_STATE_ON    0x20U
#define RTKIT_MSG_TYPE(msg)      (((msg) >> 52) & 0xF)

BOOLEAN
EFIAPI
OpenBootAnsDeviceActive (
  IN UINT64                        NvmeBase,
  IN CONST OPENBOOT_ANS_START_IO  *Io
  )
{
  if ((NvmeBase == 0) || (Io == NULL) || (Io->Read32 == NULL)) {
    return FALSE;
  }
  return Io->Read32 (NvmeBase + ANS_NVME_DEVICE_ACTIVE, Io->Context) == ANS_NVME_BOOT_MAGIC;
}

STATIC
EFI_STATUS
AnsMailboxSend (
  IN CONST OPENBOOT_ANS_START_CONFIG  *Config,
  IN CONST OPENBOOT_ANS_START_IO      *Io,
  IN UINT32                           Endpoint,
  IN UINT64                           Msg0
  )
{
  UINT32  Poll;

  for (Poll = 0; Poll < Config->MailboxPolls; ++Poll) {
    if ((Io->Read32 (Config->AscBase + ANS_ASC_INBOX_CTRL, Io->Context) & ANS_ASC_INBOX_EMPTY) != 0) {
      Io->Write32 (Config->AscBase + ANS_ASC_INBOX_DATA0, (UINT32)Msg0, Io->Context);
      Io->Write32 (Config->AscBase + ANS_ASC_INBOX_DATA0 + 4, (UINT32)(Msg0 >> 32), Io->Context);
      Io->Write32 (Config->AscBase + ANS_ASC_INBOX_DATA1, Endpoint, Io->Context);
      Io->Write32 (Config->AscBase + ANS_ASC_INBOX_DATA1 + 4, 0, Io->Context);
      // ringDoorbell(1) is the NMI kick: 0x1004 = 0x10 then 0x1014 = 1.
      Io->Write32 (Config->AscBase + ANS_ASC_NMI_TIMER_LO, 0x10, Io->Context);
      Io->Write32 (Config->AscBase + ANS_ASC_NMI_TIMER_HI, 1, Io->Context);
      return EFI_SUCCESS;
    }
    if (Io->DelayMicroseconds != NULL) {
      Io->DelayMicroseconds (Config->MailboxPollMicroSeconds, Io->Context);
    }
  }
  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
AnsMailboxRecv (
  IN CONST OPENBOOT_ANS_START_CONFIG  *Config,
  IN CONST OPENBOOT_ANS_START_IO      *Io,
  OUT UINT64                          *Msg0
  )
{
  UINT32  Poll;
  UINT64  High;

  for (Poll = 0; Poll < Config->MailboxPolls; ++Poll) {
    if ((Io->Read32 (Config->AscBase + ANS_ASC_OUTBOX_CTRL, Io->Context) & ANS_ASC_OUTBOX_PENDING) != 0) {
      // macOS read order: 0x8838 (word1) before 0x8830 (word0).
      High = Io->Read32 (Config->AscBase + ANS_ASC_OUTBOX_DATA1, Io->Context);
      *Msg0 = Io->Read32 (Config->AscBase + ANS_ASC_OUTBOX_DATA0, Io->Context) | (High << 32);
      return EFI_SUCCESS;
    }
    if (Io->DelayMicroseconds != NULL) {
      Io->DelayMicroseconds (Config->MailboxPollMicroSeconds, Io->Context);
    }
  }
  return EFI_TIMEOUT;
}

// Wait for the management HELLO; only POWER_ACK is tolerated while waiting.
STATIC
EFI_STATUS
AnsWaitHello (
  IN CONST OPENBOOT_ANS_START_CONFIG  *Config,
  IN CONST OPENBOOT_ANS_START_IO      *Io
  )
{
  UINT64      Msg0;
  EFI_STATUS  Status;
  UINT32      Type;

  for ( ; ; ) {
    Status = AnsMailboxRecv (Config, Io, &Msg0);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    Type = RTKIT_MSG_TYPE (Msg0);
    if (Type == RTKIT_TYPE_HELLO) {
      return AnsMailboxSend (
               Config,
               Io,
               0,
               RTKIT_TYPE (RTKIT_TYPE_HELLO_ACK) | (UINT64)Config->HelloVersion
               );
    }
    if (Type != RTKIT_TYPE_POWER_ACK) {
      return EFI_DEVICE_ERROR;
    }
  }
}

STATIC
EFI_STATUS
AnsExchangeRollCall (
  IN CONST OPENBOOT_ANS_START_CONFIG  *Config,
  IN CONST OPENBOOT_ANS_START_IO      *Io
  )
{
  UINT64      Msg0;
  EFI_STATUS  Status;
  UINT32      Type;
  BOOLEAN     Done;

  Done = FALSE;
  while (!Done) {
    Status = AnsMailboxRecv (Config, Io, &Msg0);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    Type = RTKIT_MSG_TYPE (Msg0);
    if (Type == RTKIT_TYPE_EP_ROLLCALL) {
      Done = (Msg0 & RTKIT_ROLLCALL_DONE) != 0;
      Status = AnsMailboxSend (
                 Config,
                 Io,
                 0,
                 RTKIT_TYPE (RTKIT_TYPE_EP_ROLLCALL) | (Done ? RTKIT_ROLLCALL_DONE : RTKIT_ROLLCALL_MORE)
                 );
      if (EFI_ERROR (Status)) {
        return Status;
      }
    } else if ((Type != RTKIT_TYPE_POWER_ACK) && (Type != RTKIT_TYPE_HELLO)) {
      return EFI_DEVICE_ERROR;
    }
  }
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
OpenBootAnsColdStart (
  IN CONST OPENBOOT_ANS_START_CONFIG  *Config,
  IN CONST OPENBOOT_ANS_START_IO      *Io
  )
{
  UINT32      CpuControl;
  UINT64      RvbarValue;
  UINT32      Poll;
  EFI_STATUS  Status;

  if ((Config == NULL) || (Io == NULL) ||
      (Io->Read32 == NULL) || (Io->Write32 == NULL) ||
      (Config->AscBase == 0) || (Config->RvbarBase == 0) || (Config->NvmeBase == 0))
  {
    return EFI_INVALID_PARAMETER;
  }
  if (OpenBootAnsDeviceActive (Config->NvmeBase, Io)) {
    return EFI_ALREADY_STARTED;
  }
  if ((Config->FirmwareBase == 0) || (Config->FirmwareSize == 0) ||
      (Config->FirmwareEntry == 0) || (Config->RvbarOffset == 0) ||
      (Config->NvmeEndpoint == OPENBOOT_ANS_ENDPOINT_UNKNOWN) ||
      (Io->SartMap == NULL))
  {
    return EFI_UNSUPPORTED;
  }

  CpuControl = Io->Read32 (Config->AscBase + ANS_ASC_CPU_CONTROL, Io->Context);
  if ((CpuControl & ANS_ASC_CPU_RUN) != 0) {
    return EFI_DEVICE_ERROR;
  }

  Status = Io->SartMap (Config->FirmwareBase, Config->FirmwareSize, Io->Context);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Io->Write32 (
       Config->AscBase + ANS_ASC_OUTBOX_CTRL,
       Io->Read32 (Config->AscBase + ANS_ASC_OUTBOX_CTRL, Io->Context) | ANS_ASC_OUTBOX_ENABLE,
       Io->Context
       );
  RvbarValue = Config->FirmwareEntry | 1;
  Io->Write32 (Config->RvbarBase + Config->RvbarOffset, (UINT32)RvbarValue, Io->Context);
  Io->Write32 (Config->RvbarBase + Config->RvbarOffset + 4, (UINT32)(RvbarValue >> 32), Io->Context);
  // RUN is the last device write of the start sequence.
  Io->Write32 (Config->AscBase + ANS_ASC_CPU_CONTROL, CpuControl | ANS_ASC_CPU_RUN, Io->Context);

  Status = AnsMailboxSend (
             Config,
             Io,
             0,
             RTKIT_TYPE (RTKIT_TYPE_AP_PWR_STATE) | RTKIT_AP_PWR_STATE_ON
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = AnsWaitHello (Config, Io);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = AnsExchangeRollCall (Config, Io);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = AnsMailboxSend (
             Config,
             Io,
             0,
             RTKIT_TYPE (RTKIT_TYPE_START_EP) |
             ((UINT64)Config->NvmeEndpoint << 32) | RTKIT_START_EP_ENABLE
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Poll = 0; Poll < Config->DeviceActivePolls; ++Poll) {
    if (OpenBootAnsDeviceActive (Config->NvmeBase, Io)) {
      Io->Write32 (Config->NvmeBase + ANS_NVME_AUTO_QUEUE_CFG, 1, Io->Context);
      return EFI_SUCCESS;
    }
    if (Io->DelayMicroseconds != NULL) {
      Io->DelayMicroseconds (Config->DeviceActivePollMicroSeconds, Io->Context);
    }
  }
  return EFI_TIMEOUT;
}
