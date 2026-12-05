# Trackpad firmware

The built-in trackpad of the supported machine needs a firmware image loaded into its
coprocessor at boot. That firmware belongs to the vendor: OpenBoot does not contain it,
and this repository never will.

## What is published

- `tools/ui_mtp_mtfw.py` parses the firmware bundle that macOS ships on the machine
  (the multitouch image) and prints its structure.
- `tools/ui/gen_mtfw_blob.py` turns that bundle into the C source of the load image that
  `openboot/Makefile` links into the boot image (`build/ui_mtfw_blob.c`, git-ignored).

Both tools read the firmware from a file you supply (`MTFW_PLIST=<path>` for the build).
Nothing in the repository is derived from the firmware's contents.

## Building without the firmware

`make MTFW_NONE=1` links an empty stub instead. The image then boots and works, but the
built-in trackpad stays inactive until the firmware is supplied; an external keyboard and
mouse are not affected.

## Planned: pull it from your own machine

A future OpenBoot installer (none exists yet) would fetch the firmware bundle from the macOS volume of the
machine it is installing on, generate the load image there, and store it with the
installed boot image. The firmware then never travels with the OpenBoot download, and each
machine uses the firmware that matches its own macOS version.
