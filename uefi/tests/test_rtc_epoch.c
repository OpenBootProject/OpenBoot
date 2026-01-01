// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * Host tests for the Dialog SPMI PMU RTC epoch math (OpenBootPMURtcLib).
 *
 * The formula under test is documented for T6050 (SPMI PMU / SMC
 * pass 5): UTC seconds = (upcount + clock offset) >> 15 at 32768 Hz, with a
 * 47-bit upcount and a signed 6-byte offset. The calendar zero point is
 * UNRESOLVED in the observation, so a zero/missing calendar zero must fail closed.
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <PiDxe.h>
#include <Library/OpenBootPMURtcLib.h>

/* 2026-01-01T00:00:00Z, the epoch used across the RTC test-suite. */
#define TEST_ZERO_2026  1767225600ULL
/* 2020-01-01T00:00:00Z, lower edge of the plausible band. */
#define ZERO_MIN        OPENBOOT_PMU_RTC_EPOCH_MIN
/* 2200-01-01T00:00:00Z, upper edge of the plausible band. */
#define ZERO_MAX        OPENBOOT_PMU_RTC_EPOCH_MAX

static EFI_STATUS
compute_epoch (UINT64  Upcount,
               INT64   Offset,
               INT64   Zero,
               UINT64  *Epoch)
{
  OPENBOOT_PMU_RTC_EPOCH_INPUT  Input;

  Input.UpcountTicks = Upcount;
  Input.OffsetTicks  = Offset;
  Input.CalendarZero = Zero;
  return PmuRtcComputeEpochSeconds (&Input, Epoch);
}

static void
test_kb_formula (void)
{
  UINT64  Epoch;

  /* observation: one 32768 Hz tick period = 1 s after >> 15. */
  assert (compute_epoch (32768, 0, TEST_ZERO_2026, &Epoch) == EFI_SUCCESS);
  assert (Epoch == TEST_ZERO_2026 + 1);

  /* observation: the offset shifts the base like the upcount does. */
  assert (compute_epoch (0, 32768, TEST_ZERO_2026, &Epoch) == EFI_SUCCESS);
  assert (Epoch == TEST_ZERO_2026 + 1);

  /* observation set path shape: target seconds land in (param << 15) + upcount. */
  assert (compute_epoch (100 * 32768, 5 * 32768, TEST_ZERO_2026, &Epoch) == EFI_SUCCESS);
  assert (Epoch == TEST_ZERO_2026 + 105);

  /* Sub-second tick fractions are truncated by the shift. */
  assert (compute_epoch (32767, 0, TEST_ZERO_2026, &Epoch) == EFI_SUCCESS);
  assert (Epoch == TEST_ZERO_2026);
}

static void
test_day_rollover (void)
{
  UINT64  Epoch;

  /* 10 s before midnight relative to the calendar zero. */
  assert (compute_epoch ((86400 - 10) * 32768ULL, 0, ZERO_MIN, &Epoch) == EFI_SUCCESS);
  assert (Epoch == ZERO_MIN + 86400 - 10);

  /* Exactly one day: the date rolls over, the math must not. */
  assert (compute_epoch (86400ULL * 32768ULL, 0, ZERO_MIN, &Epoch) == EFI_SUCCESS);
  assert (Epoch == ZERO_MIN + 86400);

  /* A negative offset pulls the time back, but stays inside the band. */
  assert (compute_epoch ((86400 + 20) * 32768ULL, -86400LL * 32768LL, ZERO_MIN, &Epoch) == EFI_SUCCESS);
  assert (Epoch == ZERO_MIN + 20);

  /* Pulled back below the band floor: fail closed instead of emitting it. */
  assert (compute_epoch (20 * 32768ULL, -86400LL * 32768LL, ZERO_MIN, &Epoch) == EFI_DEVICE_ERROR);
}

