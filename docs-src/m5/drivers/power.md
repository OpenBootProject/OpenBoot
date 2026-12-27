+++
title = "Battery, lid and brightness on the M5 Series"
summary = "What was seen of the battery, the charger, the lid and the panel brightness in Windows on the M5 Series, and what is not known."
status = "draft"
facts_source = "own-hw"
last_verified = "not verified"
+++

The generic part of this stream (binding, layering, registry values, build, host tests) is described on [Battery, lid and brightness](../../drivers/power.md).

## Hardware on this generation

The battery, the charger and the lid are read from the system management
controller at `/arm-io/smc` in the device tree. The built-in panel belongs to
the display coprocessor (see [Display](display.md)).

## How the code reaches it

- **Battery, charger, lid.** The boot image asks the controller through its
  mailbox, with the same engine that the thermal guard uses.
- **Brightness.** The boot image sends the display coprocessor's own brightness
  command. The range is 2 to 400 nits.

## Firmware and tunables

No firmware file is needed. The build switches are on the generic page.

## Status

Device Mac17,8 (J716s) (descriptor tier supported):

| Feature | State | Evidence and notes |
|---|---|---|
| Battery, charger and lid in Windows | works | [Hardware results, area "Battery, lid and brightness"](../hardware-results.md#battery-lid-and-brightness). Needs an image built with SMC_TELEM=1 and a firmware from the same tree. |
| Panel brightness from Windows | experimental | This tree has the boot image's half only (OB_PANEL_BRIGHTNESS=1). The Windows half is in a newer GPU driver that is not published, so the slider does not work with this tree alone. |

Device Mac17,10 (K116c) (descriptor tier experimental):

| Feature | State | Evidence and notes |
|---|---|---|
| Battery, charger and lid in Windows | - | Not checked on this machine. |
| Panel brightness from Windows | - | - |

Device T6051 on J716s (unverified) (descriptor tier experimental):

| Feature | State | Evidence and notes |
|---|---|---|
| Battery, charger and lid in Windows | - | - |
| Panel brightness from Windows | - | - |

The words are defined in [Status words](../../hardware/status-words.md). The full matrix is on the [status page](../status.md).

On the M5 Pro the installed Windows showed the battery percentage and followed
the charger and the lid (2026-12-26). The brightness was set to 10, 50 and 100
percent from Windows with a newer GPU driver that is not in this tree.

## Not verified or unknown

- The capacity in mWh and mAh: the byte order of these controller values has not
  been confirmed. The percentage does not depend on it.
- Sleep and hibernation when the lid closes or the battery runs low.
- The battery tables on the M5 Max.
