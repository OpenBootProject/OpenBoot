+++
title = "GPU on the M5 Series"
summary = "The GPU of the M5 Series: the G17X core the kernel driver is written for, how the code reaches it, and what is known."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

@generic@

## Hardware on this generation

The GPU of the M5 Pro (T6050) is the Apple G17X family. The kernel-mode core
(`shared/agx` here, and `drivers/gpu/agxkmd/core` in the
[driver repository](https://github.com/OpenBootProject/openboot-windows-drivers)) is written for it: its register map and its
coprocessor protocol headers (`agx_regs.h`, `agx_rtkit.h`). The firmware-image
table in `agx_fwinit.h` has rows for three chip classes; the code marks the
class names as inferred, and states the M5 Pro as chip class 0x18 with its
sub-variant unresolved. The boot-side GPU setup (`openboot/src/kboot_gpu.c`)
knows only chips up to the T6022, an older SoC.

**The published driver is for the 20-core GPU of the M5 Pro only. Do not
install it on a MacBook Pro with M5 Max.** Windows runs there without graphics
acceleration. A newer driver is being worked on and is not published yet.

## How the code reaches it

The core powers the GPU on, sets up its address translation, starts the
coprocessor mailbox and drives command rings, job submission and fences. The
bring-up ladder stops at the first step whose behaviour the project has not
established; those steps are coded as an explicit "unresolved" stop rather than
a guess.

## Firmware and tunables

The firmware-image table in `agx_fwinit.h` maps each chip class to the image tag
of the firmware image that iBoot loads for that chip. The firmware is not in
the repository. The registry value that arms a start is described on the
generic page.

## Status

@status@

The [hardware results](../hardware-results.md#gpu) record one figure for
the kernel-mode driver with the Direct3D 11 user-mode driver on the installed
Windows (driver package 199, 2026-11-28): of Wine's 165 Direct3D 11
conformance tests, 108 pass, 55 fail and 2 crash. Direct3D 12 is not
provided. The display results on the [display page](display.md) cover the
firmware's display path, not these drivers.

## Not verified or unknown

- No published hardware result for `agxdod`, `agxsys` or video decode, and
  none beyond the conformance figure for `agxkmd` and `agxumd`.
- The bring-up ladder contains deliberate "unresolved" stops.
- Whether the other chip classes in the firmware table map to particular SoCs
  of this generation is not established.