static void
test_validators (void)
{
  UINT64  Epoch;

  /* 47-bit upcount boundary is accepted, 48-bit is not. */
  assert (PmuRtcUpcountTicksValid (OPENBOOT_PMU_RTC_UPCOUNT_MAX));
  assert (!PmuRtcUpcountTicksValid (OPENBOOT_PMU_RTC_UPCOUNT_MAX + 1));

  /* 6-byte signed offset boundary. */
  assert (PmuRtcOffsetTicksValid (OPENBOOT_PMU_RTC_OFFSET_MAX));
  assert (PmuRtcOffsetTicksValid (-OPENBOOT_PMU_RTC_OFFSET_MAX));
  assert (!PmuRtcOffsetTicksValid (OPENBOOT_PMU_RTC_OFFSET_MAX + 1));
  assert (!PmuRtcOffsetTicksValid (-OPENBOOT_PMU_RTC_OFFSET_MAX - 1));

  /* Calendar zero is a caller-asserted UTC base: 0 is the Unix epoch, negative never. */
  assert (PmuRtcCalendarZeroValid (1));
  assert (PmuRtcCalendarZeroValid (0));
  assert (!PmuRtcCalendarZeroValid (-1));

  /* Plausibility band edges. */
  assert (PmuRtcEpochSecondsPlausible (OPENBOOT_PMU_RTC_EPOCH_MIN));
  assert (PmuRtcEpochSecondsPlausible (OPENBOOT_PMU_RTC_EPOCH_MAX));
  assert (!PmuRtcEpochSecondsPlausible (OPENBOOT_PMU_RTC_EPOCH_MIN - 1));
  assert (!PmuRtcEpochSecondsPlausible (OPENBOOT_PMU_RTC_EPOCH_MAX + 1));
  assert (!PmuRtcEpochSecondsPlausible (0));

  /* Garbage-in: NULL and out-of-range inputs are rejected. */
  assert (PmuRtcComputeEpochSeconds (NULL, &Epoch) == EFI_INVALID_PARAMETER);
  assert (compute_epoch (0, 0, TEST_ZERO_2026, NULL) ==
          EFI_INVALID_PARAMETER);
  assert (compute_epoch (OPENBOOT_PMU_RTC_UPCOUNT_MAX + 1, 0, TEST_ZERO_2026, &Epoch) == EFI_INVALID_PARAMETER);
  assert (compute_epoch (0, OPENBOOT_PMU_RTC_OFFSET_MAX + 1, TEST_ZERO_2026, &Epoch) == EFI_INVALID_PARAMETER);
}

static void
test_fail_closed (void)
{
  UINT64  Epoch;

  /* A negative calendar zero is refused; a zero one (Unix) with a tiny reading lands before the plausibility band. */
  assert (compute_epoch (32768, 0, -1, &Epoch) == EFI_INVALID_PARAMETER);
  assert (compute_epoch (32768, 0, 0, &Epoch) == EFI_DEVICE_ERROR);

  /* A reading whose result falls outside the band is an error. */
  assert (compute_epoch (0, 0, OPENBOOT_PMU_RTC_EPOCH_MAX + 1, &Epoch) == EFI_DEVICE_ERROR);
  assert (compute_epoch (0, 0, 100, &Epoch) == EFI_DEVICE_ERROR);

  /*
   * Offset larger than the upcount: the sum is negative. This models a
   * freshly zeroed PMU whose offset has not been initialized, and the
   * read-only default (rtc-offset-readonly): never fabricate a date.
   */
  assert (compute_epoch (32768, -2 * 32768LL, TEST_ZERO_2026, &Epoch) == EFI_DEVICE_ERROR);
  assert (compute_epoch (0, -1, TEST_ZERO_2026, &Epoch) == EFI_DEVICE_ERROR);

  /* A zeroed PMU at tick 0 with a zero offset is exactly the calendar zero. */
  assert (compute_epoch (0, 0, ZERO_MAX, &Epoch) == EFI_SUCCESS);
  assert (Epoch == ZERO_MAX);
}

/* The one live sample of rtc-epoch.md section 9 (2026-11-05): upcount 913371323716 at ~65.5 kHz, offset 58324210322098. */
#define SAMPLE_UPCOUNT  913371323716ULL
#define SAMPLE_OFFSET   58324210322098LL

static void
test_measured_sample (void)
{
  UINT64  Epoch;

  /* Scaled to 32768 Hz (shift 1) and counted from the Unix epoch: 2026-11-05T03:49:45Z, the day of the session. */
  assert (compute_epoch (SAMPLE_UPCOUNT >> 1, SAMPLE_OFFSET, 0, &Epoch) == EFI_SUCCESS);
  assert (Epoch == 1793850585ULL);

  /* Unscaled it would run twice as fast and land in 2027, which the session date refutes. */
  assert (compute_epoch (SAMPLE_UPCOUNT, SAMPLE_OFFSET, 0, &Epoch) == EFI_SUCCESS);
  assert (Epoch == 1807787525ULL);
}

