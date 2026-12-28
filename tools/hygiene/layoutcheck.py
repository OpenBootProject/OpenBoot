#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Check the repository layout and ratchet SoC names in common code.

usage: layoutcheck.py [--root DIR] [--record]

Works on `git ls-files` of the root and reads tools/hygiene/layout.toml:

  a. every first path component below win/ is in [win].entries, and a group directory holds driver directories only;
  a2. every first path component below shared/ is in [shared].entries, and no C file there has a relative "../" include;
  b. every first-level directory below openboot/src is in [openboot_src].dirs;
  c. ratchet: a tracked text file in the [ratchet] scope (outside the exempt directories) that names a SoC id or the board
     id must be listed in [ratchet].files; a listed file that no longer names one must be removed from the list, so the
     list only shrinks. Compatible strings such as "apcie,t6040" do not count, so common code binds new SoCs by
     compatible. New SoC code goes under openboot/src/soc/<soc>/;
  d. a tracked file under openboot/src or uefi/OpenBootPkg whose basename carries a SoC id and that is not below a soc/
     directory must be in [soc_named].allowed.

--record prints the current ratchet set and the SoC-named set in TOML (one-time initial recording).
Exit 0 on PASS, 1 on FAIL.
"""
import argparse
import os
import re
import subprocess
import sys
import tomllib

SOC_ID = re.compile(r"(?<![,A-Za-z0-9])[Tt](?:60[0-9]{2}|8[0-9]{3})(?![0-9A-Za-z])")
BOARD_ID = re.compile(r"(?i)(?<![A-Za-z0-9])j716s?(?![A-Za-z0-9])")
NAME_ID = re.compile(r"(_t[0-9]{4})|(^t[0-9]{4}[_.])")
UP_INCLUDE = re.compile(r'(?m)^\s*#\s*include\s+"\.\./')
NAME_SCOPE = ("openboot/src/", "uefi/OpenBootPkg/")


def tracked(root):
    out = subprocess.run(["git", "-C", root, "ls-files", "-z"], check=True, capture_output=True).stdout
    return [p for p in out.decode("utf-8", "surrogateescape").split("\0") if p]


def read_text(root, path):
    try:
        with open(os.path.join(root, path), "rb") as f:
            data = f.read()
    except OSError:
        return None
    if b"\0" in data:
        return None
    return data.decode("utf-8", "replace")


def ratchet_set(root, files, scope, exempt):
    found = set()
    for p in files:
        if not any(p.startswith(s.rstrip("/") + "/") for s in scope):
            continue
        if any(p.startswith(e.rstrip("/") + "/") for e in exempt):
            continue
        text = read_text(root, p)
        if text is not None and (SOC_ID.search(text) or BOARD_ID.search(text)):
            found.add(p)
    return found


def soc_named_set(files):
    found = set()
    for p in files:
        if not p.startswith(NAME_SCOPE):
            continue
        if "soc" in p.split("/")[:-1]:
            continue
        if NAME_ID.search(os.path.basename(p)):
            found.add(p)
    return found


def toml_list(name, items):
    lines = ["%s = [" % name] + ['  "%s",' % i for i in sorted(items)] + ["]"]
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default=None)
    ap.add_argument("--record", action="store_true")
    a = ap.parse_args()
    root = a.root or subprocess.run(["git", "rev-parse", "--show-toplevel"], check=True, capture_output=True,
                                    text=True).stdout.strip()
    with open(os.path.join(root, "tools/hygiene/layout.toml"), "rb") as f:
        cfg = tomllib.load(f)
    files = tracked(root)
    scope = cfg["ratchet"]["scope"]
    exempt = cfg["ratchet"]["exempt"]
    cur = ratchet_set(root, files, scope, exempt)
    named = soc_named_set(files)
    if a.record:
        print("[ratchet]\n" + toml_list("files", cur))
        print("\n[soc_named]\n" + toml_list("allowed", named))
        return 0
    bad = []
    win_ok = set(cfg["win"]["entries"])
    for p in files:
        if p.startswith("win/"):
            top = p.split("/")[1]
            if top not in win_ok:
                bad.append("%s: new entry win/%s is not in layout.toml [win]: a new directory is a reviewed change" % (p, top))
            elif top not in ("README.md", "apps") and len(p.split("/")) < 4:
                bad.append("%s: win/%s is a group: a driver goes in win/%s/<driver>/" % (p, top, top))
    shared_ok = set(cfg["shared"]["entries"])
    for p in files:
        if not p.startswith("shared/"):
            continue
        top = p.split("/")[1]
        if top not in shared_ok:
            bad.append("%s: new entry shared/%s is not in layout.toml [shared]: a new directory is a reviewed change" % (p, top))
        if p.endswith((".c", ".h")) and UP_INCLUDE.search(read_text(root, p) or ""):
            bad.append("%s: shared code includes a relative path outside its directory" % p)
    dirs_ok = set(cfg["openboot_src"]["dirs"])
    for p in files:
        parts = p.split("/")
        if p.startswith("openboot/src/") and len(parts) > 3 and parts[2] not in dirs_ok:
            bad.append("%s: new directory openboot/src/%s is not in layout.toml [openboot_src]" % (p, parts[2]))
    listed = set(cfg["ratchet"]["files"])
    tracked_set = set(files)
    for p in sorted(cur - listed):
        bad.append("%s: names a SoC or board id outside openboot/src/soc: put SoC-specific code under "
                   "openboot/src/soc/<soc>/, see openboot/src/soc/README.md" % p)
    for p in sorted(listed - cur):
        why = "no longer names a SoC or board id" if p in tracked_set else "no longer tracked"
        bad.append("%s: %s: remove it from the list in layout.toml: the list only shrinks" % (p, why))
    allowed = set(cfg["soc_named"]["allowed"])
    for p in sorted(named - allowed):
        bad.append("%s: file name carries a SoC id outside a soc/ directory: move it under openboot/src/soc/<soc>/" % p)
    for p in sorted(allowed - named):
        bad.append("%s: is no longer a SoC-named file outside soc/: remove it from [soc_named].allowed" % p)
    for line in sorted(set(bad)):
        print(line)
    print("layoutcheck: " + ("FAIL" if bad else "PASS"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
