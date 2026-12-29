<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- SPDX-FileCopyrightText: 2026 Sasha Kot -->
# win: kernel-debug transport

The Windows drivers, the graphics driver included, and the Windows test programs are in
[openboot-windows-drivers](https://github.com/OpenBootProject/openboot-windows-drivers). The code they share with the boot object
or the firmware is in `shared/` (see `shared/README.md`). The ACPI ids OpenBoot gives its devices are listed in
`docs-src/drivers/acpi-ids.md`.

| Directory | INF file | Hardware ids | What it is |
|---|---|---|---|
| `debug/kdcom-samsung` | `kdcom_samsung.inf` | none (a kernel-debug transport, not a PnP device) | kernel-debug transport over the Samsung-style UART; an untested skeleton, without host tests |

Another UART gets its own directory under `debug/`.
