# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Writes a tiny synthetic xar .pkg shaped like the Python framework installer, plus a matching lock.

usage: mkfakepkg.py <dir>   -> <dir>/fake.pkg and <dir>/fake.lock (sha256 of the pkg filled in)
"""
import gzip
import hashlib
import os
import stat
import struct
import sys
import zlib


def odc(entries):
    out = b""
    for i, (name, mode, body) in enumerate(entries + [("TRAILER!!!", 0, b"")]):
        nm = name.encode() + b"\0"
        out += b"070707" + b"%06o" % 0 + b"%06o" % (i + 1) + b"%06o" % mode + b"%06o" % 0 + b"%06o" % 0
        out += b"%06o" % 1 + b"%06o" % 0 + b"%011o" % 0 + b"%06o" % len(nm) + b"%011o" % len(body) + nm + body
    return out




def main(d):
    os.makedirs(d, exist_ok=True)
    reg = stat.S_IFREG | 0o644
    exe = stat.S_IFREG | 0o755
    ents = [
        ("./Versions/3.12/bin/python3.12", exe, b"#!/bin/sh\necho \"python3 $*\" >> \"$OBLOG\"\n"),
        ("./Versions/3.12/Python", exe, b"fakedylib"),
        ("./Versions/3.12/lib/python3.12/os.py", reg, b"# fake\n"),
        ("./Versions/3.12/lib/python3.12/test/test_x.py", reg, b"dropped\n"),
        ("./Versions/3.12/lib/python3.12/__pycache__/os.pyc", reg, b"dropped\n"),
        ("./Versions/3.12/include/Python.h", reg, b"not kept\n"),
        ("./Versions/3.12/lib/python3.12/bigmod.so", exe, b"\0" * (1100 * 1024)),
    ]
    payload = gzip.compress(odc(ents), mtime=0)
    # xar member names are nested; build the TOC by hand for one directory level.
    heap = payload
    toc = ("<?xml version=\"1.0\" encoding=\"UTF-8\"?><xar><toc><file id=\"1\"><name>Python_Framework.pkg</name>"
           "<file id=\"2\"><name>Payload</name><data><offset>0</offset><size>%d</size><length>%d</length>"
           "<encoding style=\"application/octet-stream\"/></data></file></file></toc></xar>" % (len(payload), len(heap))).encode()
    ctoc = zlib.compress(toc)
    pkg = struct.pack(">4sHHQQI", b"xar!", 28, 1, len(ctoc), len(toc), 0) + ctoc + heap
    pp = os.path.join(d, "fake.pkg")
    open(pp, "wb").write(pkg)
    sha = hashlib.sha256(pkg).hexdigest()
    open(os.path.join(d, "fake.lock"), "w").write(
        "version 3.12.0\nurl https://example.invalid/fake.pkg\nsha256 %s\nmember Python_Framework.pkg/Payload\n"
        "prefix Versions/3.12\nabs_prefix /Library/Frameworks/Python.framework/Versions/3.12\nmin_macos 26.0\n"
        "keep Python\nkeep bin/python3.12\nkeep lib/python3.12\ndrop lib/python3.12/test\n"
        "bigok lib/python3.12/bigmod.so\n" % sha)


if __name__ == "__main__":
    main(sys.argv[1])
