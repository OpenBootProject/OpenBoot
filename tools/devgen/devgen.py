#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Device table generator: devices/<soc>/<board>.toml -> C source of the compiled-in table.

Stdlib only (tomllib, Python 3.11+). Schema: docs/device-config/schema.md.
Also reads devices/quirks.toml (the named quirks, bit = row order) and emits quirk_ids.h next to the table.
Usage: devgen.py --devices DIR --out FILE        generate the table only
       devgen.py --devices DIR --out-dir DIR     generate devtable_data.c and quirk_ids.h (a file is rewritten only when its content changed)
       devgen.py --devices DIR --check           validate only
       --quirks FILE                             default <devices>/quirks.toml
"""
import argparse
import os
import re
import sys
import tomllib

MAX_IDS = 8
MAX_QUIRKS = 8
TIERS = {"supported": "DEVTABLE_TIER_SUPPORTED", "experimental": "DEVTABLE_TIER_EXPERIMENTAL"}
HAVE_LAYOUT, HAVE_MASK_STRIDE, HAVE_PSC = 1, 2, 4

LAYOUT_KEYS = ("dram_base", "dram_end", "island_anchor", "lifeline_log_base", "dbg_base")
PSC_KEYS = ("psc_base", "psc_cluster_stride", "psc_clusters")
CPU_KEYS = ("mask_stride",) + PSC_KEYS
DEVICE_KEYS = ("name", "soc", "tier", "chip_ids", "board_ids")
NAME_RE = re.compile(r"^[a-z0-9]+$")
QUIRK_RE = re.compile(r"^[a-z0-9-]+$")
MAX_ALL_QUIRKS = 32
QUIRK_KEYS = ("name", "stage", "summary", "when_absent")


class DevgenError(Exception):
    pass


def _int(v, bits, what, lo=0):
    if isinstance(v, bool) or not isinstance(v, int):
        raise DevgenError(f"{what}: must be an integer")
    if v < lo or v >= (1 << bits):
        raise DevgenError(f"{what}: {v:#x} out of range ({lo:#x}..{(1 << bits) - 1:#x})")
    return v


def _table(d, name, allowed, required=True):
    t = d.get(name)
    if t is None:
        if required:
            raise DevgenError(f"missing table [{name}]")
        return {}
    if not isinstance(t, dict):
        raise DevgenError(f"[{name}] must be a table")
    for k in t:
        if k not in allowed:
            raise DevgenError(f"[{name}]: unknown key '{k}'")
    return t


def _id_list(t, key, what):
    v = t.get(key)
    if not isinstance(v, list) or not 1 <= len(v) <= MAX_IDS:
        raise DevgenError(f"{what}: {key} must be an array of 1..{MAX_IDS} integers")
    out = [_int(x, 32, f"{what}: {key}") for x in v]
    if len(set(out)) != len(out):
        raise DevgenError(f"{what}: {key} has duplicates")
    return out


def parse_quirks(data):
    """Validate the parsed quirks.toml; return the rows in file order."""
    for k in data:
        if k != "quirk":
            raise DevgenError(f"unknown table [{k}]")
    rows = data.get("quirk", [])
    if not isinstance(rows, list) or not rows:
        raise DevgenError("no [[quirk]] rows")
    if len(rows) > MAX_ALL_QUIRKS:
        raise DevgenError(f"more than {MAX_ALL_QUIRKS} quirks (the mask is 32 bits)")
    out, seen = [], set()
    for r in rows:
        if not isinstance(r, dict):
            raise DevgenError("[[quirk]] must be a table")
        for k in r:
            if k not in QUIRK_KEYS:
                raise DevgenError(f"[[quirk]]: unknown key '{k}'")
        for k in QUIRK_KEYS:
            if not isinstance(r.get(k), str) or not r[k].strip():
                raise DevgenError(f"[[quirk]] {r.get('name', '?')}: missing or empty '{k}'")
        if not QUIRK_RE.match(r["name"]):
            raise DevgenError(f"[[quirk]]: bad quirk name {r['name']!r} (use [a-z0-9-]+)")
        if r["name"] in seen:
            raise DevgenError(f"[[quirk]]: duplicate quirk name '{r['name']}'")
        seen.add(r["name"])
        out.append({k: r[k] for k in QUIRK_KEYS})
    return out


def load_quirks(path):
    try:
        with open(path, "rb") as f:
            return parse_quirks(tomllib.load(f))
    except (OSError, DevgenError, tomllib.TOMLDecodeError) as e:
        raise DevgenError(f"{path}: {e}")


def quirk_macro(name):
    return "QUIRK_" + name.upper().replace("-", "_")


def parse_descriptor(data, soc_dir, board, known=None):
    """Validate one parsed TOML document; return a plain dict. known: the quirk names of quirks.toml (None = not checked)."""
    for k in data:
        if k not in ("device", "layout", "cpu", "quirks"):
            raise DevgenError(f"unknown table [{k}]")
    dev = _table(data, "device", DEVICE_KEYS)
    for k in DEVICE_KEYS:
        if k not in dev:
            raise DevgenError(f"[device]: missing key '{k}'")
    name = dev["name"]
    if not isinstance(name, str) or not 1 <= len(name) <= 47 or not all(0x20 <= ord(c) < 0x7f and c != '"' and c != "\\" for c in name):
        raise DevgenError("[device]: name must be 1..47 printable ASCII characters without quote or backslash")
    soc = dev["soc"]
    if not isinstance(soc, str) or not NAME_RE.match(soc):
        raise DevgenError("[device]: soc must match [a-z0-9]+")
    if soc != soc_dir:
        raise DevgenError(f"[device]: soc '{soc}' does not match directory '{soc_dir}'")
    if not NAME_RE.match(board):
        raise DevgenError(f"file name '{board}' must match [a-z0-9]+")
    tier = dev["tier"]
    if tier not in TIERS:
        raise DevgenError(f"[device]: tier must be one of {sorted(TIERS)} (tier unknown has no descriptor)")
    d = {"name": name, "soc": soc, "board": board, "tier": tier, "have": 0,
         "chip_ids": _id_list(dev, "chip_ids", "[device]"),
         "board_ids": _id_list(dev, "board_ids", "[device]"),
         "layout": {}, "cpu": {}, "quirks": []}

    lay = _table(data, "layout", LAYOUT_KEYS, required=False)
    if lay:
        miss = [k for k in LAYOUT_KEYS if k not in lay]
        if miss:
            raise DevgenError(f"[layout]: all five keys or none; missing {miss}")
        d["layout"] = {k: _int(lay[k], 64, f"[layout] {k}") for k in LAYOUT_KEYS}
        L = d["layout"]
        if L["dram_base"] >= L["dram_end"]:
            raise DevgenError("[layout]: dram_base must be below dram_end")
        for k in ("island_anchor", "lifeline_log_base", "dbg_base"):
            if not L["dram_base"] <= L[k] <= L["dram_end"]:
                raise DevgenError(f"[layout]: {k} lies outside DRAM")
        d["have"] |= HAVE_LAYOUT

    cpu = _table(data, "cpu", CPU_KEYS, required=False)
    if "mask_stride" in cpu:
        d["cpu"]["mask_stride"] = _int(cpu["mask_stride"], 32, "[cpu] mask_stride", lo=1)
        if d["cpu"]["mask_stride"] > 32:
            raise DevgenError("[cpu]: mask_stride above 32")
        d["have"] |= HAVE_MASK_STRIDE
    psc = [k for k in PSC_KEYS if k in cpu]
    if psc:
        if len(psc) != len(PSC_KEYS):
            raise DevgenError(f"[cpu]: psc_* keys are all or none; have {psc}")
        d["cpu"]["psc_base"] = _int(cpu["psc_base"], 64, "[cpu] psc_base", lo=1)
        d["cpu"]["psc_cluster_stride"] = _int(cpu["psc_cluster_stride"], 64, "[cpu] psc_cluster_stride", lo=1)
        d["cpu"]["psc_clusters"] = _int(cpu["psc_clusters"], 32, "[cpu] psc_clusters", lo=1)
        if d["cpu"]["psc_clusters"] > 16:
            raise DevgenError("[cpu]: psc_clusters above 16")
        d["have"] |= HAVE_PSC

    q = _table(data, "quirks", ("names",), required=False)
    names = q.get("names", [])
    if not isinstance(names, list) or len(names) > MAX_QUIRKS:
        raise DevgenError(f"[quirks]: names must be an array of at most {MAX_QUIRKS} strings")
    for n in names:
        if not isinstance(n, str) or not QUIRK_RE.match(n):
            raise DevgenError(f"[quirks]: bad quirk name {n!r} (use [a-z0-9-]+)")
    if len(set(names)) != len(names):
        raise DevgenError("[quirks]: duplicate quirk name")
    for n in names:
        if known is not None and n not in known:
            raise DevgenError(f"[quirks]: unknown quirk '{n}' (not in quirks.toml)")
    d["quirks"] = list(names)
    return d


def load_descriptors(root, known=None):
    out = []
    if not os.path.isdir(root):
        raise DevgenError(f"{root}: not a directory")
    for soc in sorted(os.listdir(root)):
        sd = os.path.join(root, soc)
        if not os.path.isdir(sd):
            continue
        for fn in sorted(os.listdir(sd)):
            if not fn.endswith(".toml"):
                continue
            path = os.path.join(sd, fn)
            try:
                with open(path, "rb") as f:
                    data = tomllib.load(f)
                out.append(parse_descriptor(data, soc, fn[:-5], known))
            except (DevgenError, tomllib.TOMLDecodeError) as e:
                raise DevgenError(f"{path}: {e}")
    return cross_check(out)


def cross_check(descs):
    if not descs:
        raise DevgenError("no descriptors found")
    seen = {}
    bychip = {}
    for d in descs:
        where = f"{d['soc']}/{d['board']}"
        for c in d["chip_ids"]:
            for b in d["board_ids"]:
                if (c, b) in seen:
                    raise DevgenError(f"{where}: (chip {c:#x}, board {b:#x}) already claimed by {seen[(c, b)]}")
                seen[(c, b)] = where
            if c in bychip:
                o = bychip[c]
                if (o["layout"], o["cpu"], o["have"]) != (d["layout"], d["cpu"], d["have"]):
                    raise DevgenError(f"{where}: chip {c:#x} is shared with {o['soc']}/{o['board']} but [layout]/[cpu] differ (SoC-level data)")
            else:
                bychip[c] = d
    return descs


def _hex(v, suffix="ULL"):
    return f"{v:#x}{suffix}"


def _ids(v):
    return "{" + ", ".join(_hex(x, "U") for x in v) + "}"


def quirk_mask(d, quirks):
    bits = {q["name"]: i for i, q in enumerate(quirks)}
    return sum(1 << bits[n] for n in d["quirks"])


def generate_header(quirks):
    o = ["/* Generated by tools/devgen/devgen.py from devices/quirks.toml: do not edit. Bit = row order of the file. */",
         "#ifndef QUIRK_IDS_H", "#define QUIRK_IDS_H", ""]
    for i, q in enumerate(quirks):
        o.append(f"#define {quirk_macro(q['name'])} (1u << {i}) /* {q['name']}, stage {q['stage']} */")
    o += ["", "#endif", ""]
    return "\n".join(o)


def generate(descs, quirks):
    o = ["/* Generated by tools/devgen/devgen.py from the device descriptors: do not edit. */",
         '#include "devtable.h"', "",
         "const struct devtable_entry devtable_entries[] = {"]
    for d in sorted(descs, key=lambda d: (d["soc"], d["board"])):
        L, C = d["layout"], d["cpu"]
        have = " | ".join(n for n, b in (("DEVTABLE_HAVE_LAYOUT", HAVE_LAYOUT), ("DEVTABLE_HAVE_MASK_STRIDE", HAVE_MASK_STRIDE), ("DEVTABLE_HAVE_PSC", HAVE_PSC)) if d["have"] & b) or "0"
        o.append("    {")
        o.append(f'        .name = "{d["name"]}", .soc = "{d["soc"]}", .board = "{d["board"]}", .tier = {TIERS[d["tier"]]},')
        o.append(f'        .n_chip_ids = {len(d["chip_ids"])}, .chip_ids = {_ids(d["chip_ids"])},')
        o.append(f'        .n_board_ids = {len(d["board_ids"])}, .board_ids = {_ids(d["board_ids"])},')
        o.append(f"        .have = {have},")
        if L:
            o.append("        " + ", ".join(f".{k} = {_hex(L[k])}" for k in LAYOUT_KEYS) + ",")
        if "mask_stride" in C:
            o.append(f'        .mask_stride = {_hex(C["mask_stride"], "U")},')
        if "psc_base" in C:
            o.append(f'        .psc_base = {_hex(C["psc_base"])}, .psc_cluster_stride = {_hex(C["psc_cluster_stride"])}, .psc_clusters = {_hex(C["psc_clusters"], "U")},')
        o.append(f'        .n_quirks = {len(d["quirks"])}, .quirks = {{' + ", ".join(f'"{q}"' for q in d["quirks"]) + "},")
        o.append(f'        .quirk_mask = {_hex(quirk_mask(d, quirks), "U")},')
        o.append("    },")
    o.append("};")
    o.append(f"const unsigned devtable_entries_n = {len(descs)};")
    o.append("")
    return "\n".join(o)


def write_if_changed(path, text):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    try:
        with open(path) as f:
            if f.read() == text:
                return
    except OSError:
        pass
    with open(path, "w") as f:
        f.write(text)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--devices", required=True)
    ap.add_argument("--quirks")
    ap.add_argument("--out")
    ap.add_argument("--out-dir")
    ap.add_argument("--check", action="store_true")
    a = ap.parse_args(argv)
    try:
        quirks = load_quirks(a.quirks or os.path.join(a.devices, "quirks.toml"))
        descs = load_descriptors(a.devices, [q["name"] for q in quirks])
    except DevgenError as e:
        print(f"devgen: {e}", file=sys.stderr)
        return 1
    if a.out:
        write_if_changed(a.out, generate(descs, quirks))
    if a.out_dir:
        write_if_changed(os.path.join(a.out_dir, "devtable_data.c"), generate(descs, quirks))
        write_if_changed(os.path.join(a.out_dir, "quirk_ids.h"), generate_header(quirks))
    if not (a.out or a.out_dir or a.check):
        ap.error("need --out, --out-dir or --check")
    return 0


if __name__ == "__main__":
    sys.exit(main())
