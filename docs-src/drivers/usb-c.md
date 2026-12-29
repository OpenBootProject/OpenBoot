+++
title = "USB-C driver"
summary = "The Windows glue driver for the USB-C ports as the operating system sees it: binding, layering, build and host tests, and how the Thunderbolt and USB4 drivers relate to it."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

Maturity: **experimental**. `obusbc` itself has no published hardware result.
The hardware, the way the code reaches it and the results are on the page of
each generation; the table at the end links them.

USB4 and Thunderbolt: **experimental**. The tree carries a Thunderbolt
service in the EL2 boot object; the Windows drivers for it are in the driver
repository (see [Thunderbolt and USB4](#thunderbolt-and-usb4) below). The hardware
observations are display output over a tunnelled DisplayPort link and the return
of a cable that was pulled; the rest is not verified.

## What the driver is

`obusbc` (`drivers/usb/controller` in [openboot-windows-drivers](https://github.com/OpenBootProject/openboot-windows-drivers)) is a small KMDF function driver for the ACPI nodes
`ACPI\OBUC0001` and `ACPI\OBUC0002`, one per USB-C port. It does not
implement USB. The intended design leaves the xHCI registers to Windows'
own `USBXHCI` driver and has `obusbc` handle the platform-specific glue
around them; nothing in this tree wires the two together yet.

The firmware in this tree does not create the ACPI nodes `obusbc` binds to, so
it cannot attach as shipped. The core never writes the xHCI register range,
never touches power management or the IOMMU, and bounds every wait. The
Windows layer drops any register access outside the mapped windows and
remembers that it happened. The core is covered by host tests only.

The INF installs a demand-start service in the System class and requires
KMDF 1.33.

## Thunderbolt and USB4

Thunderbolt and USB4 are not handled by `obusbc`. They have their own pieces,
all opt-in and none in the default release image:

- **EL2 Thunderbolt service.** `openboot/src/tbcore` and the per-SoC
  register maps under `openboot/src/soc` hold the power and connection logic. The
  service that the Windows drivers call is built with `TB_SVC_PWR=1`, which
  the makefile refuses in a release image. It reports the Thunderbolt
  hardware to the guest in a hand-off record of type 23. The monitor command
  `tbsvc` reads its state (`docs/debug-channel.md`).
- **Firmware tables.** A firmware built with `OPENBOOT_ACPI_TB=1` (which needs
  `OPENBOOT_ACPI_MADT=1`) emits the ACPI nodes `OBTB0001` (host interface)
  and `OBAC0001` (USB-C PHY of a Thunderbolt port), and only when the type-23
  record is present. See [ACPI ids](acpi-ids.md).
- **Windows drivers.** `obtb` (host interface, with the connection
  manager core), `obatc` (PHY of a port) and `obhpm` (Type-C
  connector model; a skeleton that no firmware table emits yet), all under
  `drivers/usb` of the driver repository.
- **Display.** DisplayPort tunnelled through a Thunderbolt 5 dock reaches two
  external displays; that stream is described on
  [External displays](display-external.md).
- **Replug.** `obtb` brings a port up again after the cable was pulled and put
  back, also when that happened while the port was busy. A display plugged in
  directly, without a dock, is accepted too. Five replugs in a row came back on
  the test machine.
- **Host tests.** `tests/tb_host` covers the service here, and the connection manager
  and the drivers' pure logic in the driver repository. A host test is not a hardware result.

Not verified: Thunderbolt storage, power delivery, the repeated eject request
after a program refused one, a monitor without Thunderbolt connected
straight to a Type-C port (designed in `docs/tb5-dp-alt-design.md`, not run on
a monitor), and the second host port. No published result records which of
`obtb`, `obatc` or `obusbc` were loaded in the display run.

## Build and host tests

The driver is built and tested in [openboot-windows-drivers](https://github.com/OpenBootProject/openboot-windows-drivers): see its README. How a test-signed
package is made and loaded is in the [overview](index.md#build-sign-and-load).

## What works today without this driver

USB devices that work in Windows today do so through passed-through xHCI
nodes (`PNP0D10`, bound by Microsoft's `USBXHCI`), not through this driver.

## Generations

The hardware reality of this stream, per generation:

| Generation | Page |
|---|---|
| M5 Series | [M5 Series](../m5/drivers/usb-c.md) |
