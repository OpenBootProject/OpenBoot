+++
title = "Wi-Fi on the M5 Series"
summary = "Built-in Wi-Fi on the M5 Series: the N1 module, how the boot code powers and boots it, the firmware file, and what is known."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

The generic part of this stream (binding, layering, registry values, build, host tests) is described on [Wi-Fi driver](../../drivers/wifi.md).

## Hardware on this generation

The Wi-Fi function belongs to the Apple N1 wireless module, which appears to
the guest as a PCI function (`VEN_106B&DEV_1902`) behind a PCIe root complex.
EL2 passes the function through with one message interrupt. This happens only
in an image built with `WLAN_BOOT=1` (off by default) and `WLAN_FN1=1`; the
default image does not boot the module.

## How the code reaches it

The boot code has a bounded bring-up engine for the PCIe root complex of this
SoC (`openboot/src/soc/t6050/apcie_t6050_*.c`: power-management rows, a controller stage
and a module power write), driven by `openboot/src/wlan_boot.c`. EL2 boots the
module from the firmware it is given (see below). The Windows driver
(`win/network/obwlan-n1`) then talks to the module over its ring transport as described on
the generic page.

## Firmware and tunables

The module boots from vendor firmware that is not in the repository. The UEFI
code looks for it at `\EFI\OpenBoot\n1-firmware.bin` (see
[Bluetooth](bluetooth.md), which shares the file). You supply it from your own
machine. The INF exposes advanced settings, including a preferred band.

## Status

Device Mac17,8 (J716s) (descriptor tier supported):

| Feature | State | Evidence and notes |
|---|---|---|
| Wi-Fi | experimental | - |

Device Mac17,10 (K116c) (descriptor tier experimental):

| Feature | State | Evidence and notes |
|---|---|---|
| Wi-Fi | experimental | - |

Device T6051 on J716s (unverified) (descriptor tier experimental):

| Feature | State | Evidence and notes |
|---|---|---|
| Wi-Fi | - | - |

The words are defined in [Status words](../../hardware/status-words.md). The full matrix is on the [status page](../status.md).

The driver connects the installed Windows to a wireless network on the M5 Pro
and on the M5 Max (2026-12-26). Speed and range were not recorded. The new steps
that bring back a lost link, and the reset of the Wi-Fi function that the boot
image offers with `WLAN_FN1_RESET=1`, have run only in the host simulation.

## Not verified or unknown

- Speed, range and long-term stability.
- `WLAN_REENUM_RETRY=1` and `WLAN_FN1_RESET=1` have no result on hardware of their
  own; both are off by default.
- Which network types work is not established by any published result; the
  code comments describe open and WPA2-Personal joins and a WPA3 (SAE)
  path, none of it verified here.
- No other generation has been tried.
