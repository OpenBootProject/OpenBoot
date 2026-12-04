# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Repair and garbage-collect the N1 firmware set on the ESP, without 1TR.

The ESP directory must hold exactly the files `n1-<sha256[:16]>.bin` whose full digests are pinned by the installed
slots (the current object and the rollback object). A missing or damaged file is restored from the repair copy or
re-extracted from the pinned bundle; only bytes whose sha256 equals a pin are ever written. The slot itself is
never read for writing or modified here: a changed pinned build is an `obinstall update` (reseal + 1TR).
"""
import hashlib
import os
import re

NAME_RE = re.compile(r"^n1-([0-9a-f]{16})\.bin$")
PIN_RE = re.compile(r"^[0-9a-f]{64}$")


class FwError(Exception):
    pass


def name_for(pin):
    return "n1-%s.bin" % pin[:16]


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _write_pinned(path, data, pin):
    """The only writer: refuses bytes that do not hash to the pin, writes through a temporary name."""
    if hashlib.sha256(data).hexdigest() != pin:
        raise FwError("refusing to write bytes that do not match the pin %s" % pin[:16])
    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def refresh(fw_dir, pins, repair_dir=None, extract=None, gc=True):
    """pins: iterable of full sha256 hex digests (current + rollback). extract: callable returning the N1 bytes
    re-extracted from the pinned bundle cache for a digest, or None. Returns a dict report; raises FwError when a
    pinned file cannot be restored (nothing unpinned is written in any case)."""
    pins = list(dict.fromkeys(pins))
    for p in pins:
        if not PIN_RE.match(p):
            raise FwError("pin is not a lowercase sha256 hex digest: %r" % p)
    if len({p[:16] for p in pins}) != len(pins):
        raise FwError("two pins share a 16-hex prefix; file names would collide")
    os.makedirs(fw_dir, exist_ok=True)
    report = {"ok": [], "repaired": [], "reextracted": [], "removed": [], "failed": []}
    for pin in pins:
        path = os.path.join(fw_dir, name_for(pin))
        if os.path.isfile(path) and sha256_file(path) == pin:
            report["ok"].append(name_for(pin))
            continue
        done = False
        if repair_dir:
            src = os.path.join(repair_dir, name_for(pin))
            if os.path.isfile(src) and sha256_file(src) == pin:
                with open(src, "rb") as f:
                    _write_pinned(path, f.read(), pin)
                report["repaired"].append(name_for(pin))
                done = True
        if not done and extract is not None:
            data = extract(pin)
            if data is not None and hashlib.sha256(data).hexdigest() == pin:
                _write_pinned(path, data, pin)
                report["reextracted"].append(name_for(pin))
                done = True
        if not done:
            report["failed"].append(name_for(pin))
    if gc:
        keep = {name_for(p) for p in pins}
        for n in sorted(os.listdir(fw_dir)):
            if NAME_RE.match(n) and n not in keep:
                os.unlink(os.path.join(fw_dir, n))
                report["removed"].append(n)
    if report["failed"]:
        raise FwError("cannot restore: %s" % ", ".join(report["failed"]))
    return report
