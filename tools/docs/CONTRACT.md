<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- SPDX-FileCopyrightText: 2026 Sasha Kot -->

# Documentation source contract

This file defines what a page in `docs-src/` must look like and what the
builder (`tools/docs/build.py`) and the gates (`tools/docs/gates.py`)
guarantee. Python 3.11 or newer is required (`tomllib`).

## Layout

- `docs-src/nav.toml` lists every page, in order.
- `docs-src/**/*.md` are pages. A page that is not listed in `nav.toml` is an
  error, except files and directories whose name starts with `_` and are
  not listed (for example `_notes/`, hand-written inputs to generators).
- Output path: `a/b.md` becomes `a/b.html`; `index.md` becomes `index.html`.
- `site/` is build output and is never committed.

### Generated pages

Some pages are written by `tools/docs/gen_ref.py` (which calls
`gen_support.py`, `gen_blocks.py` and `gen_pages.py`) and must not be edited
by hand; a test fails when they are stale. Inputs are `devices/*/*.toml`,
`docs-src/_notes/hardware.toml` (generations, marketing names, device-tree
fixtures), `docs-src/_notes/features.toml` (per-feature status) and
`docs-src/_notes/pages/` (hand-written sources of pages that carry a
generated block). Status words are `works`, `experimental`, `WIP`,
`not started` and `-`; `works` requires an `evidence` entry naming an area of
the hardware results, and the generator refuses a status for a device that
has no descriptor.

| Output | Source |
|---|---|
| `hardware/index.md`, `hardware/status-words.md`, `hardware/device-list.md`, `hardware/soc-codenames.md` | descriptors, `hardware.toml`, `features.toml` |
| `m<N>/index.md`, `m<N>/status.md`, `m<N>/devices/*.md` | the same, for a generation that has a descriptor |
| `m<N>/hardware.md` | a sanitised device-tree fixture named in `hardware.toml` and the component table `openboot/src/devcomp.c` (`gen_blocks.py`) |
| `devices/schema.md` | `_notes/schema-keys.md` and `tools/devgen/devgen.py` |
| every page under `_notes/pages/` | the hand-written source with its markers replaced |

A generation without a descriptor has no page and no navigation entry; the
only place that names it is `hardware/index.md`, which says "no descriptor
yet".

#### Markers in `_notes/pages/`

A source file under `_notes/pages/<path>.md` is published as `<path>.md`
with these lines (alone on a line) replaced:

- `@generations@`: a "Generations" table linking the page of the same stream
  in every generation that has one (generic driver pages).
- `@generic@`: the fixed line that links a generation driver page to the
  generic page of its stream.
- `@status@`: the status block read from `features.toml` for the features
  whose `page` is this page (generation driver pages).

A marker that does not occur, or occurs twice, is an error.

### Information architecture

Top-level sections: Home, Supported hardware, one section per generation that
has a descriptor (today Apple M5 series), How it works, Drivers, For Users,
For Developers, Project.

The marketing generation is the key of the tree: `m5/` holds everything that
is a fact about that generation's hardware (blocks, boot and bring-up, power
and frequency control, one page per driver stream, one page per device), with
SoCs as sections or columns inside the pages. The path prefix `m<N>/` is
permanent.

Each driver stream has one thin generic page under `drivers/` (what the
driver is to the operating system: binding id, layering, registry values,
build, host tests) and one page per generation under `m<N>/drivers/` that
holds the hardware reality. A generation driver page has these second-level
sections, in this order, and a gate checks them: `Hardware on this
generation`, `How the code reaches it`, `Firmware and tunables`, `Status`,
`Not verified or unknown`.

Neutrality rule: a page outside `m<N>/`, `hardware/`, the home page, the FAQ,
the glossary and the legal page must not name a SoC identifier (`T6050`), a
board (`J716s`), a model id (`Mac17,8`), a marketing SoC name (`M5 Pro`), a
PCI vendor or device id (`VEN_xxxx`, `DEV_xxxx`), a module name (`N1`) or a
hex constant. Pages under `oblink/` are exempt from the hex rule only: their
protocol tables are not SoC-specific.
A generation name on its own (`M5`) is allowed. Illustrative values (`ex:`)
are exempt. The gate reports violations as warnings (it prints them and
exits 0) until `--neutrality error` is given.

Page paths are not stable across the move to the per-generation tree; all
pages were drafts and nothing had been released.

## Page front matter

