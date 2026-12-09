+++
title = "External displays driver"
summary = "How the guest gets pictures on external displays behind a Thunderbolt dock: the EL2 display service, the zero-copy flip route, the EDID the sink supplies, and the registry switches."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

Maturity: **experimental**. The hardware, the way the code reaches it and the
results are on the page of each generation; the table at the end links them.
This stream is separate from the [display driver](display.md), which covers the
internal panel and the firmware framebuffer.

## What the stream is

External displays are scanned out by display coprocessor pipes that the
operating system has no model for. The design therefore has two halves:

- **EL2 service (`dcpx`).** The boot object attaches the external display
  pipes, runs a mode machine for each display, and executes map, unmap, show
  and gate requests for the guest. It is built only with `OB_DCPX=1`
  (default off, refused in a release image).
- **Guest driver.** `win/gpu/agxkmd` (`wddm/agx_wext.c`) exposes the external
  displays to Windows as video present sources. Each frame goes to the display
  by one of two routes: the **zero-copy** route, where the display scans the
  buffer Windows rendered into, or the **copy** route, where every frame is
  copied into a buffer the service owns.

## EDID

The service reads the real EDID of the sink from the display coprocessor and
hands it to Windows, so Windows sees the monitor's own identity and mode list.
Two edits are made first: the tiled-topology block is dropped, and the serial
number is replaced. `OB_DCPX_EDID` (default 1 when `OB_DCPX=1`; 0 switches it
off) controls this.

## Registry values

| Value | Default | Meaning |
|---|---|---|
| `DisplayExt` | 0 | 1 enables the external displays in the guest driver. |
| `DisplayExtCopy` | 0 | 1 forces the copy route for every frame. |
| `DisplayExtHzMax` | 60 | Refresh rates above it are not offered for the external displays. |

## Limits

Only a 60 Hz mode with 8 bits per colour channel, RGB, SDR is supported. A
higher refresh rate, more bits per channel and HDR are not built. Details and
the evidence are on the generation page.

## Generations

The hardware reality of this stream, per generation:

| Generation | Page |
|---|---|
| M5 Series | [M5 Series](../m5/drivers/display-external.md) |
