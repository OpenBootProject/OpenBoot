#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Reference generators for the device-configuration pages.

schema(schema_md)               the descriptor schema page, checked against tools/devgen/devgen.py
device_page(toml, notes_md)     one page per devices/<soc>/<board>.toml, plus hand-written notes
generate_all(root)              {path relative to docs-src: text} for every generated page

See gen_support.py, gen_pages.py (composed pages, scaffold) and gen_blocks.py (device-tree blocks).

Usage: python3 -I tools/docs/gen_ref.py [--root DIR] [--check]
Without --check the generated pages under docs-src/ are rewritten. Python 3.11+.
"""
import argparse
import re
import sys
import tomllib
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))  # python -I does not put the script directory on the path
sys.path.insert(0, str(HERE.parent / "devgen"))
import devgen  # noqa: E402
import gen_blocks  # noqa: E402
import gen_pages  # noqa: E402
import gen_support  # noqa: E402

TABLE_KEYS = {
    "[device]": devgen.DEVICE_KEYS,
    "[layout]": devgen.LAYOUT_KEYS,
    "[cpu]": devgen.CPU_KEYS,
    "[quirks]": ("names",),
    "[[quirk]]": devgen.QUIRK_KEYS,
}

LAYOUT_MEANING = {
    "dram_base": "Start of DRAM.",
    "dram_end": "End of DRAM (exclusive).",
    "island_anchor": "End of the carveout that holds the first-stage loader; the early blocks are placed at fixed distances below it.",
    "lifeline_log_base": "Base of the lifeline log ring.",
    "dbg_base": "Base of the debug region.",
}
CPU_MEANING = {
    "mask_stride": "Bits per cluster in the CPU start mask.",
    "psc_base": "Physical address of the first cluster's PSC register.",
    "psc_cluster_stride": "Distance between the PSC registers of consecutive clusters.",
    "psc_clusters": "Number of clusters that have a PSC register.",
}
TIER_TEXT = {
    "supported": "The project has run OpenBoot on this board and checked the descriptor on that machine.",
    "experimental": "The descriptor is accepted, but the project has not fully checked it on this board. What has been run, if anything, is on the [status page](../status.md).",
}

KEY_ROW = re.compile(r"^\|\s*`([^`]+)`\s*\|")
TABLE_HEAD = re.compile(r"^## (\[\[?\w+\]\]?)")


def _front(title, summary):
    return ('+++\n'
            f'title = "{title}"\n'
            f'summary = "{summary}"\n'
            'status = "draft"\n'
            'facts_source = "own-code"\n'
            'last_verified = "not verified"\n'
            '+++\n\n')


def schema(schema_md: Path) -> str:
    """The schema page. Fails if a table of the notes lists a key the
    generator does not know, or lacks one it does."""
    body = Path(schema_md).read_text(encoding="utf-8").strip() + "\n"
    found, cur = {}, None
    for line in body.splitlines():
        m = TABLE_HEAD.match(line)
        if m:
            cur = m.group(1)
            found.setdefault(cur, [])
            continue
        if line.startswith("## "):
            cur = None
            continue
        m = KEY_ROW.match(line)
        if m and cur:
            found[cur].append(m.group(1))
    for table, keys in TABLE_KEYS.items():
        if sorted(found.get(table, [])) != sorted(keys):
            raise ValueError(f"{schema_md}: table {table}: listed {sorted(found.get(table, []))}, "
                             f"devgen knows {sorted(keys)}")
    limits = (
        "\n## Limits\n\n"
        "These numbers are read from the generator, not typed in.\n\n"
        "| Limit | Value |\n|---|---|\n"
        f"| Ids per `chip_ids` or `board_ids` array | {devgen.MAX_IDS} |\n"
        f"| Quirk names per descriptor | {devgen.MAX_QUIRKS} |\n"
        f"| Rows in `quirks.toml` (the mask is 32 bits) | {devgen.MAX_ALL_QUIRKS} |\n"
    )
    return (_front("Device descriptor schema",
                   "Every table and key of a device descriptor, and the rules the generator enforces.")
            + body + limits)


def _hex(v):
    return f"0x{v:x}"


def _quirk_rows(toml_path: Path):
    qpath = Path(toml_path).parent.parent / "quirks.toml"
    return {r["name"]: r for r in devgen.load_quirks(str(qpath))}


def device_page(toml_path: Path, notes_md) -> str:
    toml_path = Path(toml_path)
    soc, board = toml_path.parent.name, toml_path.stem
    quirks = _quirk_rows(toml_path)
    with open(toml_path, "rb") as f:
        d = devgen.parse_descriptor(tomllib.load(f), soc, board, list(quirks))
    out = [_front(d["name"], f"Descriptor of the {d['name']} board: ids, support tier, layout, CPU data and quirks.")]
    out.append(f"Support tier: **{d['tier']}**. {TIER_TEXT[d['tier']]}\n")
    out.append("## Identification\n")
    out.append("| Item | Value |\n|---|---|")
    out.append(f"| Descriptor file | `devices/{soc}/{board}.toml` |")
    out.append(f"| SoC directory | `{soc}` |")
    out.append("| Chip ids | " + ", ".join(f"`{_hex(v)}`" for v in d["chip_ids"]) + " |")
    out.append("| Board ids | " + ", ".join(f"`{_hex(v)}`" for v in d["board_ids"]) + " |")
    out.append("\nThe firmware matches the pair (chip id, board id) read from the device tree "
               "against these ids exactly.\n")
    if d["layout"]:
        out.append("## Layout\n")
        out.append("Fallback values used only when the layout cannot be derived from the live device tree.\n")
        out.append("| Key | Value | Meaning |\n|---|---|---|")
        for k in devgen.LAYOUT_KEYS:
            out.append(f"| `{k}` | `{_hex(d['layout'][k])}` | {LAYOUT_MEANING[k]} |")
        out.append("")
    if d["cpu"]:
        out.append("## CPU data\n")
        out.append("| Key | Value | Meaning |\n|---|---|---|")
        for k in devgen.CPU_KEYS:
            if k in d["cpu"]:
                v = d["cpu"][k]
                shown = _hex(v) if k.startswith("psc_") and k != "psc_clusters" else str(v)
                out.append(f"| `{k}` | `{shown}` | {CPU_MEANING[k]} |")
        out.append("")
    out.append("## Quirks\n")
    if d["quirks"]:
        out.append("See [Named quirks](../../devices/quirks.md) for the rules.\n")
        out.append("| Quirk | Stage | Without it |\n|---|---|---|")
        for n in d["quirks"]:
            q = quirks[n]
            out.append(f"| `{n}` | {q['stage']} | {q['when_absent']} |")
        out.append("")
    else:
        out.append("No quirks are listed for this board.\n")
    text = "\n".join(out)
    if notes_md is not None and Path(notes_md).is_file():
        text = text.rstrip() + "\n\n" + Path(notes_md).read_text(encoding="utf-8").strip() + "\n"
    return text


def generate_all(root: Path) -> dict:
    root = Path(root)
    src = root / "docs-src"
    pages = {"devices/schema.md": schema(src / "_notes" / "schema-keys.md")}
    data = gen_support.load(root)
    for d in data["devices"]:
        toml_path = root / "devices" / d["soc"] / f"{d['board']}.toml"
        notes = src / "_notes" / f"{d['soc']}-{d['board']}.md"
        pages[gen_support.dev_page_path(d)] = device_page(toml_path, notes)
    pages.update(gen_support.generate_support(root))
    for fid, fam in data["families"].items():
        if fam["devices"] and any(s in data["fixtures"] for s in fam["soc_dirs"]):
            pages[f"{fid}/hardware.md"] = gen_blocks.blocks_page(root, fid)
    pages.update(gen_pages.compose_all(root))
    return pages


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=HERE.parent.parent)
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--scaffold", metavar="m<N>",
                    help="create draft hand pages for a generation listed in hardware.toml, then exit")
    a = ap.parse_args(argv)
    if a.scaffold:
        try:
            for rel in gen_pages.scaffold(a.root, a.scaffold):
                print(f"created docs-src/{rel}")
        except ValueError as e:
            print(f"scaffold: {e}", file=sys.stderr)
            return 1
        print(f"Next: add a navigation section for {a.scaffold}/ to docs-src/nav.toml, "
              "add feature statuses, then run gen_ref.py.")
        return 0
    bad = 0
    for rel, text in generate_all(a.root).items():
        p = a.root / "docs-src" / rel
        if a.check:
            if not p.is_file() or p.read_text(encoding="utf-8") != text:
                print(f"stale: {rel}")
                bad = 1
        else:
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(text, encoding="utf-8")
    return bad


if __name__ == "__main__":
    sys.exit(main())
