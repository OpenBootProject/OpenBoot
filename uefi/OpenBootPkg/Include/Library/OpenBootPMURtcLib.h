/** @file
  Dialog SPMI PMU RTC epoch math for the Apple M5 (T6050) platform.

  Platform facts, established by analysis of the stock RTC driver's behaviour:
  - UTC seconds = (upcount + clock offset) >> 15 at 32768 Hz. [PROVEN]
  - The upcount is a 47-bit count at 32768 Hz, read as 6 bytes at the ADT
    info-rtc address (0x2002 on arm-io/nub-spmi0/spmi-abbeyL1). [PROVEN]
  - The clock offset is 6 bytes at the ADT info-clock_offset address (0x2100,
    count must be 6) and is signed. [PROVEN]
  - The calendar zero point of the offset is not established. This
    library never invents one: the caller supplies CalendarZero together with
    its provenance and the flag is emitted only on a fully valid result.
    (Design design-rtc.md: the EL2 reader asserts the Unix epoch, 0, from the
    measured sample; the plausibility band is the only check here.)

  No MMIO is performed here; the library is host-testable.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#ifndef OPENBOOT_PMU_RTC_LIB_H_
#define OPENBOOT_PMU_RTC_LIB_H_

#ifdef OPENBOOT_HANDOFF_STANDALONE
//
// Stage-1 producer TU (openboot/src/edk2_handoff.c) compiles without EDK II
// Base.h; OpenBootHandoff.h has already provided UINT64/UINTN/EFIAPI/IN/OUT.
// Status values only need to compare equal/unequal to EFI_SUCCESS here.
//
#include <stdbool.h>
typedef int64_t  INT64;
typedef bool     BOOLEAN;
typedef UINTN    EFI_STATUS;
#ifndef TRUE
#define TRUE   true
#define FALSE  false
#endif
#define EFI_SUCCESS            0
#define EFI_INVALID_PARAMETER  2
#define EFI_DEVICE_ERROR       7
#else
#include <Base.h>
#include <Uefi/UefiBaseType.h>
#endif

#define OPENBOOT_PMU_RTC_TICK_SHIFT    15
#define OPENBOOT_PMU_RTC_TICK_HZ       (1ULL << OPENBOOT_PMU_RTC_TICK_SHIFT)

//
// 47-bit upcount (stock driver behaviour).
//
#define OPENBOOT_PMU_RTC_UPCOUNT_MAX   0x7FFFFFFFFFFFULL  // 2^47 - 1 (this was 2^39 - 1, below the measured sample)

//
// 6-byte signed clock offset.
//
#define OPENBOOT_PMU_RTC_OFFSET_MAX    0xFFFFFFFFFFFFLL

//
// Plausible wall-clock band used as a sanity gate: 2020-01-01 .. 2200-01-01
// UTC. Anything outside means the inputs or the calendar zero are wrong.
//
#define OPENBOOT_PMU_RTC_EPOCH_MIN     1577836800ULL
#define OPENBOOT_PMU_RTC_EPOCH_MAX     7258118400ULL

typedef struct {
  UINT64  UpcountTicks;  // 47-bit, 32768 Hz
  INT64   OffsetTicks;   // signed, 6-byte magnitude
  INT64   CalendarZero;  // UTC seconds at tick zero; >= 0 (0 = the Unix epoch), caller-asserted
} OPENBOOT_PMU_RTC_EPOCH_INPUT;

//
// The upcount register has been MEASURED at ~65.5 kHz on this machine, twice the
// 32768 Hz of the kext formula (rtc-epoch.md section 9), while the offset is in
// 32768-per-second units. A reader therefore measures the upcount rate against
// the generic counter and shifts the upcount right by the returned amount (0 for
// a 32768 Hz upcount, 1 for 65536 Hz) before PmuRtcComputeEpochSeconds.
//
#define OPENBOOT_PMU_RTC_MAX_RATE_SHIFT  1

/**
  Classify the upcount rate from two samples.

  @param[in]  TickDelta         Upcount ticks between the two samples.
  @param[in]  CounterDelta      Generic-counter ticks between them.
  @param[in]  CounterFrequency  Generic-counter frequency in Hz.
  @param[out] Shift             0 for a rate within 12.5% of 32768 Hz, 1 for
                                a rate within 12.5% of 65536 Hz.

  @retval EFI_SUCCESS            Shift is set.
  @retval EFI_INVALID_PARAMETER  A zero delta or frequency, or NULL Shift.
  @retval EFI_DEVICE_ERROR       The rate is in neither class: the reading is
                                 not trusted.
**/
EFI_STATUS
EFIAPI
PmuRtcClassifyRate (
  IN  UINT64  TickDelta,
  IN  UINT64  CounterDelta,
  IN  UINT64  CounterFrequency,
  OUT UINT32  *Shift
  );

/**
  Sign-extend a 6-byte (48-bit) little-endian value already loaded into the
  low bits of Raw (the PMU clock offset).
**/
INT64
EFIAPI
PmuRtcSignExtend48 (
  IN UINT64  Raw
  );

BOOLEAN
EFIAPI
PmuRtcUpcountTicksValid (
  IN UINT64  UpcountTicks
  );

BOOLEAN
EFIAPI
PmuRtcOffsetTicksValid (
  IN INT64  OffsetTicks
  );

BOOLEAN
EFIAPI
PmuRtcCalendarZeroValid (
  IN INT64  CalendarZero
  );

BOOLEAN
EFIAPI
PmuRtcEpochSecondsPlausible (
  IN UINT64  EpochSeconds
  );

/**
  Compute UTC epoch seconds from a PMU RTC reading and a calendar zero.

  @param[in]  Input         PMU upcount/offset reading plus caller-provenanced
                            calendar zero.
  @param[out] EpochSeconds  UTC seconds on success.

  @retval EFI_SUCCESS            Epoch computed and inside the plausible band.
  @retval EFI_INVALID_PARAMETER  An input failed validation.
  @retval EFI_DEVICE_ERROR       The reading is inconsistent (negative tick
                                 sum) or lands outside the plausible band.
**/
EFI_STATUS
EFIAPI
PmuRtcComputeEpochSeconds (
  IN  CONST OPENBOOT_PMU_RTC_EPOCH_INPUT  *Input,
  OUT UINT64                              *EpochSeconds
  );

#endif
