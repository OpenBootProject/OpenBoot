+++
title = "Display on the M5 Series"
summary = "Display output on the M5 Series: the zero-copy path through the display coprocessor, the fallback path, and what the hardware results record."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

@generic@

## Hardware on this generation

The panel is driven through a display coprocessor (DCP) with its own IOMMU. The
boot code finds the coprocessor by a device-tree path taken from a
configuration structure (`openboot/src/dcp.c`) and keeps chip-specific tests in
the display code (`openboot/src/display.c`).

## How the code reaches it

- **Zero-copy path.** The firmware's graphics output can use a framebuffer that
  the display coprocessor scans out directly. The hardware sequence is in
  `openboot/src/dcp_zc.c` with its protocol frames (`dcp_zc_proto.c`) and
  IOMMU table math (`dcp_zc_dart.c`); the image is built with `DCP_ZC=1` to
  include it.
- **Fallback.** The hardware results also record a fallback converter path.
- **In Windows.** `agxdod` takes over the firmware framebuffer and presents by
  CPU copies; it never touches the display coprocessor.

## Firmware and tunables

The display coprocessor runs the machine's own firmware; the boot code speaks
its protocol. No firmware file is supplied by the repository.

## Status

@status@

The published hardware results record:

- the UEFI graphics output in the BGRX8888 format, with the scan-out
  matching the shadow buffer in Windows Setup;
- the zero-copy path through the display coprocessor, with the Windows
  installer visible and colours normal;
- the fallback converter path.

These results are about the firmware's display path. They are not results for
`agxdod`.

## Not verified or unknown

- No published hardware result for `agxdod` or for any Windows display driver.
- An intermittent SError right after `ExitBootServices` on some early
  images is recorded as open in the display results.
- Display-class loading is documented in the source as blanking the panel
  on the test machine.
