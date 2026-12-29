+++
title = "Repository layout"
summary = "Where per-device code, data, tests and documentation go in the tree, a worked example of adding an M1, and how to prove that the supported machine is unchanged."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

OpenBoot builds one universal image per component. The device is chosen at
run time from the Apple device tree (ADT) the firmware hands over, not at
build time: there is no `SOC=` build option and no per-device image.
"Per device" is therefore a question of where source, data, tests and pages
live, and this page fixes one home for each kind of thing. For the steps of
adding a board see [Adding a device](../devices/add-a-device.md); for a new
marketing generation see [Adding a generation](add-a-generation.md).

## The keys

Four names appear in paths. Each has one meaning.

| Key | Meaning | Where the list is |
|---|---|---|
| `<soc>` | The Apple SoC id as the ADT reports it, in lower case. A Pro, Max or Ultra part is its own SoC id. Code that several SoCs share lives under the directory of the first SoC that needed it, and that directory's README lists the other ids; the directory is never renamed to a family name. | `openboot/src/soc.h` |
| `<board>` | The board target, in lower case. A board is data only: a descriptor and fixtures, never code. | `devices/` |
| `<block>_<ver>` | A hardware block variant, named after the version token of the ADT `compatible` string. It is used when one block version spans several SoCs. | the ADT of the machine |
| CPU core | Chosen by the MIDR of the core, one file per core family. | `openboot/src/chickens` |

The marketing generations `m1` to `m5` appear in documentation only
(`docs-src/m<N>/` and the generation list in `docs-src/_notes/hardware.toml`).
Do not invent new `m<N>` milestone names in source paths. A few older paths
use the project's own milestone numbers; they are frozen and explained in
`win/README.md`.

## Where a thing goes

Apply the first rule that fits:

1. A value goes into a descriptor or a named quirk (TOML data).
2. Logic that binds by `compatible` and works only from ADT data goes into
   common code.
3. A register map or sequence that the ADT does not describe goes into
   `openboot/src/soc/<soc>/`.

New code never adds a `#if` on a SoC to a common file. When a block gets a
second SoC, it is extracted behind an operations structure that the code
picks at run time from the `compatible` token (see
`openboot/src/soc/README.md`).

