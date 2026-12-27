+++
title = "Bluetooth on the M5 Series"
summary = "Built-in Bluetooth on the M5 Series: the N1 module, the firmware file the UEFI code loads, and what is known."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

The generic part of this stream (binding, layering, registry values, build, host tests) is described on [Bluetooth driver](../../drivers/bluetooth.md).

## Hardware on this generation

The Bluetooth function belongs to the same Apple N1 wireless module as Wi-Fi.
It appears to the guest as a PCI function (`VEN_106B&DEV_1903`), only in an
image built with `WLAN_BOOT=1` (off by default). The driver's child device has the hardware ID
`OBBT\N1HCI`. The module's
DMA offset and Bluetooth address reach the driver through the `_DSD`
properties of its ACPI node.

## How the code reaches it

The firmware side is in `uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/WlanPt.c`.
At ReadyToBoot it reads the module firmware from the first file system that
has it and hands it to EL2, which boots the module from it. The same file also
describes the PCI host bridge and device that the firmware publishes in its
ACPI tables. The Windows driver then starts the module's main stage over the
ring transport.

## Firmware and tunables

The firmware is read from `\EFI\OpenBoot\n1-firmware.bin`. Without that file
the boot continues without Bluetooth. The module's firmware is vendor
firmware: you supply it from your own machine, and it is not in the
repository.

## Status

Device Mac17,8 (J716s) (descriptor tier supported):

| Feature | State | Evidence and notes |
|---|---|---|
| Bluetooth | experimental | - |

Device Mac17,10 (K116c) (descriptor tier experimental):

| Feature | State | Evidence and notes |
|---|---|---|
| Bluetooth | experimental | The radio starts; pairing was not tested. |

Device T6051 on J716s (unverified) (descriptor tier experimental):

| Feature | State | Evidence and notes |
|---|---|---|
| Bluetooth | - | - |

The words are defined in [Status words](../../hardware/status-words.md). The full matrix is on the [status page](../status.md).

On the M5 Pro the driver loads in the installed Windows (the Secure Boot run in
the [hardware results](../hardware-results.md#secure-boot)). On the M5 Max the
radio starts. Pairing was not tested there.

## Not verified or unknown

- No published hardware result: pairing, device discovery and data transfer
  are not claimed to work.
- The in-code comments describe a history of start-up failures with the
  module (a DMA abort traced to the buffer's device address); the current
  code allocates the buffer accordingly, but this page does not claim the
  start is reliable.
- No other generation has been tried.
