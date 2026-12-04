#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Extract trackpad and N1 firmware from the pinned restore bundle (preferred) or the user's own macOS files.

usage: obfwextract.py (--bundle DIR | --preboot DIR | --dir DIR) --board j716s --out DIR
         [--allow manifest.json --macos-build BUILD] [--only tp|n1] [--accept-unlisted]

--bundle DIR   the directory the installer fetched the pinned bundle members into (tools/obinstall restore_bundle).
               The source digests must be in firmware_allow[BUILD]: --allow and --macos-build are required and
               --accept-unlisted is ignored, so nothing from a bundle is extracted unless it is pinned.
--preboot DIR  fallback from the running macOS: DIR is the volume group's Preboot directory (/System/Volumes/Preboot/<VGID>):
               restore/Firmware/<Board>_Multitouch.im4p and boot/<nsih>/usr/standalone/firmware/Centauri/{ftab.bin,ticket}.
               Same rule: only on an allow-list hit.
--dir DIR      lab/test layout; the allow list is optional.

Writes tp-mtfw.bin, n1-ftab.bin and fw.manifest into --out. Nothing is read from or written to any
network or repository path; the outputs are firmware and must never be committed or published.
Exit code: 0 all requested blobs ok, 1 something not found, 2 something refused.
"""
import argparse
import hashlib
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import img4  # noqa: E402
import mtfw  # noqa: E402
import n1ftab  # noqa: E402

EXTRACTOR_VERSION = "1"


def sha256(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def _first(paths):
    for p in paths:
        if os.path.isfile(p):
            return p
    return None


def _boot_centauri_dirs(root: str):
    """boot/<nsih>/usr/standalone/firmware/Centauri of a Preboot group directory: the active nsih first (boot/active holds its
    name), then the others in name order."""
    boot = os.path.join(root, "boot")
    try:
        names = sorted(n for n in os.listdir(boot) if os.path.isdir(os.path.join(boot, n)))
    except OSError:
        return []
    try:
        with open(os.path.join(boot, "active"), "rb") as f:
            active = f.read(256).decode("ascii", "ignore").strip().upper()
    except OSError:
        active = ""
    names.sort(key=lambda n: n.upper() != active)
    return [os.path.join(boot, n, "usr", "standalone", "firmware", "Centauri") for n in names]


def locate(root: str, mode: str, board: str):
    b = board.capitalize()
    if mode == "dir":
        tp = [os.path.join(root, "%s_Multitouch.im4p" % b)]
        fw = [os.path.join(root, "Centauri")]
    elif mode == "bundle":
        tp = [os.path.join(root, d, "%s_Multitouch.im4p" % b) for d in ("Firmware", "restore/Firmware")]
        fw = [os.path.join(root, d, "Centauri") for d in ("Firmware", "restore/Firmware")]
    else:
        # Preboot volume-group directory (macOS 27.3, measured): the Multitouch IM4P is restore/Firmware/<Board>_Multitouch.im4p;
        # ftab.bin and its ticket sit together in boot/<nsih>/usr/standalone/firmware/Centauri/. restore/centauri/ holds tickets
        # only (no ftab.bin), so it is not searched; the digests are still checked against the allow-list by the caller.
        tp = [os.path.join(root, "restore", "Firmware", "%s_Multitouch.im4p" % b)]
        fw = _boot_centauri_dirs(root)
    tpf = _first(tp)
    ftab = ticket = None
    for d in fw:
        f = os.path.join(d, "ftab.bin")
        t = os.path.join(d, "centauri.%sap.im4m" % board.lower())
        if os.path.isfile(f) and os.path.isfile(t):
            ftab, ticket = f, t
            break
    return tpf, ftab, ticket


def read(p: str) -> bytes:
    with open(p, "rb") as f:
        return f.read()


def allowed(allow, build, kind, digest):
    if allow is None:
        return True
    return digest in allow.get("firmware_allow", {}).get(build, {}).get(kind, [])


def write_atomic(path: str, data: bytes):
    tmp = path + ".tmp"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "wb") as f:
        f.write(data)
    os.replace(tmp, path)


def extract_tp(path):
    tag, _ver, payload = img4.parse_im4p(read(path))
    if tag != "mtfw":
        raise ValueError("wrong IM4P tag %r" % tag)
    return mtfw.payload_to_blob(payload), sha256(read(path))


def extract_n1(ftab_path, ticket_path):
    f, t = read(ftab_path), read(ticket_path)
    return n1ftab.add_manifest(f, t), sha256(f + t)


def run(args) -> int:
    allow = json.load(open(args.allow)) if args.allow else None
    if allow is not None and not args.macos_build:
        print("refused: --allow needs --macos-build", file=sys.stderr)
        return 2
    if args.bundle:
        mode, root = "bundle", args.bundle
    elif args.dir:
        mode, root = "dir", args.dir
    else:
        mode, root = "preboot", args.preboot
    pinned_only = mode in ("bundle", "preboot")
    if pinned_only and allow is None:
        print("refused: --%s needs --allow (firmware is extracted only on an allow-list hit)" % mode, file=sys.stderr)
        return 2
    tpf, ftab, ticket = locate(root, mode, args.board)
    want = [args.only] if args.only else ["tp", "n1"]
    os.makedirs(args.out, exist_ok=True)
    lines = ["V 1", "D %s" % args.board.lower()]
    if args.macos_build:
        lines.append("M %s" % args.macos_build)
    rc = 0
    for kind in want:
        name = {"tp": "tp-mtfw.bin", "n1": "n1-ftab.bin"}[kind]
        try:
            if kind == "tp":
                if tpf is None:
                    raise FileNotFoundError
                blob, src = extract_tp(tpf)
            else:
                if ftab is None:
                    raise FileNotFoundError
                blob, src = extract_n1(ftab, ticket)
        except FileNotFoundError:
            print("%s not-found" % kind)
            rc = max(rc, 1)
            continue
        except (ValueError, mtfw.MtfwError, img4.Img4Error, n1ftab.FtabError) as e:
            print("%s refused %s" % (kind, e))
            rc = 2
            continue
        if not allowed(allow, args.macos_build, kind + "-src-sha256", src):
            if pinned_only or not args.accept_unlisted:
                print("%s refused not-allowed" % kind)
                rc = 2
                continue
            lines.append("U %s %s" % (name, src))
        write_atomic(os.path.join(args.out, name), blob)
        lines.append("F %s %d %s %s %s" % (name, len(blob), sha256(blob), src, EXTRACTOR_VERSION))
        print("%s ok" % kind)
    write_atomic(os.path.join(args.out, "fw.manifest"), ("\n".join(lines) + "\n").encode())
    return rc


def main(argv=None):
    ap = argparse.ArgumentParser(prog="obfwextract")
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--bundle")
    g.add_argument("--preboot")
    g.add_argument("--dir")
    ap.add_argument("--board", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--allow")
    ap.add_argument("--macos-build")
    ap.add_argument("--only", choices=["tp", "n1"])
    ap.add_argument("--accept-unlisted", action="store_true")
    return run(ap.parse_args(argv))


if __name__ == "__main__":
    sys.exit(main())
