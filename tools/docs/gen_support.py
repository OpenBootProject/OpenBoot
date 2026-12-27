# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Generators for the multi-device pages.

hardware_index(root)       Supported hardware: every generation, with or without a descriptor
status_words(root)         the status words and the rules behind them
family_index(root, fam)    m<N>/index.md of a generation that has a descriptor
family_page(root, fam)     m<N>/status.md: the feature matrix (identical template per generation)
device_list(root)          Device List: one row per descriptor in devices/
soc_codenames(root)        SoC Codenames: one row per SoC directory in devices/

Inputs: devices/*/*.toml (ids, tier, name), docs-src/_notes/hardware.toml (families,
marketing names) and docs-src/_notes/features.toml (per-feature status, hand-maintained).
A feature may say `works` only with an `evidence` entry naming an area of the hardware
results. Python 3.11+.
"""
import os
import re
import sys
import tomllib
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "devgen"))
import devgen  # noqa: E402

STATES = ("works", "experimental", "WIP", "not started", "-")
STATE_TEXT = {
    "works": "Observed on the device and recorded in the hardware results.",
    "experimental": "Code is in the tree; there is no published hardware result, or only a partial one.",
    "WIP": "Under active development and known to be incomplete.",
    "not started": "No code in the tree.",
    "-": "Nothing is known for this device: never run, or no descriptor.",
}
MODEL_ID = re.compile(r"^(Mac\d+,\d+)\b")

FAMILY_NAME = "Apple {title}"
# Driver streams of a generation: (file stem, title). One generic page and one page per generation each.
DRIVER_STREAMS = (("input", "Input"), ("storage", "Storage"), ("usb-c", "USB-C"), ("wifi", "Wi-Fi"),
                  ("bluetooth", "Bluetooth"), ("gpu", "GPU"), ("display", "Display"),
                  ("display-external", "External displays"), ("power", "Battery, lid and brightness"))


def rel_link(target, from_page):
    """Relative path of docs-src path `target` as seen from docs-src path `from_page`."""
    return os.path.relpath(target, os.path.dirname(from_page) or ".")


def dev_page_path(d):
    return f"{d['family']}/devices/{d['soc']}-{d['board']}.md"


def _front(title, summary, source="own-code"):
    return ("+++\n"
            f'title = "{title}"\n'
            f'summary = "{summary}"\n'
            'status = "draft"\n'
            f'facts_source = "{source}"\n'
            'last_verified = "not verified"\n'
            "+++\n\n")


def _toml(path):
    try:
        return tomllib.loads(Path(path).read_text(encoding="utf-8"))
    except (OSError, tomllib.TOMLDecodeError) as e:
        raise ValueError(f"{path}: {e}")


def _hex(v):
    return f"0x{v:x}" if v > 0xff else f"0x{v:02x}"


def load(root):
    """Merge descriptors with the hand-maintained naming data. Raises ValueError on any gap."""
    root = Path(root)
    notes = root / "docs-src" / "_notes"
    hw = _toml(notes / "hardware.toml")
    descs = devgen.load_descriptors(str(root / "devices"))
    fams = {f["id"]: dict(f, devices=[]) for f in hw.get("family", [])}
    soc_fam = {}
    for f in fams.values():
        for s in f["soc_dirs"]:
            soc_fam[s] = f["id"]
    soc_names = {s["id"]: s["marketing"] for s in hw.get("soc", [])}
    fixtures = {s["id"]: s["adt_fixture"] for s in hw.get("soc", []) if s.get("adt_fixture")}
    dev_names = {d["key"]: d["marketing"] for d in hw.get("device", [])}
    dev_soc = {d["key"]: d["soc_marketing"] for d in hw.get("device", []) if d.get("soc_marketing")}
    devices = []
    for d in descs:
        key = f"{d['soc']}/{d['board']}"
        if d["soc"] not in soc_fam:
            raise ValueError(f"devices/{key}.toml: SoC directory '{d['soc']}' is in no family of hardware.toml")
        if d["soc"] not in soc_names or key not in dev_names:
            raise ValueError(f"devices/{key}.toml: no marketing entry in hardware.toml")
        m = MODEL_ID.match(d["name"])
        dev = dict(d, key=key, family=soc_fam[d["soc"]], marketing=dev_names[key],
                   soc_marketing=dev_soc.get(key, soc_names[d["soc"]]), model_id=m.group(1) if m else "-",
                   board_product=d["board"][:1].upper() + d["board"][1:])
        devices.append(dev)
        fams[dev["family"]]["devices"].append(dev)
    return {"families": fams, "devices": devices, "socs": soc_names, "fixtures": fixtures, "root": root,
            "features": _toml(notes / "features.toml")}


def render_slug(text):
    """Heading anchor, the same rule as render.slugify (a test keeps them equal)."""
    return re.sub(r"[^a-z0-9]+", "-", text.lower()).strip("-") or "section"


def hw_results_path(fam_id):
    """docs-src path of the hardware results page of a generation."""
    return f"{fam_id}/hardware-results.md"


def _hw_results_files(root):
    return sorted((Path(root) / "docs-src").glob("*/hardware-results.md"))


