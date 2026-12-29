+++
title = "FAQ"
summary = "Short answers about scope, supported machines, status and licensing, taken from the repository."
status = "draft"
facts_source = "own-code"
last_verified = "n/a"
+++

## Which machines are supported?

The machines with a descriptor are in the [Device List](../hardware/device-list.md).
Two have been run: the MacBook Pro with M5 Pro, which is the main machine of
the project, and the MacBook Pro with M5 Max, which runs Windows without
graphics acceleration. A descriptor for chip id `0x6051` exists and has never
been seen on a real machine. Any
other Mac is unknown to the firmware. See
[Supported hardware](../hardware/index.md).

## Will my Mac be supported?

A machine is added through a descriptor plus the code its hardware needs. A
descriptor alone only makes the code recognise the machine; see
[Adding a device](../devices/add-a-device.md) and
[Help wanted](../developers/help-wanted.md). The project gives no promises
for particular machines.

## Can I play games on it?

Not with what is published today. The published GPU driver is an early one:
Direct3D 11 only, for the M5 Pro only, and it fails a part of the conformance
tests (see [Hardware results](../m5/hardware-results.md#gpu)). Its public
sources do not build on their own yet. A newer driver is
being worked on and is not published yet.

## Does it show the battery and work with an external display?

Windows shows the battery, the charger and the lid on the M5 Pro; see
[Battery, lid and brightness](../drivers/power.md). External displays are
experimental and need special build switches; see
[External displays](../drivers/display-external.md).

## When will it be done?

The project gives no ETAs. The status page of each generation states what is known
today, from the hardware results and from the code.

## Which operating systems can it run?

Windows 11 on ARM64 is the first target and the only guest the tree has
drivers for. See [Drivers](../drivers/index.md).

## Does it need macOS?

Building the image and running the host tests need no Apple hardware. Some
inputs come from the machine's own macOS installation: the trackpad firmware
is never shipped with the project, so the build takes it from your own
machine, or builds without it. See [Prerequisites](../start/prerequisites.md).

## Is it safe to install?

There is no installer and no installation guide; the earlier installer was removed and
[a new design is needed](../developers/installer-findings.md). Installing a custom
boot object changes the boot configuration of the machine; do not install an
image on a machine whose data you cannot lose. See
[For Users](../users/index.md).

## Are the drivers released?

No. Every driver is experimental. Drivers are signed with the project's own
Secure Boot keys, whose public certificates the user enrols, and load with
Secure Boot on; test signing is only the developer bring-up path. See
[Drivers](../drivers/index.md) and [Secure Boot status](../drivers/secure-boot.md).

## How do I debug it?

Over OBLink, a CDC-ACM serial link over plain USB to a second computer. See
[OBLink](../oblink/overview.md) and [Hardware runs](../testing/hw-run-standard.md).

## Where does the hardware information come from?

From the project's own observation and code, never from vendor documents.
See the [hardware facts policy](../facts/policy.md).

## How is it licensed?

Code is GPL-2.0-or-later, documentation CC-BY-4.0. See
[Legal and licences](../legal/third-party.md).
