+++
title = "Display on the M5 Series"
summary = "Display output on the M5 Series: the zero-copy path through the display coprocessor, the fallback path, and what the hardware results record."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

The generic part of this stream (binding, layering, registry values, build, host tests) is described on [Display driver](../../drivers/display.md).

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

Device Mac17,8 (J716s) (descriptor tier supported):

| Feature | State | Evidence and notes |
|---|---|---|
| Display output (through the display coprocessor) | works | [Hardware results, area "Display"](../hardware-results.md#display). Zero-copy UEFI graphics output. It needs a build with DCP_ZC=1; the default image does not link it, and zc=0 at launch selects the converter fallback. Whether DCP_ZC_MODE120 (default 0) was set in the evidence run is not recorded. The guest's own GPU driver is a separate row. |

Device Mac17,10 (K116c) (descriptor tier experimental):

| Feature | State | Evidence and notes |
|---|---|---|
| Display output (through the display coprocessor) | experimental | The panel is 3472x2266. Without acceleration: the GPU driver of this tree does not support the 40-core GPU. |

Device T6051 on J716s (unverified) (descriptor tier experimental):

| Feature | State | Evidence and notes |
|---|---|---|
| Display output (through the display coprocessor) | - | - |

The words are defined in [Status words](../../hardware/status-words.md). The full matrix is on the [status page](../status.md).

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
