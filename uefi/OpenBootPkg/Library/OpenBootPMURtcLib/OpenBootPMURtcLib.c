/** @file
  Dialog SPMI PMU RTC epoch math for the Apple M5 (T6050) platform.

  UTC seconds = (upcount + clock offset) >> 15 at 32768 Hz (matches the
  stock RTC driver's behaviour). The calendar zero point is not established
  and must be supplied by the caller with provenance; this module never
  invents one.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <Library/OpenBootPMURtcLib.h>



BOOLEAN
EFIAPI
PmuRtcUpcountTicksValid (
  IN UINT64  UpcountTicks
  )
{
  return UpcountTicks <= OPENBOOT_PMU_RTC_UPCOUNT_MAX;
}

BOOLEAN
EFIAPI
PmuRtcOffsetTicksValid (
  IN INT64  OffsetTicks
  )
{
  return (OffsetTicks >= -OPENBOOT_PMU_RTC_OFFSET_MAX) &&
         (OffsetTicks <= OPENBOOT_PMU_RTC_OFFSET_MAX);
}

BOOLEAN
EFIAPI
PmuRtcCalendarZeroValid (
  IN INT64  CalendarZero
  )
{
  // 0 is the Unix epoch, a valid caller-asserted base; negative never is.
  return CalendarZero >= 0;
}

BOOLEAN
EFIAPI
PmuRtcEpochSecondsPlausible (
  IN UINT64  EpochSeconds
  )
{
  return (EpochSeconds >= OPENBOOT_PMU_RTC_EPOCH_MIN) &&
         (EpochSeconds <= OPENBOOT_PMU_RTC_EPOCH_MAX);
}

EFI_STATUS
EFIAPI
PmuRtcComputeEpochSeconds (
  IN  CONST OPENBOOT_PMU_RTC_EPOCH_INPUT  *Input,
  OUT UINT64                              *EpochSeconds
  )
{
  INT64   TickSum;
  UINT64  SecondsSinceZero;

  if ((Input == NULL) || (EpochSeconds == NULL) ||
      !PmuRtcUpcountTicksValid (Input->UpcountTicks) ||
      !PmuRtcOffsetTicksValid (Input->OffsetTicks) ||
      !PmuRtcCalendarZeroValid (Input->CalendarZero))
  {
    return EFI_INVALID_PARAMETER;
  }

  //
  // Validated ranges (upcount < 2^47, |offset| < 2^48) cannot overflow INT64.
  // A negative tick sum means the reading or the offset is inconsistent.
  //
  if ((Input->OffsetTicks < 0) &&
      (Input->UpcountTicks < (UINT64)(-Input->OffsetTicks)))
  {
    return EFI_DEVICE_ERROR;
  }

  TickSum = (INT64)Input->UpcountTicks + Input->OffsetTicks;
  if (TickSum < 0) {
    return EFI_DEVICE_ERROR;
  }

  SecondsSinceZero = (UINT64)TickSum >> OPENBOOT_PMU_RTC_TICK_SHIFT;
  if ((UINT64)Input->CalendarZero > ~0ULL - SecondsSinceZero) {
    return EFI_DEVICE_ERROR;
  }

  *EpochSeconds = (UINT64)Input->CalendarZero + SecondsSinceZero;
  if (!PmuRtcEpochSecondsPlausible (*EpochSeconds)) {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
PmuRtcClassifyRate (
  IN  UINT64  TickDelta,
  IN  UINT64  CounterDelta,
  IN  UINT64  CounterFrequency,
  OUT UINT32  *Shift
  )
{
  UINT64  Hz;
  UINT64  Class;
  UINT64  Expect;

  if ((Shift == NULL) || (TickDelta == 0) || (CounterDelta == 0) || (CounterFrequency == 0) ||
      (TickDelta > OPENBOOT_PMU_RTC_UPCOUNT_MAX) ||
      (CounterDelta > (~0ULL >> 18)) ||
      (TickDelta > ~0ULL / CounterFrequency))
  {
    return EFI_INVALID_PARAMETER;
  }

  //
  // Compare TickDelta * CounterFrequency with Class * CounterDelta, no division.
  // CounterDelta < 2^46 keeps Class * CounterDelta below 2^64.
  //
  Hz = TickDelta * CounterFrequency;
  for (*Shift = 0; *Shift <= OPENBOOT_PMU_RTC_MAX_RATE_SHIFT; (*Shift)++) {
    Class  = OPENBOOT_PMU_RTC_TICK_HZ << *Shift;
    Expect = Class * CounterDelta;
    if ((Hz >= Expect - Expect / 8) && (Hz <= Expect + Expect / 8)) {
      return EFI_SUCCESS;
    }
  }
  *Shift = 0;
  return EFI_DEVICE_ERROR;
}

INT64
EFIAPI
PmuRtcSignExtend48 (
  IN UINT64  Raw
  )
{
  Raw &= 0xFFFFFFFFFFFFULL;
  if ((Raw & (1ULL << 47)) != 0) {
    return -(INT64)((~Raw + 1) & 0xFFFFFFFFFFFFULL);
  }
  return (INT64)Raw;
}