def _check_hw_results(root, evidence):
    """Evidence areas that no hardware-results page records. A missing page is an error."""
    files = _hw_results_files(root)
    if not files:
        raise ValueError("features.toml: no docs-src/<generation>/hardware-results.md: "
                         "'works' needs the hardware results page it cites")
    heads = set()
    for p in files:
        heads |= {ln[3:].strip() for ln in p.read_text(encoding="utf-8").splitlines()
                  if ln.startswith("## ")}
    return [e for e in evidence if e not in heads]


def evidence_link(fam_id, area, from_page):
    """Markdown link to an area of the generation's hardware results page."""
    target = f"{rel_link(hw_results_path(fam_id), from_page)}#{render_slug(area)}"
    return f'[Hardware results, area "{area}"]({target})'


def _validate(data):
    feats = data["features"]
    keys = {d["key"] for d in data["devices"]}
    groups = {g["id"] for g in feats.get("group", [])}
    seen, evidence = set(), []
    for f in feats.get("feature", []):
        fid = f.get("id")
        if fid in seen:
            raise ValueError(f"features.toml: duplicate feature {fid}")
        seen.add(fid)
        if f.get("group") not in groups:
            raise ValueError(f"features.toml: {fid}: unknown group")
        status = f.get("status", {})
        for dev, cell in status.items():
            if dev not in keys:
                raise ValueError(f"features.toml: {fid}: '{dev}' has no descriptor")
            st = cell.get("state")
            if st not in STATES:
                raise ValueError(f"features.toml: {fid}/{dev}: state {st!r} not in {STATES}")
            if st == "works":
                if not cell.get("evidence"):
                    raise ValueError(f"features.toml: {fid}/{dev}: 'works' needs evidence "
                                     "(a hardware-results area)")
                evidence.append(cell["evidence"])
        for k in keys - set(status):
            raise ValueError(f"features.toml: {fid}: no status for {k}")
    missing = _check_hw_results(data["root"], evidence)
    if missing:
        raise ValueError(f"features.toml: evidence areas not in the hardware results: {sorted(set(missing))}")


def _row_dev_link(d, from_page):
    return f"[{d['name']}]({rel_link(dev_page_path(d), from_page)})"


def _page_exists(root, rel):
    root = Path(root)
    return ((root / "docs-src" / rel).is_file()
            or (root / "docs-src" / "_notes" / "pages" / rel).is_file())


def feature_page(root, feat, fam_id):
    """Root-relative page a feature row points to for this generation, or None."""
    page = feat.get("page")
    if not page:
        return None
    page = page.replace("{gen}", fam_id)
    return page if _page_exists(root, page) else None