A page starts with a TOML block fenced by `+++` lines.

| Key | Required | Values |
|---|---|---|
| `title` | yes | page title; the builder emits it as the only `h1` |
| `summary` | yes | one line, used in `llms.txt` and search |
| `status` | yes | `draft` or `reviewed` |
| `last_verified` | yes | `vX.Y.Z` release tag, `ci: <command>`, `not verified`, or `n/a` (no commands on the page) |
| `facts_source` | if the page has a hex constant or a table | `own-hw`, `own-code` or `spec` |

Unknown keys are an error. Body headings start at `##` (a body `#` would
make a second `h1`). Never skip a heading level.

## nav.toml

```toml
site = "OpenBoot"
tagline = "one line, shown in llms.txt"

[[section]]
title = "Home"
pages = ["index.md"]
```

`site` and `tagline` are required. Each `[[section]]` has `title` and
`pages` (paths relative to `docs-src/`). Section and page order is the
navigation order and the order in `llms-full.txt`.

## Markdown

CommonMark through `markdown-it-py` with raw HTML disabled, plus the
built-in pipe `table` rule (reference pages need tables). No plugins, no
other extensions. Links between pages are written as relative `.md` paths
(`../oblink/overview.md#frames`); the builder rewrites them to `.html`.
Fenced code is highlighted with Pygments when the language is known.

### Illustrative values

A hex constant (`0x` followed by at least two hex digits) in a page must
occur in the exported code, device descriptors or `hardware-results.md`
(the facts root given to the gate). A value that is only an example is
marked explicitly:

- inline: a code span starting with `ex:`, for instance `` `ex:0x1000` ``.
  The builder drops the prefix and renders `<code class="illustrative">`.
- block: add the word `illustrative` to the info string of a fenced
  block, for instance ```` ```text illustrative ````.

The gate ignores marked text. Marked text is for examples and templates,
never for a real value.

## Rendered page

- `<html lang="en">`, one `h1`, no skipped levels, every image has `alt`.
- Footer: `SPDX-License-Identifier: CC-BY-4.0`, `Copyright 2026 Sasha Kot
  and OpenBoot contributors`, and `Release: <tag>` (`dev` by default).
- Drafts get a visible banner and `<meta name="ob-status" content="draft">`.
  A build with `--release` other than `dev` refuses drafts.
- No network: styles and scripts are local, no web fonts, no `fetch`.
  Search uses the global `window.OB_SEARCH` from `search-index.js`.
  Pages are readable with JavaScript off. Light and dark follow
  `prefers-color-scheme`.
- The build is deterministic: same sources and tag, byte-identical output.

## Other outputs

- `llms.txt`: title, `Created by Sasha Kot`, tagline, then per section a
  list of `- [Title](path.html): summary`.
- `llms-full.txt`: every page in nav order as `# Title`, a `Path:` line,
  then the Markdown body.
- `search-index.js`: `window.OB_SEARCH=[...];`.

## Gates (`tools/docs/gates.py`)

Run `python3 -I tools/docs/gates.py --site site --facts-root <dir>
[--deny-list file] [--release] [--neutrality warn|error]`. It checks internal links and anchors,
footer, status metadata, `Created by Sasha Kot` on the home page, absence
of home-directory paths and private IPv4 addresses, equality of the page
sets across HTML, `llms.txt`, `llms-full.txt` and the search index,
heading order, image alt text, `lang`, draft banners (and drafts in
release mode), unknown hex constants, denied path names, and that
scripts reference no network. Pages `m<N>/drivers/*.md` must have the five
second-level sections of a generation driver page, in order (`missing-section`,
`section-order`). The neutrality rule (see Information architecture) is
reported as `warning:` lines and does not change the exit status unless
`--neutrality error` is given; the pages with remaining findings (none today) are listed in
the test `NEUTRALITY_KNOWN` of `tests/docs_host/test_gen_ref.py`. A pytest
checks that every `m<N>/` directory is a family with a descriptor. Facts policy: see `docs-src/facts/policy.md`.

## Generator options

`python3 -I tools/docs/gen_ref.py [--check]` rewrites (or checks) every
generated page. `--scaffold m<N>` creates draft hand pages for a generation
that is listed in `hardware.toml` (`m<N>/boot.md`, `platform.md`,
`cpu-power.md` and one source per driver stream under
`docs-src/_notes/pages/m<N>/drivers/`), never overwrites a file, and prints
the navigation step that is left.
