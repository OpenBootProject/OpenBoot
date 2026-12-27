+++
title = "Battery, lid and brightness on the M5 Series"
summary = "What was seen of the battery, the charger, the lid and the panel brightness in Windows on the M5 Series, and what is not known."
status = "draft"
facts_source = "own-hw"
last_verified = "not verified"
+++

@generic@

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

@status@

On the M5 Pro the installed Windows showed the battery percentage and followed
the charger and the lid (2026-12-26). The brightness was set to 10, 50 and 100
percent from Windows with a newer GPU driver that is not in this tree.

## Not verified or unknown

- The capacity in mWh and mAh: the byte order of these controller values has not
  been confirmed. The percentage does not depend on it.
- Sleep and hibernation when the lid closes or the battery runs low.
- The battery tables on the M5 Max.