def device_list(root):
    data = load(root)
    out = [_front("Device List",
                  "Every machine that has a descriptor in devices/: marketing name, model id, board product, board id and SoC.")]
    out.append("One row per descriptor file in `devices/`. The list is generated; a machine "
               "without a descriptor is not listed and is reported by the firmware as unknown. "
               "A dash means the value is not known to the project.\n")
    out.append("| Marketing name | Model id | Board product | Board id | SoC | Chip id | Tier | Page |")
    out.append("|---|---|---|---|---|---|---|---|")
    for d in sorted(data["devices"], key=lambda x: x["key"]):
        out.append("| {m} | {mid} | {bp} | {bid} | {soc} | {cid} | {tier} | {pg} |".format(
            m=d["marketing"] if d["marketing"] != "unknown" else "-",
            mid=d["model_id"], bp=d["board_product"],
            bid=", ".join(f"`{_hex(v)}`" for v in d["board_ids"]),
            soc=d["soc"].upper(),
            cid=", ".join(f"`{_hex(v)}`" for v in d["chip_ids"]),
            tier=d["tier"], pg=_row_dev_link(d, "hardware/device-list.md")))
    out.append("\nThe model id is the part of the descriptor name that reads `MacNN,N`. "
               "The board id is the number the firmware reads from the device tree and matches "
               "exactly (see [Device configuration](../devices/model.md)).\n")
    return "\n".join(out)


def soc_codenames(root):
    data = load(root)
    out = [_front("SoC Codenames",
                  "The SoC identifiers used by the descriptors, their chip ids and marketing names.")]
    out.append("The name of a directory under `devices/` is the SoC identifier. "
               "The chip id is the number the device tree reports. "
               "Only SoCs that have a descriptor are listed.\n")
    out.append("| SoC | Chip id | Marketing name | Family | Descriptors |")
    out.append("|---|---|---|---|---|")
    socs = {}
    for d in data["devices"]:
        socs.setdefault(d["soc"], []).append(d)
    notes = []
    for soc in sorted(socs):
        ds = socs[soc]
        fam = data["families"][ds[0]["family"]]["title"]
        ids = sorted({v for d in ds for v in d["chip_ids"]})
        mk = data["socs"][soc]
        shown = ", ".join(dict.fromkeys(d["soc_marketing"] for d in ds))
        if mk == "unknown":
            shown = "unknown"
            notes.append(f"{soc.upper()}: never seen on real hardware, so its marketing name is not known.")
        out.append("| {s} | {c} | {m} | {f} | {n} |".format(
            s=soc.upper(), c=", ".join(f"`{_hex(v)}`" for v in ids), m=shown, f=fam,
            n=", ".join(f"`devices/{d['key']}.toml`" for d in ds)))
    out.append("")
    for n in notes:
        out.append(f"- {n}")
    out.append("")
    return "\n".join(out)


def _note_registry():
    notes = []

    def add(text):
        if text not in notes:
            notes.append(text)
        return notes.index(text) + 1
    return notes, add


def _fam_devices(data, fam_id):
    if fam_id not in data["families"]:
        raise ValueError(f"unknown family {fam_id}")
    return data["families"][fam_id]


def _soc_list(f):
    return ", ".join(dict.fromkeys(f"{d['soc'].upper()} ({d['tier']})" for d in f["devices"]))


