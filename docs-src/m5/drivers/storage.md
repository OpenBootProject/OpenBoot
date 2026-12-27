+++
title = "Storage on the M5 Series"
summary = "Internal disk on the M5 Series: the coprocessor and SART nodes the code reaches, the write window, and what is known."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

The generic part of this stream (binding, layering, registry values, build, host tests) is described on [Storage driver](../../drivers/storage.md).

## Hardware on this generation

The internal disk of the M5 Pro (T6050) sits behind Apple's ANS coprocessor,
not behind a standard NVMe controller. The code looks the controller up in the
device tree at `/arm-io/ans` and its memory-protection block at
`/arm-io/sart-ans`. In the sanitised device tree of this machine the SART node
reports a compatible that is not one of the versions in the firmware's component
table, so the analyzer reports a version mismatch; the
[hardware blocks page](../hardware.md) lists it with the other nodes.

## How the code reaches it

- **Through EL2 (default).** EL2 shows the guest a register window in place of
  the real controller (`ACPI\OBNV0001`) and mediates the commands. A write
  window in EL2 limits which blocks the guest may write; the Windows driver
  enforces the same window.
- **Directly.** A second transport lets the guest own the real coprocessor
  (`ACPI\OBNV0002`). The UEFI driver for that case hands the controller back in
  the state Windows expects at `ExitBootServices`.
- **Read-only by default.** See the generic page: builds define `NVME_NO_WRITE`
  and all three UEFI storage drivers refuse writes.

## Firmware and tunables

The repository supplies no firmware for the disk, and this page names no
firmware file for it.

## Status

Device Mac17,8 (J716s) (descriptor tier supported):

| Feature | State | Evidence and notes |
|---|---|---|
| Internal storage | experimental | Read-only by default. Single measured runs are in the hardware results, area "Internal storage"; they only read. The installed Windows runs from this disk, but no separate test of the write path is published. |

Device Mac17,10 (K116c) (descriptor tier experimental):

| Feature | State | Evidence and notes |
|---|---|---|
| Internal storage | experimental | - |

Device T6051 on J716s (unverified) (descriptor tier experimental):

| Feature | State | Evidence and notes |
|---|---|---|
| Internal storage | - | - |

The words are defined in [Status words](../../hardware/status-words.md). The full matrix is on the [status page](../status.md).

The [hardware results](../hardware-results.md#internal-storage) record
read-only runs of the driver in its native mode in Windows PE (2026-11-17
and 2026-11-18): reads of the internal disk that match EL2's own reads,
2600 MB/s sequential and 18,498 IOPS of 4 KiB random reads at queue depth 1,
and an installed Windows that starts from the internal disk with `obans` as
its boot-start driver. On the M5 Max the standard Windows Setup installed
Windows 11 to the internal disk (2026-12-26), and Windows starts from it.

## Not verified or unknown

- The published results are single runs; the stop and reset paths and a
  crash dump were not exercised.
- An installed Windows writes to its disk all the time, but no separate test of
  the write path is published. Do not enable it on a machine with data you care
  about.
- The ANS and SART versions of this SoC were not established from primary
  evidence for this page.
