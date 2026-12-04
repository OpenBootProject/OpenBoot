<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- SPDX-FileCopyrightText: 2026 Sasha Kot -->
# SoC-specific code

`openboot/src/soc/<soc>/` holds the register maps and sequences of one SoC that the
ADT (the Apple device tree the firmware hands over) does not describe: tables of
addresses and voltages, power-up and bring-up sequences, sensor sites.

## Keys

- `<soc>` is the ADT SoC id in lower case (`t6050`). The ids the firmware knows are the
  `T....` values listed in `openboot/src/soc.h`.
- Boards are data only and live in `devices/`; a board never gets a code directory here.
- Code that several SoCs share stays in the directory of the first SoC that needed it, and
  that directory's README lists the other ids that use it. The directory is never renamed to
  a family name.

## What is not here

The flat `openboot/src` still holds code that is specific to the M5 Series. 92 of its
sources and headers mention the T6050 or the J716 (the count comes from
`git grep -lE 'T6050|t6050|J716|j716' -- 'openboot/src/*.c' 'openboot/src/*.h'`). The main
subsystems are the Apple N1 Wi-Fi bring-up (`wlan_*`), memory DVFS (`memdvfs*`), the GPU
boot path (`agx*`), CPU performance and the system management controller (`cpuperf_*`,
`smc*`) and the power manager processor (PMP). Being outside `soc/` therefore does not mean
that a file is common to all SoCs.

## When a second SoC needs a block

The block is extracted, not copied: the SoC-independent part stays in the common code and
the SoC-specific part becomes an operations structure that the code picks at run time from
the ADT compatible token. A PCIe bring-up, for example, would select its table by the
`apcie,tNNNN` token of the controller node. The first SoC's files keep their names and
stay in their directory; the new SoC gets its own directory next to it.

## Build and guards

- No build flag selects a SoC. The image is universal and chooses at run time.
- The host guards in `tests/dbg_host` scan `soc/*/` as well as the level above it
  (`tests/dbg_host/lib_obsrc.sh`), so a file moved here stays under the same checks.