| Kind of thing | Where it goes |
|---|---|
| Descriptor and quirks | `devices/<soc>/<board>.toml` and `devices/quirks.toml` |
| Sanitised ADT and golden analysis of a board | `devices/<soc>/<board>/adt.bin` and `analysis.txt`, checked by `tests/dbg_host/check_device_fixtures.sh` |
| Common code that binds by `compatible` | flat `openboot/src`, with a row in the component table `openboot/src/devcomp.c` |
| SoC register maps and sequences | `openboot/src/soc/<soc>/`, with a README there (see `openboot/src/soc/README.md`) |
| Debug-core SoC code | `openboot/src/dbg/soc/<soc>/` (reserved; the guards already scan it) |
| UEFI SoC firmware code | `uefi/OpenBootPkg/Library/<Class>/<block>_<ver>/`, chosen at run time from the handoff; not created yet |
| ACPI ids | the [ACPI id registry](../drivers/acpi-ids.md) |
| Code that the boot object or the firmware and a Windows driver both compile | `shared/<driver>/` (see `shared/README.md`); it includes nothing from `win/`, `openboot/` or `uefi/` |
| Windows graphics driver | `win/gpu/` (see `win/README.md`), an own directory per GPU generation |
| Other Windows drivers | [openboot-windows-drivers](https://github.com/OpenBootProject/openboot-windows-drivers), one driver per function; the code they share with OpenBoot is in `shared/` |
| Windows test and bench programs | `win/apps/` |
| Host tests | `tests/<sub>_host`, one directory per subsystem |
| Documentation | `docs-src/m<N>/` for the facts of one generation (device pages are generated), generic pages elsewhere |

## What is common today

Being outside `openboot/src/soc/` does not mean that a file is common to all
SoCs. The flat `openboot/src` still holds M5-only code: whole subsystems such
as the Wi-Fi bring-up, memory frequency control and the GPU boot path name
the first supported SoC. `openboot/src/soc/README.md` lists them. The
ratchet in `tools/hygiene/layoutcheck.py` (data in `tools/hygiene/layout.toml`)
makes that list only shrink: a new flat file that names a SoC id is refused,
and the fix is to put it under `openboot/src/soc/<soc>/`. The same check keeps
the set of `win/` and `shared/` entries and of `openboot/src` sub-directories an allowlist,
so a new directory is a reviewed change. Compatible strings (a block name, a comma and a SoC token) do not count, so
common code can still bind a new SoC by `compatible`.

## Worked example: adding an M1

The example is an M1 whose SoC id is `ex:t8103`. The table says which steps a
contributor can do today and which are blocked, and by what. Nothing in it
means that an M1 is supported: a machine is supported only when the project has
run it and recorded the results.

| Step | Works today? | Blocked by |
|---|---|---|
| 1. Dump and sanitise the ADT and put it in `devices/<soc>/<board>/adt.bin` with its manifest | No for an unknown Mac | The raw ADT export is not supported yet; see [Adding a device](../devices/add-a-device.md#get-a-device-tree-dump) |
| 2. Analyse it with `tests/dbg_host/build/devanalyze` and commit `analysis.txt` and a draft `devices/<soc>/<board>.toml` with `tier = "experimental"` | Yes | Nothing; the host tool exists |
| 3. Run `python3 -I tools/devgen/devgen.py --devices devices --check`; `check_device_fixtures.sh` picks the fixture up | Yes | Nothing |
| 4. For each component the analyser marks: same model, add the `compatible` to `openboot/src/devcomp.c`; different model, code under `openboot/src/soc/<soc>/`; workaround, a new row at the end of `devices/quirks.toml` | Partly | There is no operations-structure seam yet; the first contributor to need a second SoC for a block extracts it |
| 5. UEFI | No | The firmware volume base address is inside M5 RAM and whether the firmware can relocate is open; handoff validation and the PMU clock, flash and serial libraries are M5 code |
| 6. Windows: same model, nothing or a variant in `core/`; another chip or GPU generation, an own directory | Partly | The `_DSD` property forwarding from the firmware to the drivers is not built, so a driver variant has no input to select on |
| 7. Documentation: `hardware.toml`, `features.toml`, `python3 -I tools/docs/gen_ref.py --scaffold m1` | Yes | Nothing |
| 8. Prove the supported machine is unchanged (next section) | Yes | Nothing |
| 9. A hardware result on your own machine in the pull request text; tier `supported` only after project verification | No | There is no debug link on another SoC |

## Proving the supported machine is unchanged

A change that only moves files or adds support for another device must leave
every build output of the supported machine byte-identical. `tools/repro/identity.sh`
does the proof:

```text
tools/repro/identity.sh build <ref> <outdir> --profiles G1,G2,G3,G3p
tools/repro/identity.sh compare <refdir> <newdir>
tools/repro/identity.sh coverage <baseref> <ref> <outdir>
```

`build` makes the profiles from a clean export of one ref in a fixed
environment, `compare` checks two such directories (images, objects and the
verdict of every host guard), and `coverage` fails when a source file that
the change touched is not linked into any profile, because "identical" for a
file that no profile links proves nothing. Hashes are meaningful only for two
refs built on one machine. The script's header lists the profiles, the
variables and the extra commands for the install objects, the firmware volume
and the Windows driver packages.

CI (`.github/workflows/build.yml`) runs the host suites and the default and
release image builds on every pull request and push, except when only
documentation or GitHub forms change (`paths-ignore`). When a pushed range holds
a commit whose subject starts with `layout:`, it also builds the start and
the end of the range and runs `compare`.
