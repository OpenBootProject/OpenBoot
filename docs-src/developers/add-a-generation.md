+++
title = "Adding a generation"
summary = "How a new Apple silicon generation gets its own section of pages: descriptor, naming data, generated pages, scaffolded hand pages."
status = "draft"
facts_source = "own-code"
last_verified = "not verified"
+++

A generation is a marketing generation (M1, M2 and so on). It is the key of
the documentation tree: everything that is a fact about the hardware of one
generation lives under `m<N>/`, with the SoCs of that generation as sections
or columns inside the pages. Mechanisms that hold for every generation stay
on the generic pages. A generation that has no descriptor has no pages of
its own; the only place that names it is [Supported hardware](../hardware/index.md),
which says "no descriptor yet".

## Steps

1. Add the descriptor of at least one board under `devices/<soc>/`, as
   described in [Adding a device](../devices/add-a-device.md).
2. List the SoC directory in the `[[family]]` entry of the generation in
   `docs-src/_notes/hardware.toml`, and add the marketing names of the SoC
   and the board in the same file.
3. Add one status per feature and device to `docs-src/_notes/features.toml`.
   A device with no result gets `-`. The generator refuses `works` without
   an evidence entry that names an area of the hardware results.
4. To let the generator write the hardware blocks page, add `adt_fixture`
   to the `[[soc]]` entry: the path of a sanitised device-tree dump (see
   [Adding a device](../devices/add-a-device.md#sanitise-the-dump)).
5. Create the draft hand pages with the scaffold option, then add the
   navigation section it names to `docs-src/nav.toml`:

   ```text
   python3 -I tools/docs/gen_ref.py --scaffold m<N>
   python3 -I tools/docs/gen_ref.py
   ```

6. Put code in its home: SoC register maps and sequences in
   `openboot/src/soc/<soc>/`, the board fixture in `devices/<soc>/<board>/`,
   the graphics driver by the rule in `win/README.md` (a GPU generation gets its
   own directory), and the other Windows drivers in the driver repository. The full table is
   [Repository layout](repo-layout.md).
7. Fill the scaffolded pages. Every statement needs a source: a descriptor,
   the code or a hardware result. What is not known stays "not verified or
   unknown".

## What is generated and what is written by hand

| Page | Kind |
|---|---|
| `m<N>/index.md`, `m<N>/status.md`, `m<N>/devices/*.md` | generated from descriptors and `features.toml` |
| `m<N>/hardware.md` | generated from the device-tree fixture, when one is named |
| `m<N>/boot.md`, `m<N>/platform.md`, `m<N>/cpu-power.md` | hand-written; the scaffold creates drafts |
| `m<N>/drivers/<stream>.md` | hand-written source under `docs-src/_notes/pages/`, with a generated status block |
| `drivers/<stream>.md` | generic page of the stream, with a generated table that links every generation |

A page under `m<N>/drivers/` has five second-level sections, in this order:
Hardware on this generation, How the code reaches it, Firmware and
tunables, Status and Not verified or unknown. The documentation gate checks
them. The same gate warns when a page outside a generation section names a
SoC, a board, a model id or a hex constant.
