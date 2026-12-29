+++
title = "USB-C on the M5 Series"
summary = "USB-C ports on the M5 Series: the ATC PHY and dwc3 blocks the code reaches, the replug sequence, and what is known."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

@generic@

## Hardware on this generation

Each USB-C port has a DesignWare dwc3 controller and an Apple ATC PHY. The boot
code finds them through the device tree by path (`openboot/src/usb.c`). In the
sanitised device tree of the M5 Pro (T6050) the PHY nodes carry a chip-specific
compatible that the generic accept list does not contain; the
[hardware blocks page](../hardware.md) shows them as version mismatches.

## How the code reaches it

`obusbc` replugs the port on device start (`D0Entry`) through its core:

1. tear the port down, then
2. run the USB2 PHY and pipe-handler sequence of the ATC block,
3. switch the dwc3 controller to host role, apply the tunable register values
   (they come from an ACPI `_DSM` method on the node), and
4. perform the controller soft reset.

Sequence and values come from the OpenBoot raw host code
(`openboot/src/openboot_usb_raw.c`, `openboot/src/usb.c`). Whether replaying
the sequence at `D0Entry` is correct after the hand-off to the guest is
untested.

## Firmware and tunables

The tunable values are delivered by the firmware's ACPI tables, not stored in
the driver. The firmware in this tree has no table that publishes
`ACPI\OBUC0001` or `ACPI\OBUC0002`.

## Status

@status@

USB devices that work in Windows on this generation today do so through
passed-through xHCI nodes (`PNP0D10`, bound by Microsoft's `USBXHCI`), not
through `obusbc`. That path is basic and unstable: a port can drop together
with its devices.

The published hardware results contain no entry for `obusbc`. One result
touches USB indirectly: Windows PE reaches Setup with the xHCI IOVA reuse fix
in place (listed under the virtual interrupt controller). It does not say that
`obusbc` was loaded, and no result records USB storage or other USB-C
behaviour in Windows.

## Not verified or unknown

- No published hardware result for `obusbc`; no result records that it was
  loaded on hardware.
- Port stability, hot-plug, power management and IOMMU handling are not
  addressed.
- USB4 and Thunderbolt: an EL2 Thunderbolt service (`TB_SVC_PWR=1`), the
  firmware nodes `OBTB0001` and `OBAC0001` (`OPENBOOT_ACPI_TB=1`) and the
  drivers `obtb` and `obatc` (driver repository) exist; none is in the default release
  image. Display output works, and on 2026-12-26 five cable replugs in a row
  came back in 4 to 8 seconds with `obtb` 1.2.25.0 on the M5 Pro (see
  [External displays](display-external.md)). The driver repository holds 1.2.26.0, which also
  repeats a refused eject; that part has not been tried with a cable.
- Not verified: Thunderbolt storage, power delivery, a monitor without
  Thunderbolt on a Type-C port, and the second host port.
