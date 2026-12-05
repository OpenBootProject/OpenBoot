+++
title = "USB-C driver"
summary = "The Windows glue driver for the USB-C ports as the operating system sees it: binding, layering, build and host tests, and the state of USB4 and Thunderbolt."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

Maturity: **experimental, never loaded on hardware**. The hardware, the way
the code reaches it and the results are on the page of each generation; the
table at the end links them.

USB4 and Thunderbolt: not working; no support is built, so there is no switch
to turn on.

## What the driver is

`win/usb/obusbc` is a small KMDF function driver for the ACPI nodes
`ACPI\OBUC0001` and `ACPI\OBUC0002`, one per USB-C port. It does not
implement USB. The intended design leaves the xHCI registers to Windows'
own `USBXHCI` driver and has `obusbc` handle the platform-specific glue
around them; nothing in this tree wires the two together yet.

The firmware in this tree does not create the ACPI nodes it binds to, so it
cannot attach as shipped. The core never writes the xHCI register range,
never touches power management or the IOMMU, and bounds every wait. The
Windows layer drops any register access outside the mapped windows and
remembers that it happened. The core is covered by host tests only.

The INF installs a demand-start service in the System class and requires
KMDF 1.33.

## Build and host tests

- **Host tests:** `make -C tests/obusbc_host test`.
- **Windows package:** `tools/win/build-obusbc.sh`, following the
  [overview](index.md#build-sign-and-load). It was not re-run for this
  page; its default build host belongs to the original build machine.

## What works today without this driver

USB devices that work in Windows today do so through passed-through xHCI
nodes (`PNP0D10`, bound by Microsoft's `USBXHCI`), not through this driver.

## Generations

The hardware reality of this stream, per generation:

| Generation | Page |
|---|---|
| M5 Series | [M5 Series](../m5/drivers/usb-c.md) |
