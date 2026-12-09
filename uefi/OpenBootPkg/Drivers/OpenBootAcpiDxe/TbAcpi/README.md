<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- SPDX-FileCopyrightText: 2026 Sasha Kot -->
# TbAcpi: Thunderbolt / USB4 SSDT

`TbAcpi.asl` describes the Thunderbolt 5 / USB4 hardware of the M5 Pro to
Windows as ACPI devices:

| Device | Id | Describes |
|---|---|---|
| `\_SB.TBN1`, `TBN2` | `OBTB0001` | The two USB4 host interface blocks (acio): register windows, coprocessor mailbox and control, DART window, 30 interrupt lines, device properties (`_DSD`). |
| `\_SB.ATC1`, `ATC2` | `OBAC0001` | The USB-C PHY and USB device blocks of the same ports; interrupt lines in `_CRS`, register rows as `_DSD` data. |
| `\_SB.PCI1`, `PCI2` | `PNP0A08` | The PCIe host bridges behind the tunnels, with `_SEG`, three windows, `_OSC` and one root port each. |

Port 1 (the debug-link port) is never described. There is no `ACPI0015`:
the firmware does not bring up the router. The host bridges are `_STA` 0
until `TBNn.RCON(1)` is evaluated and hidden again by `RCON(0)`; `_OSC` never
grants native hot-plug, AER or LTR.

## Status

- The table is built into the firmware only with `OPENBOOT_ACPI_TB=1`
  (`./uefi/build.sh`, needs `OPENBOOT_ACPI_MADT=1`): the separate driver
  `uefi/OpenBootPkg/Drivers/OpenBootTbAcpiDxe` installs the iasl output
  (`TbAcpiAml.c`), patched from the hand-off record (below). The default firmware does not contain it.
  Nothing here has run on hardware: untested.
- The interrupt numbers (INTIDs) in `_CRS` are **sentinels**
  (`0x0B7B0000 | port << 8 | index`, `openboot/src/tbsvc/tbsvc_irq.h`). The
  firmware replaces them with the blocks of the hand-off record
  `OPENBOOT_EXT_THUNDERBOLT` (type 23): port 2 from INTID 576, port 3 from 640;
  TBN index 0..29 are the acio, acio-cpu and dart-acio lines EL2 forwards, 30
  is the HPM event line, ATC index 32..36 are placeholders that nothing raises.
  `TBEN` (the TBN `_STA`) and the `_DSD` integer `hpm-live` are patched the same
  way. Without a valid record the table is not installed. The AIC numbers are in
  the `aic-irq` property.
- With `OPENBOOT_ACPI_TB_DP=1` the firmware installs a second compiled table (`iasl -D OB_TB_DP`, `mTbAcpiAmlDp` in `TbAcpiAml.c`): each `TBN`
  `_CRS` gains a 32nd interrupt, the DP event line (resource index 31, sentinel index 40, `IntidBase + 40`, record bit `DP_EV` / `DpIntid`), and the
  `_DSD` gains `dp-regs`, a 40-byte buffer of five little-endian addresses (dpxbar, dpin0..3 of the port's ATC; the `atcN-dpxbar` / `atcN-dpinK`
  rows of the TB service allow table under `openboot/src/soc/`). The DP table is refused (not installed) by the patcher when a port has no exactly one DP
  descriptor, or when the record's `DpIntid` is not the block's +40. Not run on hardware: untested.
- The `thunderbolt-drom` buffers use synthetic unique ids (1 and 2), not the
  id of a real machine.
- The ids `OBTB0001` and `OBAC0001` are listed in `docs-src/drivers/acpi-ids.md`
  as emitted by the opt-in firmware only, gated by the type-23 hand-off record.

## Source of truth, compile

`TbAcpi.asl` is the source; after an edit, regenerate the byte array in
`uefi/OpenBootPkg/Drivers/OpenBootTbAcpiDxe/TbAcpiAml.c` from the new
`TbAcpi.aml` (`uefi/tests/test_tbacpi_dxe.c` fails while they differ). It was produced once from a copy of the device
tree of the reference system by a generator that needs data that is not in
the repository, so the generator is not shipped and the file is edited by
hand. `TbAcpi.aml` is build output and is not committed.

```sh
iasl TbAcpi.asl          # expect: 0 Errors, 0 Warnings
python3 tests/tb_host/test_tbacpi.py
```

The test compiles a copy in a temporary directory and, with `acpiexec`, runs
the `RCON` and `_OSC` methods. It prints `SKIP` and exits 0 if `iasl` or
`acpiexec` is missing (set `IASL` / `ACPIEXEC` if they are not on `PATH`).
