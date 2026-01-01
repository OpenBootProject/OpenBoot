# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The hardware blocks page of a generation, from a sanitised device-tree fixture.

load_components(devcomp_c)   the component table of openboot/src/devcomp.c, read as text
classify(compats, comps)     "green" / "yellow" / "red" and the matching component, as devcomp_match does
analyse(adt, comps)          every node below /arm-io with a compatible, classified as devanalyze.c does
blocks_page(root, fam_id)    m<N>/hardware.md

Only node names, compatible strings and a status are published: no register addresses, no property values.
The fixture of a SoC is named by `adt_fixture` in docs-src/_notes/hardware.toml. Python 3.11+.
"""
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "adtsan"))
import adtlib  # noqa: E402
import gen_support  # noqa: E402

DEVCOMP = "openboot/src/devcomp.c"
VERS = re.compile(r"static const char \*const (v_\w+)\[\]\s*=\s*\{(.*?)\};", re.S)
ROW = re.compile(r'^\s*ROW\("([^"]+)",\s*"([^"]+)",\s*"([^"]+)",\s*(v_\w+),\s*"([^"]+)",\s*(true|false),\s*(true|false)\),',
                 re.M)


def load_components(devcomp_c):
    text = Path(devcomp_c).read_text(encoding="utf-8")
    vers = {m.group(1): re.findall(r'"([^"]*)"', m.group(2)) for m in VERS.finditer(text)}
    comps = []
    for m in ROW.finditer(text):
        name, path, fam, v, src, need, reg = m.groups()
        if v not in vers:
            raise ValueError(f"{devcomp_c}: version array {v} not found")
        comps.append({"name": name, "path": path, "family": fam, "versions": vers[v], "src": src,
                      "needed": need == "true", "needs_reg": reg == "true"})
    if not comps:
        raise ValueError(f"{devcomp_c}: no component rows found")
    return comps


def classify(compats, comps):
    for c in comps:
        fam = False
        for e in compats:
            if not e:
                continue
            if e in c["versions"]:
                return "green", c
            if e.startswith(c["family"]):
                fam = True
        if fam:
            return "yellow", c
    return "red", None


def _compat_list(raw):
    return [e.decode("ascii", "replace") for e in raw.split(b"\0")] if raw else []


PATH_LITERAL = re.compile(r'"(/arm-io/[^"\s]*)"')


def load_code_paths(src_dir):
    """Patterns for the fixed /arm-io/... paths that the C sources name as string literals.

    The analyzer matches nodes by compatible string only, but much of the code reaches a block by its
    path (`adt_path_offset(adt, "/arm-io/sgx")`). A `%d` or `%u` in a literal stands for a number."""
    pats = set()
    for f in sorted(Path(src_dir).rglob("*")):
        if f.suffix not in (".c", ".h", ".S"):
            continue
        for m in PATH_LITERAL.finditer(f.read_text(encoding="utf-8", errors="ignore")):
            pats.add(re.escape(m.group(1)).replace("%d", r"\d+").replace("%u", r"\d+"))
    return [re.compile("^" + p + "$") for p in sorted(pats)]


def path_named(pats, path):
    return any(p.match(path) for p in pats)


def analyse(adt, comps, code_paths=()):
    try:
        root = adtlib.parse(adt)
    except adtlib.AdtError as e:
        raise ValueError(f"not a device tree: {e}")
    rows, seen = [], set()
    counts = {"green": 0, "yellow": 0, "red": 0}
    for path, n in root.walk():
        if not path.startswith("/arm-io/"):
            continue
        compats = [e for e in _compat_list(n.get("compatible")) if e]
        if not compats:
            continue
        colour, comp = classify(compats, comps)
        why = ""
        reg = n.get("reg")
        reg_ok = reg is not None and len(reg) >= 8 and len(reg) % 4 == 0
        if colour == "green" and comp["needs_reg"] and not reg_ok:
            colour, why = "yellow", "the node has no readable reg property"
        elif colour == "yellow":
            why = "the family is known but no listed version matches"
        if comp is not None and path.startswith(comp["path"]):
            seen.add(comp["name"])
        counts[colour] += 1
        rows.append({"path": path, "compat": compats, "colour": colour,
                     "component": comp["name"] if comp else None,
                     "src": comp["src"] if comp else None, "why": why,
                     "by_path": path_named(code_paths, path)})
    missing = [c["name"] for c in comps if c["needed"] and c["name"] not in seen]
    return dict(counts, rows=rows, needed_ok=not missing, missing=missing,
                needed=[c["name"] for c in comps if c["needed"]])


def _soc_section(soc_id, marketing, rep):
    out = [f"## {soc_id.upper()} ({marketing})\n"]
    n = rep["green"] + rep["yellow"] + rep["red"]
    out.append("| Result | Nodes |\n|---|---|")
    out.append(f"| Nodes below `/arm-io` with a compatible | {n} |")
    out.append(f"| A driver accepts the compatible (bound) | {rep['green']} |")
    out.append(f"| Version not accepted, or no readable `reg` | {rep['yellow']} |")
    out.append(f"| Compatible not in the component table | {rep['red']} |")
    ok = "all present" if rep["needed_ok"] else "missing: " + ", ".join(rep["missing"])
    out.append(f"| Needed blocks ({', '.join(rep['needed'])}) | {ok} |\n")
    greens = sorted((r for r in rep["rows"] if r["colour"] == "green"), key=lambda r: r["path"])
    out.append("### Bound nodes\n")
    out.append("| Node | Compatible | Component | Accepted in |\n|---|---|---|---|")
    for r in greens:
        out.append(f"| `{r['path']}` | `{r['compat'][0]}` | {r['component']} | `{r['src']}` |")
    out.append("")
    yellows = sorted((r for r in rep["rows"] if r["colour"] == "yellow"), key=lambda r: r["path"])
    out.append("### Nodes a driver does not accept as they are\n")
    if yellows:
        out.append("| Node | Compatible | Component | Reason |\n|---|---|---|---|")
        for r in yellows:
            out.append(f"| `{r['path']}` | `{r['compat'][0]}` | {r['component']} | {r['why']} |")
    else:
        out.append("None.")
    out.append("")
    groups = {}
    for r in rep["rows"]:
        if r["colour"] == "red":
            g = groups.setdefault(r["compat"][0], [0, 0])
            g[0] += 1
            g[1] += 1 if r["by_path"] else 0
    out.append("### Compatibles not in the analyzer's component table\n")
    out.append("First compatible of each node that no row of the component table matches, with the number "
               "of nodes. This is not a list of blocks without a driver: the analyzer looks at compatible "
               "strings only, and the code reaches much of the working hardware (the display coprocessor, "
               "the GPU, the USB controllers, the input coprocessor and others) by a fixed path instead. "
               "The last column counts the nodes whose full path appears as a string literal in "
               "`openboot/src`. A node can also be reached by a name or a relative path that this scan does "
               "not see, so an empty cell is not proof that nothing uses the node. Node names are not "
               "listed.\n")
    out.append("| Compatible | Nodes | Named by path in the code |\n|---|---|---|")
    for c, (k, kp) in sorted(groups.items(), key=lambda kv: (-kv[1][0], kv[0])):
        out.append(f"| `{c}` | {k} | {kp or ''} |")
    out.append("")
    return "\n".join(out)


def blocks_page(root, fam_id):
    root = Path(root)
    data = gen_support.load(root)
    if fam_id not in data["families"]:
        raise ValueError(f"unknown family {fam_id}")
    fam = data["families"][fam_id]
    fixtures = {s: p for s, p in data["fixtures"].items() if s in fam["soc_dirs"]}
    if not fixtures:
        raise ValueError(f"family {fam_id}: no adt_fixture in hardware.toml")
    comps = load_components(root / DEVCOMP)
    code_paths = load_code_paths(root / "openboot" / "src")
    out = [gen_support._front(f"{fam['title']} hardware blocks",
                              f"Device-tree nodes of the {fam['title']} and which of them an OpenBoot driver binds.",
                              "own-hw")]
    out.append("This page is generated from a sanitised copy of the device tree of a real machine "
               "and from the component table the firmware's analyzer uses (`openboot/src/devcomp.c`). "
               "It lists node names and compatible strings and a status. It lists no register addresses.\n")
    out.append("A node is **bound** when its compatible string equals a version that an existing driver "
               "accepts and the node has a readable `reg` property. That says a driver exists for the "
               "string. It does not say that the block is powered, enabled or working: the device tree has "
               "no status property. Whether a block works is on the [status page](status.md).\n")
    for soc in fam["soc_dirs"]:
        if soc not in fixtures:
            continue
        rep = analyse((root / fixtures[soc]).read_bytes(), comps, code_paths)
        out.append(_soc_section(soc, data["socs"][soc], rep))
    return "\n".join(out)