def family_page(root, fam_id):
    """m<N>/status.md. Only generated for a family that has a descriptor."""
    data = load(root)
    _validate(data)
    fam = _fam_devices(data, fam_id)
    devs = fam["devices"]
    if not devs:
        raise ValueError(f"family {fam_id} has no descriptor, so it has no status page")
    me = f"{fam_id}/status.md"
    feats = data["features"]
    out = [_front(f"{fam['title']} status",
                  f"Feature support of the {fam['title']}: which hardware blocks work, per device, with footnotes.",
                  "own-hw")]
    out.append(f"This page lists the state of each hardware block on the devices of the {fam['title']} "
               "that have a descriptor. The status words are defined in "
               "[Status words](../hardware/status-words.md). Statements come from the hardware results and "
               "from the code in the tree. The project gives no ETAs.\n")
    out.append("## Devices\n")
    out.append("| Device | SoC | Chip id | Board id | Tier |\n|---|---|---|---|---|")
    for d in devs:
        out.append(f"| {_row_dev_link(d, me)} | {d['soc'].upper()} ({d['soc_marketing']}) | "
                   f"{', '.join('`' + _hex(v) + '`' for v in d['chip_ids'])} | "
                   f"{', '.join('`' + _hex(v) + '`' for v in d['board_ids'])} | {d['tier']} |")
    out.append("")
    out.append("## Feature matrix\n")
    heads = [d["name"] for d in devs]
    notes, add = _note_registry()

    def table(rows):
        t = ["| Feature | " + " | ".join(heads) + " |", "|---|" + "---|" * len(heads)]
        t += rows
        return t

    out.append("Each row is a hardware block or function. A footnote number follows the status when "
               "the page has something to add.\n")
    out.append("\n".join(table(["| Descriptor tier | " + " | ".join(d["tier"] for d in devs) + " |"])))
    out.append("")
    for g in feats.get("group", []):
        rows = []
        for f in feats.get("feature", []):
            if f["group"] != g["id"]:
                continue
            target = feature_page(root, f, fam_id)
            name = f"[{f['name']}]({rel_link(target, me)})" if target else f["name"]
            cells = []
            for d in devs:
                c = f["status"][d["key"]]
                txt = c["state"]
                parts = []
                if c["state"] == "works":
                    parts.append(evidence_link(fam_id, c["evidence"], me) + ".")
                if c.get("note"):
                    parts.append(c["note"])
                if parts:
                    txt += f" [{add(' '.join(parts))}]"
                cells.append(txt)
            rows.append(f"| {name} | " + " | ".join(cells) + " |")
        out.append(f"### {g['title']}\n")
        out.append("\n".join(table(rows)))
        out.append("")
    out.append("## Notes\n")
    if notes:
        for i, n in enumerate(notes, 1):
            out.append(f"{i}. {n}")
    else:
        out.append("No notes.")
    out.append("")
    return "\n".join(out)


def status_block(root, fam_id, page):
    """The `@status@` block of a generation driver page: the feature rows whose page is `page`."""
    data = load(root)
    _validate(data)
    fam = _fam_devices(data, fam_id)
    rows = [f for f in data["features"].get("feature", [])
            if f.get("page", "").replace("{gen}", fam_id) == page]
    if not rows:
        raise ValueError(f"{page}: no feature in features.toml points to this page")
    out = []
    for d in fam["devices"]:
        out.append(f"Device {d['name']} (descriptor tier {d['tier']}):\n")
        out.append("| Feature | State | Evidence and notes |\n|---|---|---|")
        for f in rows:
            c = f["status"][d["key"]]
            ev = []
            if c["state"] == "works":
                ev.append(evidence_link(fam_id, c["evidence"], page) + ".")
            if c.get("note"):
                ev.append(c["note"])
            out.append(f"| {f['name']} | {c['state']} | {' '.join(ev) or '-'} |")
        out.append("")
    out.append("The words are defined in [Status words](../../hardware/status-words.md). The full matrix is "
               "on the [status page](../status.md).")
    return "\n".join(out)


def family_index(root, fam_id):
    """m<N>/index.md: SoCs, devices, tier, a count of states and the pages of the generation."""
    data = load(root)
    _validate(data)
    fam = _fam_devices(data, fam_id)
    devs = fam["devices"]
    if not devs:
        raise ValueError(f"family {fam_id} has no descriptor, so it has no index page")
    me = f"{fam_id}/index.md"
    out = [_front(FAMILY_NAME.format(title=fam["title"]),
                  f"The {fam['title']} in OpenBoot: SoCs, devices with a descriptor, support tier and the pages of this generation.")]
    out.append(f"This is the entry page of everything that is specific to the {fam['title']}. "
               "Generic pages describe mechanisms; the hardware reality of this generation is here.\n")
    out.append("## SoCs and devices\n")
    out.append("| SoC | Marketing name | Device | Board id | Tier |\n|---|---|---|---|---|")
    for d in devs:
        mk = d["soc_marketing"]
        out.append(f"| {d['soc'].upper()} | {mk} | {_row_dev_link(d, me)} | "
                   f"{', '.join('`' + _hex(v) + '`' for v in d['board_ids'])} | {d['tier']} |")
    out.append("")
    out.append("## State in one line\n")
    feats = data["features"].get("feature", [])
    for d in devs:
        counts = {}
        for f in feats:
            st = f["status"][d["key"]]["state"]
            counts[st] = counts.get(st, 0) + 1
        txt = ", ".join(f"{counts[s]} {s if s != '-' else 'nothing known (-)'}" for s in STATES if s in counts)
        out.append(f"- {d['name']}: {txt} ({len(feats)} features). Details on the [status page](status.md).")
    out.append("")
    out.append("## Pages of this generation\n")
    pages = [("status.md", "Status", "feature matrix per device"),
             ("hardware-results.md", "Hardware results", "what was observed on real hardware, by area"),
             ("hardware.md", "Hardware blocks", "device-tree nodes and the drivers that bind them"),
             ("boot.md", "Boot and bring-up", "what the boot path does on this generation"),
             ("platform.md", "Platform blocks", "interrupt controller, IOMMU, memory controller, coprocessors"),
             ("cpu-power.md", "CPU and power", "cores, frequency, memory scaling, thermal")]
    pages += [(f"drivers/{n}.md", t, "driver stream") for n, t in DRIVER_STREAMS]
    out.append("| Page | Content |\n|---|---|")
    has_fixture = any(sc in data["fixtures"] for sc in fam["soc_dirs"])
    for rel, title, what in pages:
        generated_here = rel == "status.md" or (rel == "hardware.md" and has_fixture)
        if generated_here or _page_exists(root, f"{fam_id}/{rel}"):
            out.append(f"| [{title}]({rel}) | {what} |")
    out.append("")
    return "\n".join(out)


