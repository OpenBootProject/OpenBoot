#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Generate the 1TR install kit (obinstall/) for one volume group.

usage: mkkit.py --object KC [--rollback [TAG=]KC ...] [--require-slot] --vgid UUID --volume PATH --out DIR
A rollback object is required (exit 2). Objects must be exactly 50331648 bytes.
"""
import argparse
import hashlib
import os
import re
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
KC = os.path.join(HERE, "kc")
KC_SIZE = 50331648
UUID_RE = re.compile(r"^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$")
TAG_RE = re.compile(r"^[A-Za-z0-9._-]+$")
OBJ = "openboot-nobx-kc.macho"
LAB_IMAGE = b"ob-lab-image: 1"   # openboot/src/el2_smctelem.c (SMC_TELEM_LAB_WORD): asks Windows' GPU driver for something, for one boot over the cable; installed, it would ask at every boot
BANNER = b"nvme: build "         # printed by every OpenBoot image: found first, or the file cannot be judged by its text


def die(msg, code=2):
    print("mkkit: " + msg, file=sys.stderr)
    sys.exit(code)


def digests(path):
    md5 = hashlib.md5()
    sha = hashlib.sha256()
    n = 0
    with open(path, "rb") as f:
        while True:
            b = f.read(1 << 20)
            if not b:
                break
            n += len(b)
            md5.update(b)
            sha.update(b)
    return n, md5.hexdigest(), sha.hexdigest()


def texts_in(path, texts):
    """The ones of `texts` that the file holds (read in 1 MiB blocks with an overlap)."""
    found, keep, n = set(), b"", max(len(t) for t in texts) - 1
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            b = keep + b
            found.update(t for t in texts if t in b)
            keep = b[-n:]
    return found


def refuse_lab(path):
    """Neither a lab image nor a file whose text cannot be checked goes into a kit."""
    found = texts_in(path, (BANNER, LAB_IMAGE))
    if LAB_IMAGE in found:
        die("object %s is a lab image (%s), for one boot over the cable: never to be installed" % (path, LAB_IMAGE.decode()), 3)
    if BANNER not in found:
        die("object %s cannot be checked for the lab marker: the text of an OpenBoot image is not found in it" % path, 3)


def render(text, subst):
    for k, v in subst.items():
        text = text.replace("@" + k + "@", v)
    return text


def write(path, text, mode=0o644):
    with open(path, "w") as f:
        f.write(text)
    os.chmod(path, mode)


def main(argv=None):
    ap = argparse.ArgumentParser(prog="mkkit.py")
    ap.add_argument("--object", required=True)
    ap.add_argument("--rollback", action="append", default=[])
    ap.add_argument("--vgid", required=True)
    ap.add_argument("--volume", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--require-slot", action="store_true", help="install.sh also refuses an object whose install slot is not a filled OBSLOT01")
    a = ap.parse_args(argv)

    if not a.rollback:
        die("rollback object required")
    if not UUID_RE.match(a.vgid):
        die("vgid is not a UUID")
    if not a.volume.startswith("/") or any(c in a.volume for c in "\"'$`\\\n "):
        die("volume must be an absolute path without quotes, spaces or shell metacharacters")

    rbs = []
    for r in a.rollback:
        tag, sep, path = r.partition("=")
        if not sep:
            tag, path = None, r
        rbs.append((tag, path))
    objs = [("", a.object)] + [(t or "", p) for t, p in rbs]
    info = []
    for tag, path in objs:
        if not os.path.isfile(path):
            die("object missing: " + path, 3)
        n, md5, sha = digests(path)
        if n != KC_SIZE:
            die("object %s has size %d, not %d" % (path, n, KC_SIZE), 3)
        refuse_lab(path)   # the rollback objects as well: they are installed the same way
        info.append((tag, path, md5, sha))
    seen = set()
    rb_info = []
    for tag, path, md5, sha in info[1:]:
        tag = tag or md5[:9]
        if not TAG_RE.match(tag) or tag in seen:
            die("bad or duplicate rollback tag: " + tag)
        seen.add(tag)
        rb_info.append((tag, path, md5, sha))

    out = os.path.join(a.out, "obinstall")
    os.makedirs(out, exist_ok=True)
    sums = []

    def add_obj(rel, path, md5, sha):
        d = os.path.join(out, os.path.dirname(rel))
        os.makedirs(d, exist_ok=True)
        shutil.copyfile(path, os.path.join(out, rel))
        sums.append((rel, md5, sha))

    add_obj(OBJ, info[0][1], info[0][2], info[0][3])
    for tag, path, md5, sha in rb_info:
        add_obj("rollback-%s/%s" % (tag, OBJ), path, md5, sha)

    subst = {"OB_VGID": a.vgid.upper(), "OB_VOLUME": a.volume}
    known = " ".join("%s=%s" % (md5, tag) for tag, _, md5, _ in rb_info)
    slotchk = ('ob_magic_at "$here/$o" $((OB_PKG_OFF + 16384)) OBSLOT01 || { echo "REFUSED: no filled OBSLOT01 install slot in the object"; exit 3; }'
               if a.require_slot else ":")
    common = render(open(os.path.join(KC, "ob-common.sh.in")).read(), {"OB_NEW_MD5": info[0][2], "OB_KNOWN": known})
    inst = render(open(os.path.join(KC, "install.sh")).read(),
                  {"OB_VGID": a.vgid.upper(), "OB_SLOTCHK": slotchk, "OB_SLOTCHK_TXT": " and filled slot" if a.require_slot else ""})
    scripts = []
    kc = open(os.path.join(KC, "install-kc.sh")).read()
    scripts.append(("install-kc.sh", render(kc, subst)))
    scripts.append(("ob-common.sh", common))
    scripts.append(("install.sh", inst))
    rb_tpl = open(os.path.join(KC, "rollback.sh.in")).read()
    for i, (tag, _, _, _) in enumerate(rb_info):
        body = render(rb_tpl, {"TAG": tag, "OB_VGID": a.vgid.upper()})
        scripts.append(("rollback-%s.sh" % tag, body))
        if i == 0:
            scripts.append(("rollback.sh", body))
    for name, body in scripts:
        write(os.path.join(out, name), body, 0o755)
        d = hashlib.md5(body.encode()).hexdigest()
        s = hashlib.sha256(body.encode()).hexdigest()
        sums.append((name, d, s))
    write(os.path.join(out, "MD5SUMS"), "".join("%s  %s\n" % (m, n) for n, m, _ in sums))
    write(os.path.join(out, "SHA256SUMS"), "".join("%s  %s\n" % (s, n) for n, _, s in sums))
    owner = open(os.path.join(KC, "OWNER-1TR.md.in")).read()
    write(os.path.join(a.out, "OWNER-1TR.md"), render(owner, subst))
    return 0


if __name__ == "__main__":
    sys.exit(main())
