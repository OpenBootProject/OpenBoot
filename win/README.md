<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- SPDX-FileCopyrightText: 2026 Sasha Kot -->
# win: Windows drivers and test programs

`win/` holds one directory per Windows driver package, and `win/apps/` holds the probe, bench and test
programs that run on Windows. Where a driver has a portable, OS-free core it lives in `win/<drv>/core/`.
Some cores are compiled by other parts of the tree as well: `openboot/src/agxcore` wraps `win/agxkmd/core`
for EL2, `win/agxkmd/core` is also a header include path of the EL2 debug core, `win/obhid/core/obhid_dbg_page.h` is the shared page
definition used by the EL2 input path, and `uefi/OpenBootPkg` (OpenBootAnsDxe) compiles `win/obans/core`.

## Drivers

| Directory | INF files | Hardware ids (from the INFs) | Written for | Core also compiled by | Host tests | For another SoC |
|---|---|---|---|---|---|---|
| `agxkmd` | `agxkmd.inf`, `agxkmd-umd.inf`, `agxkmd-umd-4slot.inf`, `agxkmd-umd-11on12.inf`, `agxkmd-umd-d3d11.inf`, `dod/agxdod.inf`, `sys/agxsys.inf` | `ACPI\OBG0001` (all except agxdod), `ACPI\OBD0001` (`dod/agxdod.inf`) | GPU generation G17 (G17X, M5 Pro) and the display node | EL2 boot object (`openboot/src/agxcore`) | `tests/agxkmd_host` | new directory `win/agxkmd-<gpu-token>/` for another GPU generation |
| `agxumd` | none of its own; the user-mode driver is registered by the `agxkmd-umd*.inf` files | none | GPU generation G17, user-mode side of `agxkmd` (uses `win/agxkmd/core`) | none | `tests/agxumd_host` | new directory `win/agxumd-<gpu-token>/` |
| `obans` | `obans.inf` | `ACPI\OBNV0001` | the OpenBoot vANS register window that EL2 shows in place of the Apple ANS controller | UEFI (`OpenBootAnsDxe` compiles `core/`) | `tests/obans_host` | same driver; a variant inside `core/` if the programming model differs |
| `obhid` | `obhid.inf` | `ACPI\OBHD0001` | the OpenBoot HID node | EL2 debug core includes `core/obhid_dbg_page.h` | `tests/obhid_host` | same driver; a variant inside `core/` if the programming model differs |
| `obusbc` | `obusbc.inf` | `ACPI\OBUC0001`, `ACPI\OBUC0002` | the OpenBoot USB-C nodes (dwc3 and ATC glue) | none | `tests/obusbc_host` | same driver; a variant inside `core/` if the programming model differs |
| `obwlan` | `obwlan.inf` | `PCI\VEN_106B&DEV_1902` | the Apple N1 Wi-Fi function (see `openboot/src/wlan_boot.h`) | none | `tests/obwlan_host` | new directory per radio chip, `win/obwlan-<chip>/` |
| `obbt` | `obbt.inf` | `PCI\VEN_106B&DEV_1903` | the Apple N1 Bluetooth function (see `openboot/src/wlan_boot.h`) | none | `tests/obbt_host` | new directory per radio chip, `win/obbt-<chip>/` |
| `kdcom-samsung` | `kdcom_samsung.inf` | none (a kernel-debug transport, not a PnP device) | kernel-debug transport over the Samsung-style UART; an untested skeleton | none | none | a new directory for another UART |

## Rules

- A different chip or GPU generation gets its own driver directory, named function plus hardware token
  (the ADT compatible token or the PCI device). It never gets a second INF inside the M5 directory.
- Existing directory names, INF names, `.sys` names, service names and hardware ids are frozen: installed
  systems and the signing policy depend on them.
- The ACPI ids (`OBG0001`, `OBD0001`, `OBNV0001`, `OBHD0001`, `OBUC0001`, `OBUC0002`) are OpenBoot's own
  ids, emitted by OpenBootAcpiDxe. They are not Apple ids. The registry, with the emitting file and the
  condition for each id, is `docs-src/drivers/acpi-ids.md`.

## Frozen milestone names

These names use the project's milestone numbers M1 and M2, not the Apple M1 and M2 chips, and are not renamed:

- `win/agxkmd/build-agxkmd-m1.cmd`
- `win/agxumd/agxumd_m2*`
- `win/agxumd/m2/`

## win/apps

Probe, bench and test programs for Windows ARM64 and x64. Each program is built by the `build.cmd` (on the
Windows build machine) or `build.sh` in its own directory; where a directory has a `README.md`, read that first.

| Group | Programs |
|---|---|
| D3D11 scene suites | `d3d11scenes` (see its README), `d2dtext`, `msblend`, `copysizes` |
| D3D12 | `d3d12tri` (`build.cmd`, `build-scenes.cmd`, `scenes.sh`) |
| Present and display path | `presentsmoke`, `dwmprobe`, `kmtflip`, `ptrpass`, `hoverpass`, `twodev`, `shorder`, `atlasshared` |
| Render-target, depth and texture probes | `rtvprobe`, `zfprobe`, `zprobe`, `tex3dmip` |
| Compute probes | `cbraceprobe`, `cssortprobe` |
| Video | `vidprobe`, `vdec12` |
| CPU memory model | `tso` (see its README) |
