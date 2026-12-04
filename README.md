<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/logo/svg/lockup-dark.svg">
  <img src="assets/logo/svg/lockup-light.svg" alt="OpenBoot" width="420">
</picture>

**An open boot stack for Apple Silicon: bootloader, UEFI and Windows 11 ARM64 drivers.**

![Code: GPL-2.0-or-later](https://img.shields.io/badge/code-GPL--2.0--or--later-3a3f47)
![Docs: CC-BY-4.0](https://img.shields.io/badge/docs-CC--BY--4.0-3a3f47)
![Status: bring-up](https://img.shields.io/badge/status-bring--up-e0a030)
![Target: Apple M5 Pro](https://img.shields.io/badge/target-Apple%20M5%20Pro-3a3f47)
[![Documentation](docs-src/assets/badges/documentation.svg)](https://openbootproject.github.io/OpenBoot/)
[![Discord](https://img.shields.io/badge/chat-Discord-3a3f47)](https://discord.gg/UFf2WC3HTv)

</div>

OpenBoot is an independent ARM64 bootloader and hardware-interoperability
project for Apple Silicon. A small supervisor at EL2 owns the hardware, a
standard UEFI environment runs on top of it, and drivers written for the
purpose let Windows 11 ARM64 run natively. It is built from observed hardware
behaviour, not from vendor sources. The current target is the MacBook Pro M5 Pro
(Mac17,8 / J716s / T6050).

<table align="center"><tr>
<td align="center"><img src="docs-src/assets/screenshots/menu.png" width="320" alt="The OpenBoot boot menu"><br><sub>OpenBoot menu</sub></td>
<td align="center"><img src="docs-src/assets/screenshots/windows.png" width="320" alt="Windows 11 ARM64 running on the MacBook Pro M5 Pro"><br><sub>Windows 11 ARM64 on the MacBook Pro M5 Pro</sub></td>
</tr></table>

## Status

This is bring-up code for one machine, and it moves quickly. Documentation pages are drafts until marked otherwise.

| State | What |
|---|---|
| Works today (M5 Pro only) | The OpenBoot boot object and its UI; the OBLink debug link; native Windows 11 ARM64 from the internal disk with the project's drivers in development builds |
| Experimental | GPU driver (Direct3D 11 only), Wi-Fi and Bluetooth, USB-C and Thunderbolt, installer, driver signing chain |
| Not yet | Other Macs (an unknown machine is reported as such; an analysis mode inspects it but boots nothing), Direct3D 12, a finished installer |

## What is in the box

| Part | What it does | Docs |
|---|---|---|
| Bootloader | Boot object with an EL2 supervisor, framebuffer UI, boot menu and settings | [Boot flow](docs-src/boot/overview.md), [notes](docs-src/boot/implementation-notes.md) |
| UEFI | EDK II based firmware (OpenBootPkg) with storage, xHCI and USB mass storage | [Architecture](docs-src/architecture/overview.md) |
| OBLink | Plain-USB debug link: console, monitor, image push | [OBLink](docs-src/oblink/overview.md) |
| Windows drivers | Input, storage (NVMe), USB-C, GPU (D3D11), Wi-Fi, Bluetooth | [Drivers](docs-src/drivers/index.md) |
| Installer | Stub-based installer, in progress | [Prerequisites](docs-src/start/prerequisites.md) |

## Quick start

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
| `win/` | Windows driver sources (input, GPU, storage, Wi-Fi, Bluetooth, USB) and build scripts |
| `devices/` | Device descriptors (one TOML per SoC and board) and the quirks table |
| `tests/` | Host test suites (about 19: debug core, OBLink, hw-run, UI, docs, drivers, installer) |
| `tools/` | Build, imaging, hardware-control and debugging utilities |
| `examples/` | Small platform examples |
| `docs-src/` | Documentation sources, built into HTML by `tools/docs` |
| `docs/` | Architecture, provenance and project notes |
| `assets/` | Logo and brand files |

Generated images, device firmware, research artifacts and local work logs are not tracked.

## Community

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

**No firmware or vendor code is shipped.** The build takes device firmware from your own machine; the installer, in progress and not released, is planned to extract it at install time. Firmware is never redistributed.
