# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Pages that are hand-written but carry a generated block, and the scaffold for a new generation.

compose_all(root)       {path relative to docs-src: text} for every file under docs-src/_notes/pages/
scaffold(root, fam)     create the hand-written draft pages of a generation (never overwrites)

A source `docs-src/_notes/pages/<path>.md` is published as `docs-src/<path>.md`. Markers, each alone on
a line and each at most once: `@generations@`, `@generic@`, `@status@` (see tools/docs/CONTRACT.md).
Python 3.11+.
"""
import re
from pathlib import Path

import gen_support

MARKERS = ("@generations@", "@generic@", "@status@")
GENERIC_STREAM = re.compile(r"^drivers/([a-z0-9-]+)\.md$")
GEN_STREAM = re.compile(r"^(m\d+)/drivers/([a-z0-9-]+)\.md$")
TITLE = re.compile(r'^title = "([^"]+)"', re.M)
SECTIONS = ("Hardware on this generation", "How the code reaches it", "Firmware and tunables",
            "Status", "Not verified or unknown")


def _title(text):
    m = TITLE.search(text)
    return m.group(1) if m else ""


def _replace(text, marker, block, rel):
    lines = text.split("\n")
    hits = [i for i, ln in enumerate(lines) if ln.strip() == marker]
    if len(hits) != 1 or text.count(marker) != 1:
        raise ValueError(f"_notes/pages/{rel}: marker {marker} must occur exactly once, alone on a line")
    lines[hits[0]] = block
    return "\n".join(lines)


def generations_block(root, stream):
    data = gen_support.load(root)
    rows = []
    for fid, fam in data["families"].items():
        if fam["devices"] and gen_support._page_exists(root, f"{fid}/drivers/{stream}.md"):
            rows.append(f"| {fam['title']} | [{fam['title']}](../{fid}/drivers/{stream}.md) |")
    out = ["## Generations", ""]
    if rows:
        out += ["The hardware reality of this stream, per generation:", "",
                "| Generation | Page |", "|---|---|"] + rows
    else:
        out.append("No generation has a page for this stream yet.")
    return "\n".join(out) + "\n"


def compose_all(root):
    root = Path(root)
    base = root / "docs-src" / "_notes" / "pages"
    pages = {}
    if not base.is_dir():
        return pages
    for f in sorted(base.rglob("*.md")):
        rel = f.relative_to(base).as_posix()
        text = f.read_text(encoding="utf-8")
        g = GENERIC_STREAM.match(rel)
        m = GEN_STREAM.match(rel)
        if g:
            text = _replace(text, "@generations@", generations_block(root, g.group(1)).rstrip("\n"), rel)
        elif m:
            fam, stream = m.groups()
            gen_title = base / "drivers" / f"{stream}.md"
            if not gen_title.is_file():
                raise ValueError(f"_notes/pages/{rel}: no generic page _notes/pages/drivers/{stream}.md")
            line = (f"The generic part of this stream (binding, layering, registry values, build, host "
                    f"tests) is described on [{_title(gen_title.read_text(encoding='utf-8'))}]"
                    f"(../../drivers/{stream}.md).")
            text = _replace(text, "@generic@", line, rel)
            text = _replace(text, "@status@", gen_support.status_block(root, fam, rel), rel)
        for mk in MARKERS:
            if mk in text:
                raise ValueError(f"_notes/pages/{rel}: marker {mk} is not valid for this page")
        pages[rel] = text
    return pages


_FRONT = ('+++\ntitle = "{title}"\nsummary = "{summary}"\nstatus = "draft"\nfacts_source = "own-code"\n'
          'last_verified = "not verified"\n+++\n\n')

_DRIVER_BODY = """@generic@

## Hardware on this generation

Not yet written. State only what a descriptor, the code or a hardware result shows.

## How the code reaches it

Not yet written.

## Firmware and tunables

Not yet written.

## Status

@status@

## Not verified or unknown

Everything on this page is unverified until a hardware result says otherwise.
"""

_HAND = {
    "boot.md": ("Boot and bring-up", "How the boot path behaves on this generation: what is reached, in which order, and what is not known."),
    "platform.md": ("Platform blocks", "The interrupt controller, IOMMU, memory controller and coprocessors of this generation, as the code reaches them."),
    "cpu-power.md": ("CPU and power", "Cores, frequency control, memory scaling and thermal handling on this generation."),
}


def scaffold(root, fam_id):
    """Create draft hand pages for generation `fam_id`. Returns the list of created paths (docs-src relative)."""
    root = Path(root)
    data = gen_support.load(root)
    if fam_id not in data["families"]:
        raise ValueError(f"{fam_id} is not a family in docs-src/_notes/hardware.toml")
    title = data["families"][fam_id]["title"]
    made = []

    def put(path, text):
        if path.exists():
            raise ValueError(f"{path} exists; scaffold never overwrites")
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        made.append(path.relative_to(root / "docs-src").as_posix())

    for name, (t, summary) in _HAND.items():
        put(root / "docs-src" / fam_id / name,
            _FRONT.format(title=f"{title}: {t.lower()}", summary=summary)
            + "Not yet written. Every statement on this page needs a source: a descriptor, the code "
              "or a hardware result. Unknown stays unknown.\n")
    for stream, st in gen_support.DRIVER_STREAMS:
        put(root / "docs-src" / "_notes" / "pages" / fam_id / "drivers" / f"{stream}.md",
            _FRONT.format(title=f"{title}: {st} driver",
                          summary=f"What the {st.lower()} stream is on the {title}: hardware reached, firmware, tunables and status.")
            + _DRIVER_BODY)
    return made
