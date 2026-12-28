<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- SPDX-FileCopyrightText: 2026 Sasha Kot -->
# win: Windows drivers and test programs

`win/` holds the Windows driver packages, grouped by function, and `win/apps/` holds the probe, bench and test
programs that run on Windows. A driver package is `win/<group>/<driver>/`; the groups are `network`, `gpu`, `input`,
`usb`, `storage` and `debug`. Where a driver has a portable, OS-free core it lives in `win/<group>/<driver>/core/`,
or in `shared/<driver>/` when the firmware or the boot object compiles it too (see `shared/README.md`).
Some cores are compiled by other parts of the tree as well: `openboot/src/agxcore` wraps `win/gpu/agxkmd/core`
for EL2, `win/gpu/agxkmd/core` is also a header include path of the EL2 debug core, `shared/obhid/obhid_dbg_page.h` is the shared page
definition used by the EL2 input path, and `uefi/OpenBootPkg` (OpenBootAnsDxe) compiles `shared/obans`.

## Drivers

| Directory (under `win/`) | INF files | Hardware ids (from the INFs) | Written for | Core also compiled by | Host tests | For another SoC |
|---|---|---|---|---|---|---|
| `gpu/agxkmd` | `agxkmd.inf`, `agxkmd-umd.inf`, `agxkmd-umd-4slot.inf`, `agxkmd-umd-11on12.inf`, `agxkmd-umd-d3d11.inf`, `dod/agxdod.inf`, `sys/agxsys.inf` | `ACPI\OBG0001` (all except agxdod), `ACPI\OBD0001` (`dod/agxdod.inf`) | GPU generation G17 (G17X, M5 Pro) and the display node | EL2 boot object (`openboot/src/agxcore`) | `tests/agxkmd_host` | new directory `win/gpu/agxkmd-<gpu-token>/` for another GPU generation |
| `gpu/agxumd` | none of its own; the user-mode driver is registered by the `agxkmd-umd*.inf` files | none | GPU generation G17, user-mode side of `agxkmd` (uses `win/gpu/agxkmd/core`) | none | `tests/agxumd_host` | new directory `win/gpu/agxumd-<gpu-token>/` |
| `storage/obans` | `obans.inf` | `ACPI\OBNV0001` | the OpenBoot vANS register window that EL2 shows in place of the Apple ANS controller | UEFI (`OpenBootAnsDxe` compiles `shared/obans`) | `tests/obans_host` | same driver; a variant inside `core/` if the programming model differs |
| `input/obhid` | `obhid.inf` | `ACPI\OBHD0001` | the OpenBoot HID node | EL2 debug core includes `shared/obhid/obhid_dbg_page.h` | `tests/obhid_host` | same driver; a variant inside `core/` if the programming model differs |
| `usb/obusbc` | `obusbc.inf` | `ACPI\OBUC0001`, `ACPI\OBUC0002` | the OpenBoot USB-C nodes (dwc3 and ATC glue) | none | `tests/obusbc_host` | same driver; a variant inside `core/` if the programming model differs |
| `usb/obtb` | `obtb.inf` | `ACPI\OBTB0001` | Skeleton: the Thunderbolt / USB4 host interface (one device per ACIO, SSDT `TBN1`, `TBN2`); compiles the shared connection-manager core | `openboot/src/tbcore` and `openboot/src/soc/t6050/tb_*` (compiled into the image) | `tests/tb_host` | same driver; per-SoC values come from the SSDT |
| `usb/obatc` | `obatc.inf` | `ACPI\OBAC0001` | Skeleton: the USB-C ATC PHY of one Thunderbolt port (SSDT `ATC1`, `ATC2`); PHY open/close rules only | `win/usb/obatc/core/obatc_state.c` is host-tested by `tests/tb_host` | `tests/tb_host` | same driver |
| `usb/obhpm` | `obhpm.inf` | `ACPI\OBHP0001` (proposed; no SSDT device emits it yet) | Skeleton: the Type-C connector model of ports 2 and 3; publishes an empty cable state | none | none | same driver |
| `network/obwlan-n1` | `obwlan.inf` | `PCI\VEN_106B&DEV_1902` | the Apple N1 Wi-Fi function (see `openboot/src/wlan_boot.h`) | none | `tests/obwlan_host` | new directory per radio chip, `win/network/obwlan-<chip>/` |
| `network/obbt-n1` | `obbt.inf` | `PCI\VEN_106B&DEV_1903` | the Apple N1 Bluetooth function (see `openboot/src/wlan_boot.h`) | none | `tests/obbt_host` | new directory per radio chip, `win/network/obbt-<chip>/` |
| `debug/kdcom-samsung` | `kdcom_samsung.inf` | none (a kernel-debug transport, not a PnP device) | kernel-debug transport over the Samsung-style UART; an untested skeleton | none | none | a new directory for another UART |

## Rules

- A different chip or GPU generation gets its own driver directory in the group of its function, named
  function plus hardware token (the ADT compatible token or the PCI device). It never gets a second INF inside the M5 directory.
- Existing directory names, INF names, `.sys` names, service names and hardware ids are frozen: installed
  systems and the signing policy depend on them.
- The ACPI ids (`OBG0001`, `OBD0001`, `OBNV0001`, `OBHD0001`, `OBUC0001`, `OBUC0002`) are OpenBoot's own
  ids, emitted by OpenBootAcpiDxe. They are not Apple ids. The registry, with the emitting file and the
  condition for each id, is `docs-src/drivers/acpi-ids.md`.

## Frozen milestone names

These names use the project's milestone numbers M1 and M2, not the Apple M1 and M2 chips, and are not renamed:

- `win/gpu/agxkmd/build-agxkmd-m1.cmd`
- `win/gpu/agxumd/agxumd_m2*`
- `win/gpu/agxumd/m2/`

## win/apps

Probe, bench and test programs for Windows ARM64 and x64. Each program is built by the `build.cmd` (on the
Windows build machine) or `build.sh` in its own directory; where a directory has a `README.md`, read that first.

| Group | Programs |
|---|---|
| D3D11 scene suites | `d3d11scenes` (see its README), `d2dtext`, `msblend`, `copysizes` |
| D3D12 | `d3d12tri` (`build.cmd`, `build-scenes.cmd`, `scenes.sh`) |
| Present and display path | `presentsmoke`, `dwmprobe`, `kmtflip`, `ptrpass`, `hoverpass`, `twodev`, `shorder`, `atlasshared`, `dispcfg` (display paths, extend, move a window) |
| Render-target, depth and texture probes | `rtvprobe`, `zfprobe`, `zprobe`, `tex3dmip` |
| Compute probes | `cbraceprobe`, `cssortprobe` |
| Video | `vidprobe`, `vdec12` |
| CPU memory model | `tso` (see its README) |
