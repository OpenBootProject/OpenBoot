<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- SPDX-FileCopyrightText: 2026 Sasha Kot -->
# win: Windows drivers and test programs

`win/` holds the Windows graphics driver (`gpu/`), a kernel-debug transport (`debug/`) and, under `apps/`, the probe,
bench and test programs that run on Windows. The drivers for storage, input, Wi-Fi, Bluetooth and USB-C are in
[openboot-windows-drivers](https://github.com/OpenBootProject/openboot-windows-drivers). The code they share with
the boot object or the firmware is in `shared/` (see `shared/README.md`).
`openboot/src/agxcore` wraps `win/gpu/agxkmd/core` for EL2, and that directory is also a header include path of the EL2 debug core.

## Drivers

| Directory (under `win/`) | INF files | Hardware ids (from the INFs) | Written for | Core also compiled by | Host tests | For another SoC |
|---|---|---|---|---|---|---|
| `gpu/agxkmd` | `agxkmd.inf`, `agxkmd-umd.inf`, `agxkmd-umd-4slot.inf`, `agxkmd-umd-11on12.inf`, `agxkmd-umd-d3d11.inf`, `dod/agxdod.inf`, `sys/agxsys.inf` | `ACPI\OBG0001` (all except agxdod), `ACPI\OBD0001` (`dod/agxdod.inf`) | GPU generation G17 (G17X, M5 Pro) and the display node | EL2 boot object (`openboot/src/agxcore`) | `tests/agxkmd_host` | new directory `win/gpu/agxkmd-<gpu-token>/` for another GPU generation |
| `gpu/agxumd` | none of its own; the user-mode driver is registered by the `agxkmd-umd*.inf` files | none | GPU generation G17, user-mode side of `agxkmd` (uses `win/gpu/agxkmd/core`) | none | `tests/agxumd_host` | new directory `win/gpu/agxumd-<gpu-token>/` |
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
