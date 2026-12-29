+++
title = "Input on the M5 Series"
summary = "Built-in keyboard and trackpad on the M5 Series: the coprocessor the code reaches, the firmware the trackpad needs, and what has been seen working."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

The generic part of this stream (binding, layering, registry values, build, host tests) is described on [Input driver](../../drivers/input.md).

## Hardware on this generation

The built-in keyboard and trackpad are not USB or standard HID devices. They
sit behind an input coprocessor that the boot code finds in the device tree at
`/arm-io/mtp`, with its IOMMU at `/arm-io/dart-mtp`. Input reports reach the
host through a mailbox and DockChannel windows. Device-specific values in the
Windows driver (hardware ids, register layout, firmware names) were taken from
the M5 Pro (T6050); check each of them on another SoC of this generation before
relying on it.

## How the code reaches it

- **Transport.** The Windows driver polls the input coprocessor's mailbox and
  DockChannel windows from a 4 ms timer. It never writes the DockChannel
  transmit registers.
- **Ownership.** The input coprocessor is claimed from EL2 through a
  hypercall at start, so the EL2 layer and the guest do not both drive it.
- **Boot code.** The boot code contains read-only probes of the coprocessor and
  its IOMMU (`openboot/src/ui_mtp_probe.c`); they never write a device register.

## Firmware and tunables

The trackpad needs vendor firmware. The firmware is not in the repository; the
boot-image build takes it from your own machine (`MTFW_PLIST`) or builds
without it (`MTFW_NONE=1`, keyboard only). See
[Build and host tests](../../start/build.md). Without the firmware the trackpad
does not work.

A release build (`OB_PROFILE=release`) never carries the trackpad firmware:
the build forces `MTFW_NONE=1` and refuses `MTFW_PLIST`. The firmware is meant to be read
from your own macOS and sealed into the measured install slot
(`tp_off`, `tp_size`, `tp_sha256`); the boot prints
`mtfw: load ok src=slot` when that blob loaded, and `mtfw: blob none (no slot
blob)` when the slot holds none (the trackpad then stays off, the keyboard
works). A development image (the default profile) keeps the embedded blob as a
fallback.

## Status

Device Mac17,8 (J716s) (descriptor tier supported):

| Feature | State | Evidence and notes |
|---|---|---|
| Built-in keyboard | works | [Hardware results, area "Built-in keyboard"](../hardware-results.md#built-in-keyboard). Keyboard reports on raw EL2, and the keyboard types in Windows Setup. |
| Built-in trackpad in Windows | experimental | Works in the boot menu and in the installed Windows. Up to obhid 0.1.2 the Windows driver switches on the keyboard only until Collections is set to 0x7. It needs firmware taken from the machine's own macOS. |

Device Mac17,10 (K116c) (descriptor tier experimental):

| Feature | State | Evidence and notes |
|---|---|---|
| Built-in keyboard | experimental | - |
| Built-in trackpad in Windows | experimental | This board sends its touch frames in another format (report 0x5a); the menu and the obhid driver read it on this board only. Up to obhid 0.1.2 it needs Collections set to 0x7 in Windows. |

Device T6051 on J716s (unverified) (descriptor tier experimental):

| Feature | State | Evidence and notes |
|---|---|---|
| Built-in keyboard | - | - |
| Built-in trackpad in Windows | - | - |

The words are defined in [Status words](../../hardware/status-words.md). The full matrix is on the [status page](../status.md).

Only the hardware results are a source for this section (see the
[hardware facts policy](../../facts/policy.md)). They record, on an M5 Pro:

- the internal keyboard and trackpad work on raw EL2, with keyboard
  reports, touch reports and pointer events, and no DockChannel
  desynchronisation over a 2300 second run;
- the keyboard types in Windows Setup;
- the input core sleeps when idle.

Since 2026-12-26 they also record the keyboard and the trackpad in the boot menu
and in the installed Windows, on the M5 Pro and on the M5 Max. The
driver's registry value `Collections` is 7, which switches on the keyboard, the
trackpad and the media keys; up to obhid 0.1.2 the INF set 1, the keyboard only,
again on each install. The M5 Max sends its touches in another format
(report `0x5a`), which the menu and the driver read on that machine only.

The record does not cover the Fn layer, palm rejection or the mouse fallback.

## Not verified or unknown

- Gestures and the other details of a Precision Touchpad were not recorded.
- Pointer scaling and palm-rejection thresholds in the code are marked in
  its comments as inferred, not confirmed.
- The T6051 descriptor has never been run; nothing here applies to it.
- No other generation has been tried.
