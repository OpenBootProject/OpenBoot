// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <PiDxe.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/RealTimeClockLib.h>
#include <Library/UefiBootServicesTableLib.h>

EFI_BOOT_SERVICES *gBS;
EFI_GUID gEfiEventVirtualAddressChangeGuid;

static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_RTC_EXTENSION Ext;
} handoff;
static UINT64 counter = 1000000000;
static EFI_EVENT_NOTIFY virtual_notify;
static unsigned conversions;

VOID *EFIAPI AllocateRuntimeCopyPool(UINTN Size, CONST VOID *Buffer)
{
    VOID *copy = malloc(Size);
    assert(copy != NULL);
    memcpy(copy, Buffer, Size);
    return copy;
}
VOID *EFIAPI AllocateRuntimeZeroPool(UINTN Size)
{
    VOID *zero = calloc(1, Size);
    assert(zero != NULL);
    return zero;
}
VOID *EFIAPI CopyMem(VOID *Dest, CONST VOID *Src, UINTN Length) { return memcpy(Dest, Src, Length); }
static UINT64 cntfrq = 24000000;
UINT64 EFIAPI ArmGenericTimerGetSystemCount(VOID) { return counter; }
UINTN EFIAPI ArmGenericTimerGetTimerFreq(VOID) { return cntfrq; }
CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID) { return &handoff.Core; }
VOID EFIAPI OpenBootHandoffSet(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff) {}
EFI_STATUS EFIAPI EfiConvertPointer(UINTN Options, VOID **Address)
{
    conversions++;
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI create_event(UINT32 Type, EFI_TPL Tpl,
    EFI_EVENT_NOTIFY Notify, CONST VOID *Context, CONST EFI_GUID *Group, EFI_EVENT *Event)
{
    virtual_notify = Notify;
    return EFI_SUCCESS;
}

int main(void)
{
    static EFI_BOOT_SERVICES services;
    EFI_TIME time;
    EFI_TIME_CAPABILITIES capabilities;

    memset(&services, 0, sizeof(services));
    services.CreateEventEx = create_event;
    gBS = &services;
    memset(&handoff, 0, sizeof(handoff));
    handoff.Core.TotalSize = sizeof(handoff);
    handoff.Ext.Header.Type = OPENBOOT_EXT_RTC;
    handoff.Ext.Header.Size = sizeof(handoff.Ext);
    handoff.Ext.EpochSeconds = 1767225600;
    handoff.Ext.CounterFrequency = 24000000;
    handoff.Ext.CounterValue = counter;
    handoff.Ext.Flags = OPENBOOT_RTC_EPOCH_VALID;

    assert(LibRtcInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(virtual_notify != NULL);
    memset(&time, 0, sizeof(time));
    time.TimeZone = EFI_UNSPECIFIED_TIMEZONE;
    counter += 2 * handoff.Ext.CounterFrequency;
    assert(LibGetTime(&time, &capabilities) == EFI_SUCCESS);
    assert(time.Year == 2026 && time.Month == 1 && time.Day == 1);
    assert(time.Hour == 0 && time.Minute == 0 && time.Second == 2);
    assert(capabilities.Resolution == 1 && capabilities.SetsToZero == FALSE);

    // The generic wrapper presets TimeZone/Daylight from its RAM settings, and a rejected SetTime still leaves the zone of that call there
    // (RealTimeClock.c updates them before LibSetTime returns an error). SetTime is unsupported, so no zone was ever set: whatever the
    // preset, the lib reports the PMU's UTC and says UNSPECIFIED/0 (the platform does not know the zone).
    time.TimeZone = 60;
    time.Daylight = 0;
    assert(LibGetTime(&time, NULL) == EFI_SUCCESS);
    assert(time.Hour == 0 && time.Minute == 0 && time.Second == 2);
    assert(time.TimeZone == EFI_UNSPECIFIED_TIMEZONE && time.Daylight == 0);
    time.TimeZone = -360;
    time.Daylight = EFI_TIME_IN_DAYLIGHT | EFI_TIME_ADJUST_DAYLIGHT;
    assert(LibGetTime(&time, NULL) == EFI_SUCCESS);
    assert(time.Day == 1 && time.Hour == 0 && time.Minute == 0 && time.Second == 2);
    assert(time.TimeZone == EFI_UNSPECIFIED_TIMEZONE && time.Daylight == 0);
    time.TimeZone = EFI_UNSPECIFIED_TIMEZONE;
    time.Daylight = EFI_TIME_IN_DAYLIGHT;
    assert(LibGetTime(&time, NULL) == EFI_SUCCESS);
    assert(time.Hour == 0 && time.Daylight == 0);

    virtual_notify(NULL, NULL);
    assert(conversions == 1);
    assert(LibSetTime(&time) == EFI_UNSUPPORTED);
    assert(LibSetWakeupTime(TRUE, &time) == EFI_UNSUPPORTED);
    counter = handoff.Ext.CounterValue - 1;
    assert(LibGetTime(&time, NULL) == EFI_DEVICE_ERROR);

    // m2a-t7j: CNTFRQ is 1 GHz while stage 1 scales CounterValue to the 24 MHz
    // ADT timebase. The clock compares both in the record's units.
    cntfrq = 1000000000;
    counter = 5000000000ULL;                       // 5 s at 1 GHz
    handoff.Ext.CounterValue = 5 * 24000000ULL;    // the same instant at 24 MHz
    assert(LibRtcInitialize(NULL, NULL) == EFI_SUCCESS);
    counter += 2 * cntfrq;
    time.TimeZone = EFI_UNSPECIFIED_TIMEZONE;
    time.Daylight = 0;
    assert(LibGetTime(&time, NULL) == EFI_SUCCESS);
    assert(time.Year == 2026 && time.Hour == 0 && time.Minute == 0 && time.Second == 2);

    // No PMU epoch (stage 1 has no SPMI yet): the RTC still comes up, from the
    // 2020-01-01 placeholder plus the time since stage 1 took CounterValue.
    handoff.Ext.Flags = 0;
    handoff.Ext.EpochSeconds = 0;
    assert(LibRtcInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(LibGetTime(&time, NULL) == EFI_SUCCESS);
    assert(time.Year == 2020 && time.Month == 1 && time.Day == 1 && time.Second == 2);

    // A malformed record is ignored entirely: the clock counts from now.
    handoff.Ext.Flags = OPENBOOT_RTC_EPOCH_VALID;
    handoff.Ext.EpochSeconds = 1767225600;
    handoff.Ext.Reserved0 = 0x28c600000;
    assert(LibRtcInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(LibGetTime(&time, NULL) == EFI_SUCCESS);
    assert(time.Year == 2020 && time.Second == 0);

    // The conversion from the handoff epoch: leap years, century rule, year end, the measured sample.
    cntfrq = 24000000;
    counter = 1000000000;
    handoff.Ext.CounterFrequency = 24000000;
    handoff.Ext.CounterValue = counter;
    handoff.Ext.Reserved0 = 0;
    handoff.Ext.Flags = OPENBOOT_RTC_EPOCH_VALID;
    time.TimeZone = EFI_UNSPECIFIED_TIMEZONE;
    time.Daylight = 0;

    handoff.Ext.EpochSeconds = 1709208000;          // 2024-02-29T12:00:00Z, a leap day
    assert(LibRtcInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(LibGetTime(&time, NULL) == EFI_SUCCESS);
    assert(time.Year == 2024 && time.Month == 2 && time.Day == 29 && time.Hour == 12);

    handoff.Ext.EpochSeconds = 1835481599;          // 2028-02-29T23:59:59Z, then one second later
    assert(LibRtcInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(LibGetTime(&time, NULL) == EFI_SUCCESS);
    assert(time.Year == 2028 && time.Month == 2 && time.Day == 29 && time.Hour == 23 && time.Minute == 59 && time.Second == 59);
    counter += cntfrq;
    assert(LibGetTime(&time, NULL) == EFI_SUCCESS);
    assert(time.Year == 2028 && time.Month == 3 && time.Day == 1 && time.Hour == 0 && time.Second == 0);

    counter = handoff.Ext.CounterValue;
    handoff.Ext.EpochSeconds = 4107542399ULL;       // 2100-02-28T23:59:59Z: 2100 is not a leap year
    assert(LibRtcInitialize(NULL, NULL) == EFI_SUCCESS);
    counter += cntfrq;
    assert(LibGetTime(&time, NULL) == EFI_SUCCESS);
    assert(time.Year == 2100 && time.Month == 3 && time.Day == 1 && time.Hour == 0 && time.Second == 0);

    counter = handoff.Ext.CounterValue;
    handoff.Ext.EpochSeconds = 1798761599;          // 2026-12-31T23:59:59Z, then the year rolls over
    assert(LibRtcInitialize(NULL, NULL) == EFI_SUCCESS);
    counter += cntfrq;
    assert(LibGetTime(&time, NULL) == EFI_SUCCESS);
    assert(time.Year == 2027 && time.Month == 1 && time.Day == 1 && time.Second == 0);

    counter = handoff.Ext.CounterValue;
    handoff.Ext.EpochSeconds = 1793850585;          // the measured PMU sample: 2026-11-05T03:49:45Z
    assert(LibRtcInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(LibGetTime(&time, NULL) == EFI_SUCCESS);
    assert(time.Year == 2026 && time.Month == 11 && time.Day == 5 && time.Hour == 3 && time.Minute == 49 && time.Second == 45);
    assert(time.Nanosecond == 0);

    // SetTime never pretends: it stays EFI_UNSUPPORTED and the clock does not move.
    time.Year = 2030;
    assert(LibSetTime(&time) == EFI_UNSUPPORTED);
    time.TimeZone = EFI_UNSPECIFIED_TIMEZONE;
    assert(LibGetTime(&time, NULL) == EFI_SUCCESS);
    assert(time.Year == 2026 && time.Month == 11 && time.Day == 5);

    puts("OpenBoot RTC tests OK");
    return 0;
}