def status_words(root):
    data = load(root)
    _validate(data)
    out = [_front("Status words",
                  "The status words used for each hardware block and the rules for when a block may be called working.")]
    out.append("Every generation page and every device row uses these words and no others.\n")
    out.append("| Word | Meaning |\n|---|---|")
    for s in STATES:
        out.append(f"| `{s}` | {STATE_TEXT[s]} |")
    out.append("")
    out.append("## Rules\n")
    out.append("- `works` is only used for behaviour recorded in the hardware results, and the "
               "footnote names the area. A passing host test does not make a block `works` "
               "(see [Hardware facts policy](../facts/policy.md)).")
    out.append("- A feature is judged per device. A result on one device says nothing about another "
               "device of the same generation.")
    out.append("- Each page lists what is known today. There are no ETAs and no promises; see the "
               "[FAQ](../project/faq.md).")
    out.append("- To add a generation or a device, see [Adding a generation](../developers/add-a-generation.md), "
               "[Adding a device](../devices/add-a-device.md) and "
               "[Help wanted](../developers/help-wanted.md).")
    out.append("")
    return "\n".join(out)


def hardware_index(root):
    data = load(root)
    _validate(data)
    out = [_front("Supported hardware",
                  "Every Apple silicon generation OpenBoot knows about, which have a descriptor, and where the pages of each are.")]
    out.append("OpenBoot is meant to support many Apple silicon devices. Support is added by "
               "[device descriptors](../devices/model.md), not by editing core code. A generation "
               "that has a descriptor has its own section of pages. A generation without one is "
               "listed here and nowhere else.\n")
    out.append("## Generations\n")
    out.append("| Generation | SoCs with a descriptor | Pages |\n|---|---|---|")
    for f in data["families"].values():
        if f["devices"]:
            out.append(f"| {f['title']} | {_soc_list(f)} | [{f['title']}](../{f['id']}/index.md) |")
        else:
            out.append(f"| {f['title']} | no descriptor yet | - |")
    out.append("")
    out.append("The machines are in the [Device List](device-list.md), the identifiers in the "
               "[SoC Codenames](soc-codenames.md), the words used for each block in the "
               "[Status words](status-words.md). To add a generation, see "
               "[Adding a generation](../developers/add-a-generation.md).\n")
    return "\n".join(out)


def generate_support(root):
    data = load(root)
    pages = {"hardware/index.md": hardware_index(root),
             "hardware/status-words.md": status_words(root),
             "hardware/device-list.md": device_list(root),
             "hardware/soc-codenames.md": soc_codenames(root)}
    for fid, fam in data["families"].items():
        if fam["devices"]:
            pages[f"{fid}/index.md"] = family_index(root, fid)
            pages[f"{fid}/status.md"] = family_page(root, fid)
    return pages
