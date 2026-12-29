+++
title = "OpenBoot"
summary = "What OpenBoot is, who made it, which machines it supports and how it is licensed."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

OpenBoot starts a Mac with Apple silicon without macOS, shows a boot menu, and
runs another operating system on the real hardware. Windows 11 on ARM64 is the
first target. Created by Sasha Kot.

The project is young and is made for developers. There is no installer yet, so
you cannot simply download it and use it. You can read how it works, build it
and run its tests on any Linux computer.

## How a start goes

1. Apple's own boot firmware loads the OpenBoot image instead of macOS.
2. OpenBoot takes over the hardware, shows the [boot menu](boot/menu-and-settings.md)
   and starts a standard UEFI firmware.
3. The UEFI firmware starts Windows, as on an ordinary PC.
4. OpenBoot stays in the background at the hypervisor level of the processor
   (EL2). It gives Windows the things a PC has and a Mac has not, such as a
   standard interrupt controller.
5. Windows drives most of the hardware itself, with the project's
   [drivers](drivers/index.md).

Unknown word? See the [glossary](start/glossary.md).

## What works today

Two machines have been run, one of each: the MacBook Pro with M5 Pro and the
MacBook Pro with M5 Max.

| Part | M5 Pro | M5 Max |
|---|---|---|
| Boot, menu, Windows 11 from the internal disk | yes | yes |
| Secure Boot with the project's own keys | yes | yes |
| Keyboard and trackpad | yes | yes |
| Wi-Fi | experimental | experimental |
| Bluetooth | experimental | the radio starts, pairing not tested |
| Battery, charger and lid in Windows | yes | not checked |
| Graphics acceleration | experimental, Direct3D 11 only | no |
| External displays | experimental | no |

The [status page](m5/status.md) has every part with its notes, and
[Hardware results](m5/hardware-results.md) lists what was observed and when. A
passing test on a computer does not prove that a Mac behaves the same; the
[hardware facts policy](facts/policy.md) says how a hardware claim is made.

## New on 27 December 2026

- The [MacBook Pro M5 Max](m5/devices/t6050-k116c.md) boots and runs Windows 11.
  It has no graphics acceleration yet: do not install the published GPU
  driver on it.
- Windows shows the [battery, the charger and the lid](drivers/power.md).
- One [external display](drivers/display-external.md) ran at 3840x2160 and
  120 Hz, and a pulled cable can be put back.
- The [Wi-Fi driver](drivers/wifi.md) goes on after a refused connection and has
  new steps to bring back a lost link. The steps have run only in a simulation.

## What is not here yet

- **The newer GPU driver.** The published driver is older and does not
  build from the public sources yet. The newer one also
  holds the Windows side of the brightness control and the 120 Hz support for
  external displays.
- **Direct output**, where a game's picture goes to the panel without a copy. It
  has run only as a lab trial and is not in the tree.
- **An installer**, Direct3D 12, HDR and 5K at 120 Hz.

## What the project contains

- A boot image that runs at the highest exception level the machine
  offers to boot software (EL2). It contains the boot menu, the debug
  monitor and the code that starts and supervises a guest operating
  system. See the [architecture overview](architecture/overview.md).
- A UEFI firmware built on EDK II, which the boot image starts and which
  gives the guest standard UEFI services.
- Device descriptors that tell the code which machine it runs on.
- Windows drivers for hardware that Windows has no driver for on Apple
  Silicon. See [Drivers](drivers/index.md) for their status pages.
- Host tools: a debug link daemon, test harnesses and generators.

## Community

The project website is [openboot.app](https://openboot.app/).

Questions and bring-up chat happen on [Discord](https://discord.gg/UFf2WC3HTv). Do not share firmware, keys or other vendor files there.

## Supported machines

The machines that have a descriptor are in the
[Device List](hardware/device-list.md), generated from `devices/`. A
machine without a descriptor is reported as unknown. A descriptor has a
tier: `supported` means the project ran OpenBoot on that machine and checked
the descriptor there, `experimental` means the descriptor is accepted and
not fully checked. The [SoC Codenames](hardware/soc-codenames.md) page maps SoC
identifiers to chip ids and marketing names.

## Where to go next

- [Supported hardware](hardware/index.md): what works on which device.
- [How it works](architecture/overview.md): architecture, boot flow, device model and OBLink; the [Device List](hardware/device-list.md) is under Supported hardware.
- [Drivers](drivers/index.md): the Windows drivers, one page each.
- [For Users](users/index.md): prerequisites and install status.
- [For Developers](start/build.md): build, tests, hardware runs, adding a device and [Help wanted](developers/help-wanted.md).
- [Project](project/about.md): about, glossary, FAQ, legal and licences.

## Licences

Documentation is licensed CC-BY-4.0. Code is licensed GPL-2.0-or-later,
including code snippets inside the documentation. Third-party files keep
their own licences; see [Legal and licences](legal/third-party.md).
