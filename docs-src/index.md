+++
title = "OpenBoot"
summary = "What OpenBoot is, who made it, which machines it supports and how it is licensed."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

OpenBoot is open boot firmware and a set of drivers for Apple silicon
machines. It starts a machine without macOS, shows a boot menu, and runs
another operating system on the hardware, with Windows 11 on ARM64 as the
first target. Created by Sasha Kot.

The project is young. It is built for many Apple silicon devices: a
machine is added through a device descriptor, not by editing core code. Today
one machine has been run: the Apple M5 Pro MacBook Pro (T6050). See
[Supported hardware](hardware/index.md) for what works on which device.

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

Questions and bring-up chat happen on [Discord](https://discord.gg/UFf2WC3HTv). Do not share firmware, keys or other vendor files there.

## Supported machines

The machines that have a descriptor are in the
[Device List](hardware/device-list.md), generated from `devices/`. A
machine without a descriptor is reported as unknown. A descriptor has a
tier: `supported` means the project ran OpenBoot on that machine and checked
the descriptor there, `experimental` means the descriptor is accepted and
not verified. The [SoC Codenames](hardware/soc-codenames.md) page maps SoC
identifiers to chip ids and marketing names.

## What has been seen working

Results observed on the M5 Pro (the only device with published results) are
listed by area on the [hardware results](m5/hardware-results.md) page.
At the time of writing they cover: the internal keyboard and trackpad,
a virtual interrupt controller that lets Windows discover its interrupt
hardware, zero-copy graphics output through the display coprocessor,
Windows Preinstallation Environment reaching Setup, and all 16 CPUs of
the guest starting. Host tests do not prove any of this on their own; see
[Hardware facts policy](facts/policy.md) for how a hardware claim is made.

## Where to go next

- [Supported hardware](hardware/index.md): what works on which device.
- [How it works](architecture/overview.md): architecture, boot flow, device model and OBLink; the [Device List](hardware/device-list.md) is under Supported hardware.
- [Drivers](drivers/index.md): the Windows drivers, and the devices each is verified on.
- [For Users](users/index.md): prerequisites and install status.
- [For Developers](start/build.md): build, tests, hardware runs, adding a device and [Help wanted](developers/help-wanted.md).
- [Project](project/about.md): about, glossary, FAQ, legal and licences.

## Licences

Documentation is licensed CC-BY-4.0. Code is licensed GPL-2.0-or-later,
including code snippets inside the documentation. Third-party files keep
their own licences; see [Legal and licences](legal/third-party.md).
