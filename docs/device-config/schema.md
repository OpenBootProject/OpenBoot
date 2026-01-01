# Device descriptor schema (v1)

A descriptor is one TOML file `devices/<soc>/<board>.toml` (for example `devices/t6050/j716s.toml`). The format is flat
data only: tables of scalars and arrays of scalars. No expressions, no branches, no includes. `tools/devgen/devgen.py`
validates every file and generates `build/devtable_data.c`, the table compiled into the image. There is no TOML parser
at run time. Hardware blocks keep binding themselves to the ADT by `compatible`; a descriptor never lists blocks the ADT
already describes.

Unknown tables and keys are errors. Integers may be written in hex (`0x6050`). All integers are unsigned and must fit
the stated width.

## `[device]` (required)

| key | type | meaning |
|---|---|---|
| `name` | string, 1-47 printable ASCII | marketing/model name shown in reports, e.g. `Mac17,8 (J716s)` |
| `soc` | string, `[a-z0-9]+`, must equal the directory name | SoC family, e.g. `t6050` |
| `tier` | `"supported"` / `"experimental"` | `supported` = hardware-verified; `experimental` = descriptor accepted, unverified. Tier `unknown` has no descriptor: it is what a lookup miss means (`DEVTABLE_TIER_UNKNOWN`). |
| `chip_ids` | array of 1-8 u32 | ADT `/chosen` `chip-id` values this SoC reports (0x6050 for the M5 Pro; 0x6051 has its own descriptor) |
| `board_ids` | array of 1-8 u32 | ADT `/chosen` `board-id` values of this board |

The pair (chip-id, board-id) is matched exactly by `devtable_find`. No two descriptors may claim the same pair. The file
name (without `.toml`) is the board name and must match `[a-z0-9]+`.

## `[layout]` (optional, all five keys or none)

The known-good early layout of the board, used by `ob_layout_resolve` only when the live-ADT derivation fails on this
SoC (loud console line, never silent). Values equal what the derivation gives on this board's ADT; the check in
`tests/dbg_host/test_devtable.c` proves it against the ADT fixture.

| key | type | meaning |
|---|---|---|
| `dram_base` | u64 | start of DRAM (`/chosen` `dram-base`) |
| `dram_end` | u64 | exclusive end of DRAM (`dram-base` + `dram-size`) |
| `island_anchor` | u64 | end of carveout `region-id-45` (iBoot load island); the early blocks sit at fixed distances below it |
| `lifeline_log_base` | u64 | base of the lifeline ring (anchor - 0xb00000) |
| `dbg_base` | u64 | base of the debug region (anchor - 0x1000000) |

Read by: `ob_layout.c`.

## `[cpu]` (optional)

| key | type | meaning |
|---|---|---|
| `mask_stride` | u32 1-32 | start-mask bits per cluster, used when the ADT `/cpus` topology is unreadable (`smp.c`) |
| `psc_base` | u64 | physical address of cluster 0's PSC register (`cpuspeed.c`) |
| `psc_cluster_stride` | u64 | address distance between consecutive clusters' PSC registers |
| `psc_clusters` | u32 1-16 | number of clusters with a PSC register |

`psc_base`, `psc_cluster_stride`, `psc_clusters` are all or none. `mask_stride` is independent.

## `[quirks]` (optional)

| key | type | meaning |
|---|---|---|
| `names` | array of 0-8 strings `[a-z0-9-]+`, unique | named workarounds the board needs. Every name must be a row of `devices/quirks.toml` (the generator fails the build otherwise); the generator turns the names into a bit mask per descriptor and emits the bit macros (`build/quirk_ids.h`). Code asks `quirk_on(QUIRK_...)` (`openboot/src/devident.h`). Scope is the exact (chip-id, board-id) pair. Empty is allowed. See `docs/device-config/quirks.md`. |

## Cross-file rules (generator)

- Descriptors sharing a `chip_id` must carry identical `[layout]` and `[cpu]` data: those tables are SoC-level and are
  looked up by chip-id alone (`devtable_find_chip`), exactly as the old code switched on `chip_id`.
- No duplicate (chip-id, board-id) pair.

## Run-time API (`openboot/src/devtable.h`)

- `devtable_find(chip, board)`: exact match, `NULL` = tier unknown.
- `devtable_find_chip(chip)`: first descriptor of that chip-id, for SoC-level data read before the board-id is known.
- `devtable_count()`, `devtable_at(i)`.

## Drafts from analysis mode

`devanalyze --draft` writes a descriptor of this schema for a Mac that has none (see [analysis-mode.md](analysis-mode.md)); it is a DRAFT to edit, not a verified descriptor.
