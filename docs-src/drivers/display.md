+++
title = "Display driver"
summary = "How the guest gets a picture: the firmware framebuffer and the display-only Windows miniport, as the operating system sees them."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

Maturity: **experimental**. The hardware, the way the code reaches it and the
results are on the page of each generation; the table at the end links them.

## Two sources of a picture

- **Firmware framebuffer.** The UEFI firmware offers a graphics output
  protocol to the boot manager and the Windows loader. How the pixels reach the
  panel is generation specific and is described on the generation pages.
- **Windows display-only miniport.** `agxdod` (`drivers/gpu/agxkmd/dod` in the driver repository), bound to the
  ACPI node `ACPI\OBD0001`, takes over the firmware framebuffer and presents by
  CPU copies. It never touches the display coprocessor. It is built together
  with the other GPU drivers; see [GPU](gpu.md).

The render driver `agxkmd` is a separate Display-class driver on another ACPI
node (`ACPI\OBG0001`). A comment in the `agxsys` source states that on the test
machine loading a Display-class driver blanked the panel; that is why a
plain WDM variant of the GPU core exists.

## Generations

The hardware reality of this stream, per generation:

| Generation | Page |
|---|---|
| M5 Series | [M5 Series](../m5/drivers/display.md) |
