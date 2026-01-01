/** @file
  Runtime RTC backed by a stage-1 wall-clock epoch and the ARM generic counter.

  The SMC CLKT key is only a time-of-day value and is not used as a date source.
  The epoch itself is validated with OpenBootPMURtcLib: it is accepted only with
  OPENBOOT_RTC_EPOCH_VALID and must sit inside the PMU-plausible band, so an
  unprovenanced or wrong calendar zero can never surface as a date.

  Without such an epoch (stage 1 has no SPMI transport yet, rtc-epoch.md) the
  clock runs from a fixed placeholder, 2020-01-01T00:00:00Z plus uptime, so the
  RTC architectural protocol still exists. That placeholder is logged as a
  fallback once.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Guid/EventGroup.h>
#include <Library/ArmGenericTimerCounterLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/OpenBootPMURtcLib.h>
#include <Library/RealTimeClockLib.h>
#include <Library/TimeBaseLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeLib.h>

// The placeholder epoch for a clock without a PMU epoch: the low end of the
// plausible band, so it reads as obviously unset.
#define OPENBOOT_RTC_FALLBACK_EPOCH  OPENBOOT_PMU_RTC_EPOCH_MIN

STATIC OPENBOOT_RTC_EXTENSION  *mRtc;
STATIC EFI_EVENT               mRtcVirtualAddressChangeEvent;

// The generic counter in units of Frequency. Stage 1 scales CNTPCT to the ADT
// timebase (24 MHz) for CounterValue, while CNTFRQ is 1 GHz on the M5
// (timer-gtdt.md section 5), so both sides are compared in the record's units.
STATIC
UINT64
RtcCounterNow (
  IN UINT64  Frequency
  )
{
  UINT64  Ticks;
  UINT64  Native;

  Ticks  = ArmGenericTimerGetSystemCount ();
  Native = ArmGenericTimerGetTimerFreq ();
  if ((Native == 0) || (Native == Frequency)) {
    return Ticks;
  }
  return (Ticks / Native) * Frequency + ((Ticks % Native) * Frequency) / Native;
}

STATIC
VOID
EFIAPI
RtcVirtualAddressChange (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EfiConvertPointer (0, (VOID **)&mRtc);
}

EFI_STATUS
EFIAPI
LibGetTime (
  OUT EFI_TIME               *Time,
  OUT EFI_TIME_CAPABILITIES  *Capabilities OPTIONAL
  )
{
  UINT64  Counter;
  UINT64  Delta;
  UINT64  Seconds;

  if (Time == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if (mRtc == NULL) {
    return EFI_UNSUPPORTED;
  }

  Counter = RtcCounterNow (mRtc->CounterFrequency);
  if (Counter < mRtc->CounterValue) {
    return EFI_DEVICE_ERROR;
  }
  Delta = (Counter - mRtc->CounterValue) / mRtc->CounterFrequency;
  if ((mRtc->EpochSeconds > MAX_UINT64 - Delta) ||
      (mRtc->EpochSeconds + Delta > MAX_UINTN))
  {
    return EFI_DEVICE_ERROR;
  }
  Seconds = mRtc->EpochSeconds + Delta;
  if (!PmuRtcEpochSecondsPlausible (Seconds)) {
    return EFI_DEVICE_ERROR;
  }

  //
  // The generic wrapper presets Time->TimeZone/Daylight from its RAM settings,
  // and a SetTime that this lib then rejects has already left its zone there
  // (RealTimeClock.c updates them before LibSetTime returns). Nothing can set a
  // zone here, so any preset is such a leftover: the PMU clock is UTC, the
  // platform does not know the zone, and the answer is UTC with
  // EFI_UNSPECIFIED_TIMEZONE and no daylight, whatever was preset.
  //
  Time->TimeZone = EFI_UNSPECIFIED_TIMEZONE;
  Time->Daylight = 0;
  if (Seconds > MAX_UINTN) {
    return EFI_DEVICE_ERROR;
  }

  EpochToEfiTime ((UINTN)Seconds, Time);
  if (Capabilities != NULL) {
    Capabilities->Resolution = 1;
    Capabilities->Accuracy = 50000000;
    Capabilities->SetsToZero = FALSE;
  }
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
LibSetTime (
  IN EFI_TIME  *Time
  )
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
LibGetWakeupTime (
  OUT BOOLEAN  *Enabled,
  OUT BOOLEAN  *Pending,
  OUT EFI_TIME *Time
  )
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
LibSetWakeupTime (
  IN BOOLEAN   Enabled,
  IN EFI_TIME  *Time
  )
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
LibRtcInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  CONST OPENBOOT_RTC_EXTENSION  *Record;

  Record = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_RTC);
  mRtc   = AllocateRuntimeZeroPool (sizeof (*mRtc));
  if (mRtc == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  if ((Record != NULL) && (Record->Reserved0 == 0) && (Record->CounterFrequency != 0)) {
    CopyMem (mRtc, Record, sizeof (*mRtc));
  } else {
    // No usable record: count from now in the native counter.
    mRtc->CounterFrequency = ArmGenericTimerGetTimerFreq ();
    mRtc->CounterValue     = ArmGenericTimerGetSystemCount ();
  }
  if (((mRtc->Flags & OPENBOOT_RTC_EPOCH_VALID) == 0) ||
      !PmuRtcEpochSecondsPlausible (mRtc->EpochSeconds))
  {
    mRtc->EpochSeconds = OPENBOOT_RTC_FALLBACK_EPOCH;
    mRtc->Flags       &= ~(UINT64)OPENBOOT_RTC_EPOCH_VALID;
    DEBUG ((DEBUG_WARN, "OpenBoot RTC: no PMU epoch from stage 1, fallback time 2020-01-01 + uptime\n"));
  }
  if ((mRtc->CounterFrequency == 0) || (RtcCounterNow (mRtc->CounterFrequency) < mRtc->CounterValue)) {
    mRtc = NULL;
    return EFI_DEVICE_ERROR;
  }

  return gBS->CreateEventEx (
                EVT_NOTIFY_SIGNAL,
                TPL_NOTIFY,
                RtcVirtualAddressChange,
                NULL,
                &gEfiEventVirtualAddressChangeGuid,
                &mRtcVirtualAddressChangeEvent
                );
}
