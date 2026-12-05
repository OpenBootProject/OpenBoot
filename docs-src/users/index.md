+++
title = "For Users"
summary = "What a user of OpenBoot needs today: the status of installation, and where the information lives."
status = "draft"
facts_source = "own-code"
last_verified = "n/a"
+++

OpenBoot is not released and has no installer. This section is a stub: a
user guide has not been written yet.

## What exists today

- [Prerequisites](../start/prerequisites.md): the hardware and software
  needed to build the image and to run it on a machine.
- [Boot menu and settings](../boot/menu-and-settings.md): what the boot menu
  offers and which settings persist.
- [Supported hardware](../hardware/index.md): what works on which
  device, so you can judge whether your machine is covered.
- [Device List](../hardware/device-list.md): the machines that have a
  descriptor.

## Installation: no installer yet

The earlier installer was removed on 2026-12-05: its core design, a hollow
stub macOS volume group, does not boot on macOS 26 and later. What was
learned, and the direction that is expected to work, is on the page
[Installer findings](../developers/installer-findings.md). A new installer needs
a new design; the open GitHub issue "Installer: needs a new design for macOS 26+
(hollow stub does not boot)" tracks it.

## What is not documented yet

- Installing OpenBoot as the boot object of a machine. Installing a custom
  boot object changes the boot configuration of the machine; do not do it
  on a machine whose data you cannot lose.
- Installing Windows on a machine with OpenBoot.
- Installing the Windows drivers. The [Drivers](../drivers/index.md) pages
  describe the test-signed contributor path only.
- Updating and removing OpenBoot.

If you need one of these, the [FAQ](../project/faq.md) says where the
project stands, and [Help wanted](../developers/help-wanted.md) lists the
open work.
