+++
title = "About OpenBoot"
summary = "What the project is, who made it, how it is licensed and how this documentation is organised."
status = "draft"
facts_source = "own-code"
last_verified = "n/a"
+++

OpenBoot is open boot firmware and a set of drivers for Apple silicon
machines. It starts a machine without macOS, shows a boot menu and runs
another operating system, with Windows 11 on ARM64 as the first target.
Created by Sasha Kot, with contributors.

## Goals

- Support many Apple silicon devices through device descriptors rather than
  per-device forks of the core code.
- Give the guest the real hardware wherever possible, with drivers, and
  emulate only what the guest cannot do without (see the
  [architecture](../architecture/overview.md)).
- Publish only facts the project observed or wrote itself (see the
  [hardware facts policy](../facts/policy.md)).

## How the documentation is organised

| Section | Holds |
|---|---|
| [Supported hardware](../hardware/index.md) | which generations and devices exist, and the words used for status |
| Apple M5 series | everything that is a fact about the hardware of that generation: blocks, boot, power, one page per driver stream, one page per device |
| How it works | mechanisms that hold for every generation: architecture, boot flow, device model, OBLink |
| [Drivers](../drivers/index.md) | the driver architecture and one thin generic page per stream |
| [For Users](../users/index.md) | prerequisites and install status |
| [For Developers](../start/build.md) | build, tests, hardware runs, adding a device or a generation |
| Project | this page, the facts policy, the glossary, the FAQ, legal |

Facts about the hardware of one generation appear only in that generation's
section, in [Supported hardware](../hardware/index.md), the home page, the FAQ
and the glossary. A generic page does not name a SoC, a board or a model.

## Licences

Documentation is CC-BY-4.0 and code is GPL-2.0-or-later. See
[Legal and licences](../legal/third-party.md).