static void
test_rate_classes (void)
{
  UINT32  Shift = 9;

  /* 50 ms at 24 MHz with a 32768 Hz upcount and with a 65536 Hz one. */
  assert (PmuRtcClassifyRate (1638, 1200000, 24000000, &Shift) == EFI_SUCCESS && Shift == 0);
  assert (PmuRtcClassifyRate (3277, 1200000, 24000000, &Shift) == EFI_SUCCESS && Shift == 1);
  /* The measured 65562.6 Hz. */
  assert (PmuRtcClassifyRate (329274, 5022000 * 24ULL, 24000000, &Shift) == EFI_SUCCESS && Shift == 1);
  /* Edges of the 12.5% window around 65536 Hz (3277 ticks per 50 ms is the centre). */
  assert (PmuRtcClassifyRate (3686, 1200000, 24000000, &Shift) == EFI_SUCCESS && Shift == 1);
  assert (PmuRtcClassifyRate (3687, 1200000, 24000000, &Shift) == EFI_DEVICE_ERROR && Shift == 0);
  /* Edges of the window around 32768 Hz and the low edge of the one around 65536 Hz (the 12.5% bounds are 1433.6 and 1843.2 ticks, 2867.2 for 65536). */
  assert (PmuRtcClassifyRate (1434, 1200000, 24000000, &Shift) == EFI_SUCCESS && Shift == 0);
  assert (PmuRtcClassifyRate (1433, 1200000, 24000000, &Shift) == EFI_DEVICE_ERROR);
  assert (PmuRtcClassifyRate (1843, 1200000, 24000000, &Shift) == EFI_SUCCESS && Shift == 0);
  assert (PmuRtcClassifyRate (1844, 1200000, 24000000, &Shift) == EFI_DEVICE_ERROR);
  assert (PmuRtcClassifyRate (2868, 1200000, 24000000, &Shift) == EFI_SUCCESS && Shift == 1);
  assert (PmuRtcClassifyRate (2867, 1200000, 24000000, &Shift) == EFI_DEVICE_ERROR);
  /* A 1 GHz counter (CNTFRQ on the M5) over the same 50 ms. */
  assert (PmuRtcClassifyRate (3277, 50000000, 1000000000, &Shift) == EFI_SUCCESS && Shift == 1);
  /* Neither class: 1 kHz, 200 kHz, and 49152 Hz (between the two windows). */
  assert (PmuRtcClassifyRate (50, 1200000, 24000000, &Shift) == EFI_DEVICE_ERROR);
  assert (PmuRtcClassifyRate (10000, 1200000, 24000000, &Shift) == EFI_DEVICE_ERROR);
  assert (PmuRtcClassifyRate (2458, 1200000, 24000000, &Shift) == EFI_DEVICE_ERROR);
  /* Garbage in. */
  assert (PmuRtcClassifyRate (0, 1200000, 24000000, &Shift) == EFI_INVALID_PARAMETER);
  assert (PmuRtcClassifyRate (3277, 0, 24000000, &Shift) == EFI_INVALID_PARAMETER);
  assert (PmuRtcClassifyRate (3277, 1200000, 0, &Shift) == EFI_INVALID_PARAMETER);
  assert (PmuRtcClassifyRate (3277, 1200000, 24000000, NULL) == EFI_INVALID_PARAMETER);
  assert (PmuRtcClassifyRate (OPENBOOT_PMU_RTC_UPCOUNT_MAX + 1, 1200000, 24000000, &Shift) == EFI_INVALID_PARAMETER);
  assert (PmuRtcClassifyRate (3277, ~0ULL, 24000000, &Shift) == EFI_INVALID_PARAMETER);
}

static void
test_sign_extend_48 (void)
{
  assert (PmuRtcSignExtend48 (0) == 0);
  assert (PmuRtcSignExtend48 (SAMPLE_OFFSET) == SAMPLE_OFFSET);
  assert (PmuRtcSignExtend48 (0x7FFFFFFFFFFFULL) == 0x7FFFFFFFFFFFLL);
  assert (PmuRtcSignExtend48 (0xFFFFFFFFFFFFULL) == -1);
  assert (PmuRtcSignExtend48 (0x800000000000ULL) == -0x800000000000LL);
  /* Bits above 48 are not part of the value. */
  assert (PmuRtcSignExtend48 (0xFFFF000000000001ULL) == 1);
}

int
main (void)
{
  test_kb_formula ();
  test_day_rollover ();
  test_validators ();
  test_fail_closed ();
  test_measured_sample ();
  test_rate_classes ();
  test_sign_extend_48 ();
  puts ("OpenBoot PMU RTC epoch tests OK");
  return 0;
}
