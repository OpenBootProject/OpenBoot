<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/logo/svg/lockup-dark.svg">
  <img src="assets/logo/svg/lockup-light.svg" alt="OpenBoot" width="420">
</picture>

**An open boot stack for Apple Silicon: bootloader, UEFI and Windows 11 ARM64 drivers.**

![Code: GPL-2.0-or-later](https://img.shields.io/badge/code-GPL--2.0--or--later-3a3f47)
![Docs: CC-BY-4.0](https://img.shields.io/badge/docs-CC--BY--4.0-3a3f47)
![Status: bring-up](https://img.shields.io/badge/status-bring--up-e0a030)
![Target: Apple M5 Pro and M5 Max](https://img.shields.io/badge/target-Apple%20M5%20Pro%20%7C%20M5%20Max-3a3f47)
[![Website](https://img.shields.io/badge/web-openboot.app-3a3f47)](https://openboot.app/)
[![Documentation](docs-src/assets/badges/documentation.svg)](https://openbootproject.github.io/OpenBoot/)
[![Discord](https://img.shields.io/badge/chat-Discord-3a3f47)](https://discord.gg/UFf2WC3HTv)

</div>

OpenBoot starts a Mac with Apple Silicon without macOS and runs Windows 11
ARM64 on the real hardware. It has three parts: a small boot program that owns
the hardware (it runs at EL2, the hypervisor level of the processor), a standard
UEFI firmware on top of it, and Windows drivers for the hardware that Windows
does not know. It is built from observed hardware behaviour, not from vendor
sources.

It has been run on two laptops: the MacBook Pro with M5 Pro (Mac17,8 / J716s)
and the MacBook Pro with M5 Max (Mac17,10 / K116c).

<table align="center"><tr>
<td align="center"><img src="docs-src/assets/screenshots/menu.png" width="320" alt="The OpenBoot boot menu"><br><sub>OpenBoot menu</sub></td>
<td align="center"><img src="docs-src/assets/screenshots/windows.png" width="320" alt="Windows 11 ARM64 running on the MacBook Pro M5 Pro"><br><sub>Windows 11 ARM64 on the MacBook Pro M5 Pro</sub></td>
</tr></table>

## Status

This is a project for developers. There is no installer and no ready-made
download, and a mistake can cost you the data on the disk. Everything below was
seen on one machine of each kind.

| Part | MacBook Pro M5 Pro | MacBook Pro M5 Max |
|---|---|---|
| Boot from the internal disk, boot menu | yes | yes |
| Windows 11 ARM64 from the internal disk | yes | yes |
| Secure Boot with the project's own keys | yes | yes |
| Keyboard and trackpad | yes | yes |
| Wi-Fi | experimental | experimental |
| Bluetooth | experimental | the radio starts, pairing not tested |
| Battery, charger and lid in Windows | yes | not checked |
| Graphics acceleration | experimental, Direct3D 11 only | no: do not install the published GPU driver |
| External displays | experimental | no |
| Panel brightness from Windows | boot program only, see below | no |

"Experimental" means that the code is here and has run, but it is unfinished or
little tested. The full list, with notes, is on the
[status page](docs-src/m5/status.md), and what was observed is on the
[hardware results](docs-src/m5/hardware-results.md) page.

### New in the update of 27 December 2026

- **Second machine.** The MacBook Pro M5 Max boots OpenBoot and runs Windows 11, without graphics acceleration.
- **Battery, charger and lid.** Windows shows the battery percentage and notices the charger and the lid.
- **External displays.** One display ran at 3840x2160 and 120 Hz, and a pulled cable can be put back without a restart.
- **Wi-Fi.** The driver goes on with another access point when one refuses, and has new steps to bring back a lost link. Those steps have run only in a simulation so far.

### Not here yet

- **The newer GPU driver.** The one in [openboot-windows-drivers](https://github.com/OpenBootProject/openboot-windows-drivers)
  is older and does not build from the public sources yet. The Windows side of the brightness control and of the lid with an
  external display is in the newer driver, and so is the driver that ran the display at 120 Hz.
- **Direct output** (a game's picture goes to the panel without a copy). It has run only as a lab trial and is not in this tree.
- An installer, Direct3D 12, HDR, 5K at 120 Hz, and Macs other than the two above.

## What is in the box

| Part | What it does | Docs |
|---|---|---|
| Bootloader | The boot object: takes over from Apple's firmware, shows the menu, starts Windows and supervises it from EL2 | [Boot flow](docs-src/boot/overview.md), [notes](docs-src/boot/implementation-notes.md) |
| UEFI | EDK II based firmware (OpenBootPkg): storage, USB and the ACPI tables that describe the machine to Windows | [Architecture](docs-src/architecture/overview.md) |
| OBLink | Plain-USB debug link: console, monitor, image push | [OBLink](docs-src/oblink/overview.md) |
| Windows drivers | Keyboard and trackpad, storage (NVMe), USB-C and Thunderbolt, GPU (Direct3D 11), Wi-Fi, Bluetooth | [Drivers](docs-src/drivers/index.md) |
| Installer | None yet; help wanted | [Installer findings](docs-src/developers/installer-findings.md) |

## Quick start

You can build everything and run the tests on a Linux computer, without a Mac.
New here? Read [the home page of the documentation](docs-src/index.md) first, then [Build](docs-src/start/build.md).

Documentation (HTML into `site/`):

```sh
python3 -m venv .venv-docs
.venv-docs/bin/pip install --only-binary :all: --require-hashes -r tools/docs/requirements.txt
.venv-docs/bin/python3 -I tools/docs/build.py --src docs-src --out site
```

Firmware. You need Clang/LLD with AArch64 support, Cargo with the `aarch64-unknown-none-softfloat`
target, `make`, and Python 3 with CairoSVG, Pillow, fonttools and pytest in the first `python3` on `PATH`
(see [`CONTRIBUTING.md`](CONTRIBUTING.md)):

```sh
python3 -m venv ~/venv-openboot && ~/venv-openboot/bin/pip install cairosvg pillow fonttools pytest
export PATH=~/venv-openboot/bin:$PATH
rustup target add aarch64-unknown-none-softfloat
make -C openboot -j"$(nproc)" USE_CLANG=1 MTFW_NONE=1 build/openboot.bin
```

The output is `openboot/build/openboot.bin`. `MTFW_NONE=1` builds without the trackpad firmware, so no
firmware file is needed. `openboot/version.sh` embeds `git describe`; rebuild after the final commit.
`CHAINLOADING=1` additionally enables loading a chainload image from NVMe.

Host tests (they exercise production code with bounded fake devices and do not prove operation on hardware):

```sh
python3 -m pytest -q tests/ui_host
python3 efi/tests/test_xhci.py
python3 efi/tests/test_usb_msc.py
```

The filesystem and boot-media tests need extra tools; see [Build](docs-src/start/build.md) and [Host tests](docs-src/testing/host-tests.md).

## Repository layout

| Path | Purpose |
|---|---|
| `openboot/` | Bootloader build system, C/assembly/Rust sources and assets |
| `efi/` | UEFI application, protocols and host-side tests |
| `uefi/` | EDK II based firmware (OpenBootPkg), its host tests and notes |
| `shared/` | Code compiled both by the firmware or boot object and by a Windows driver |
| `win/` | A kernel-debug transport for Windows. The Windows drivers are in [openboot-windows-drivers](https://github.com/OpenBootProject/openboot-windows-drivers) |
| `devices/` | Device descriptors (one TOML per SoC and board) and the quirks table |
| `tests/` | Host test suites (about 19: debug core, OBLink, hw-run, UI, docs, drivers) |
| `tools/` | Build, imaging, hardware-control and debugging utilities |
| `examples/` | Small platform examples |
| `docs-src/` | Documentation sources, built into HTML by `tools/docs` |
| `docs/` | Architecture, provenance and project notes |
| `assets/` | Logo and brand files |

Generated images, device firmware, research artifacts and local work logs are not tracked.

## Community

Website, with guides to running Windows on a Mac: **[openboot.app](https://openboot.app/)**.

Questions and bring-up chat: [Discord](https://discord.gg/UFf2WC3HTv). Please do not share firmware, keys or other vendor files there or anywhere else.

If you would like to support the work, see [Support the project](docs-src/project/support.md).

## Documentation and contributing

Read the documentation at **[openbootproject.github.io/OpenBoot/](https://openbootproject.github.io/OpenBoot/)**, build the site locally (see Quick start) or start at [`docs-src/index.md`](docs-src/index.md); the builder is described in `tools/docs/CONTRACT.md`.
See [CONTRIBUTING.md](CONTRIBUTING.md) (sign-off under the DCO), [RULES.md](RULES.md), [SECURITY.md](SECURITY.md), the [Code of Conduct](CODE_OF_CONDUCT.md) and
[Help wanted](docs-src/developers/help-wanted.md).

## Vibe coding is welcome, with responsibility

Contributions written with AI coding tools are welcome. You must understand, review and be
able to explain every line you send, and test it: this is firmware, and a wrong change can
corrupt a disk or leave a Mac needing a restore. Changes that touch hardware are tested on
real hardware or clearly marked untested. If you are new to low-level code, start with
documentation, bug reports with logs, hardware reports and testing, not with boot, EL2,
storage, GPU or driver code. The policy is
[AI-assisted contributions](docs-src/contributing/ai-assisted.md); the instructions the tools
read are in [`AGENTS.md`](AGENTS.md).

## Licence and credits

Code is GPL-2.0-or-later, documentation CC-BY-4.0; each file carries its own notice and
[`NOTICE`](NOTICE) lists the details. Created by Sasha Kot. OpenBoot builds on ideas and code from
m1n1 and the Asahi Linux project, uses EDK II, and uses Microsoft public trust data; see
[`NOTICE`](NOTICE) and [`docs/upstream.md`](docs/upstream.md).

**No firmware or vendor code is shipped.** The build takes device firmware from your own machine; an installer, not yet written, is planned to extract it at install time. Firmware is never redistributed.
