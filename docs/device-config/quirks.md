<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- SPDX-FileCopyrightText: 2026 Sasha Kot -->
# Named quirks

A quirk is a board workaround, named once in `devices/quirks.toml`, listed by the descriptor of the board that needs it
(`[quirks] names`) and asked for by name in code: `quirk_on(QUIRK_NAME)` from `openboot/src/devident.h`. The generator
(`tools/devgen/devgen.py`) turns the row order of `quirks.toml` into bit numbers (`build/quirk_ids.h`) and each
descriptor's names into `quirk_mask`; nothing is resolved at run time. `devident_init(chip_id, board_id)` runs once,
right after the ids are read (`startup.c`), and prints `quirks: <names>` (always, in every image). A query before it
is a firmware panic. Scope is the exact (chip-id, board-id) pair; SoC-level data (`[layout]`, `[cpu]`) keeps its
chip-only lookup. A device with no descriptor has mask 0.

Rules for a new quirk: append a row at the end of `quirks.toml` (the bit is the row index), say what mask 0 means
(`when_absent`), and do not copy a name to a new board without the same probe that justified it.

## pmc-dvfs-voter

- Meaning: CLPC floor write and PMC voter enable bits that make memory DVFS work (`MEMDVFS=1` builds).
- Asked by: `memdvfs_boot` (`openboot/src/memdvfs.c`), at guest launch.
- Flags: `MEMDVFS=1`.
- Absent (`when_absent`): no PMC write; memory DVFS stays at the firmware default.
- Evidence: maintainer notes on the memory DVFS fix (PMC voter enable, 245 GB/s against macOS 244); hardware gate lines `memdvfs: floor ...`.
- Do not copy the name: the register addresses are in code (`memdvfs.h`) and `memdvfs_boot` indexes `cpuperf_t6050[]`.

## mcc-adt-carveouts

- Meaning: the TZ carveout deny is built from the ADT, because the MCC register layout of this SoC is not known to `mcc.c`.
- Asked by: `mcc_unmap_carveouts` (`openboot/src/mcc.c`), first by `mmu_init` (`main.c`), stage el2-init.
- Flags: default.
- Absent (`when_absent`): the TZ regions stay in EL2's RWX map, the state of the unattributable SErrors (`mcc.c`). Equal to
  today's behaviour of every non-T6050 chip, but not fail-safe.
- Evidence: gate line `MMU: EL2 deny: N carve-out entries above ...`.
- Do not copy the name to a new board without the same probe.

## Recorded scope decisions

- A T6050 on any board other than 0x0c has neither quirk (the old tests were chip-only). No such board is known.
- chip-id 0x6051 has its own experimental descriptor with no quirks and no PSC data.
