#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Deterministic installer tarball writer (called by build.sh).

Reads the pinned Python framework out of the .pkg (xar -> gzip -> odc cpio), keeps what python.lock
lists, makes its Mach-O files relocatable, adds the installer files and writes an uncompressed tar
with sorted members, mtime 0, uid/gid 0. build.sh compresses it with `gzip -n`.
"""
import argparse
import io
import os
import stat
import struct
import sys
import tarfile
import xml.etree.ElementTree as ET
import zlib
import gzip

LOAD_DYLIB_CMDS = (0xC, 0x80000018, 0x8000001F, 0xD)  # LOAD, LOAD_WEAK, REEXPORT, ID
FAT_MAGIC = 0xCAFEBABE
MH_MAGIC_64 = 0xFEEDFACF


def read_lock(path):
    lock = {"keep": [], "drop": [], "bigok": []}
    for line in open(path, encoding="utf-8"):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        k, _, v = line.partition(" ")
        if k in lock:
            lock[k].append(v.strip())
        else:
            lock[k] = v.strip()
    return lock


def xar_member(pkg, member):
    """Bytes of one xar member (path inside the archive, '/'-separated), decoded per its encoding."""
    with open(pkg, "rb") as f:
        magic, hsize, _ver, tlen, _ulen, _cks = struct.unpack(">4sHHQQI", f.read(28))
        if magic != b"xar!":
            raise ValueError("not a xar archive")
        f.seek(hsize)
        toc = ET.fromstring(zlib.decompress(f.read(tlen)))
        heap = hsize + tlen
        node = toc.find("toc")
        for part in member.split("/"):
            nxt = None
            for e in node.findall("file"):
                if e.find("name").text == part:
                    nxt = e
                    break
            if nxt is None:
                raise KeyError(member)
            node = nxt
        d = node.find("data")
        off, length = int(d.find("offset").text), int(d.find("length").text)
        style = d.find("encoding").get("style")
        f.seek(heap + off)
        raw = f.read(length)
    if style == "application/x-gzip":
        return zlib.decompress(raw, 15 + 32)
    return raw


def cpio_odc(data):
    """Yield (name, mode, nlink, body) from an odc (070707) cpio stream."""
    pos = 0
    while True:
        h = data[pos:pos + 76]
        if len(h) < 76 or h[:6] != b"070707":
            raise ValueError("bad cpio header")
        mode = int(h[18:24], 8)
        nlink = int(h[24:30], 8)
        namesize = int(h[59:65], 8)
        filesize = int(h[65:76], 8)
        pos += 76
        name = data[pos:pos + namesize - 1].decode("utf-8")
        pos += namesize
        body = data[pos:pos + filesize]
        pos += filesize
        if name == "TRAILER!!!":
            return
        yield name, mode, nlink, body


def _rel_loader_path(file_rel, target_rel):
    up = os.path.relpath(target_rel, os.path.dirname(file_rel))
    return "@loader_path/" + up


def relocate_macho(data, file_rel, abs_prefix):
    """Rewrite dylib load names under abs_prefix to @loader_path-relative ones, in place, per slice.
    file_rel is the path relative to the framework prefix. Returns the (possibly patched) bytes."""
    if len(data) < 8:
        return data
    magic_be = struct.unpack(">I", data[:4])[0]
    b = bytearray(data)
    slices = []
    if magic_be == FAT_MAGIC:
        n = struct.unpack(">I", data[4:8])[0]
        for i in range(n):
            _ct, _cs, off, size, _al = struct.unpack(">iiIII", data[8 + 20 * i:28 + 20 * i])
            slices.append((off, size))
    elif struct.unpack("<I", data[:4])[0] == MH_MAGIC_64:
        slices.append((0, len(data)))
    else:
        return data
    for off, _size in slices:
        if struct.unpack("<I", b[off:off + 4])[0] != MH_MAGIC_64:
            continue
        ncmds = struct.unpack("<I", b[off + 16:off + 20])[0]
        p = off + 32
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack("<II", b[p:p + 8])
            if cmd in LOAD_DYLIB_CMDS:
                noff = struct.unpack("<I", b[p + 8:p + 12])[0]
                s = p + noff
                e = b.index(b"\0", s)
                name = bytes(b[s:e]).decode("utf-8")
                if name.startswith(abs_prefix + "/"):
                    tgt = name[len(abs_prefix) + 1:]
                    new = _rel_loader_path(file_rel, tgt).encode("utf-8")
                    if len(new) > e - s:
                        raise ValueError("relocated name longer than the original: " + name)
                    b[s:e] = new + b"\0" * ((e - s) - len(new))
            p += cmdsize
    return bytes(b)


def python_members(pkg, lock):
    """Yield (arcname, mode, kind, payload) for the kept framework files, rooted at python/ (the
    framework prefix is flattened: python/bin/python3 is the real binary, so sys.prefix is python/)."""
    prefix = lock["prefix"].strip("/")
    abs_prefix = lock["abs_prefix"]
    payload = xar_member(pkg, lock["member"])
    keep = lock["keep"]
    drop = lock["drop"]
    root = "python/"

    def kept(rel):
        if os.path.basename(rel).startswith("._") or "__pycache__" in rel.split("/"):
            return False
        if any(rel.startswith(d) for d in drop):
            return False
        return any(rel == k or rel.startswith(k + "/") for k in keep)

    for name, mode, nlink, body in cpio_odc(gzip.decompress(payload) if payload[:2] == b"\x1f\x8b" else payload):
        n = name[2:] if name.startswith("./") else name
        if not n.startswith(prefix + "/"):
            continue
        rel = n[len(prefix) + 1:]
        if not rel or not kept(rel):
            continue
        dest = root + ("bin/python3" if rel == "bin/python3.12" else rel)
        fmt = stat.S_IFMT(mode)
        if fmt == stat.S_IFDIR:
            continue  # directories are derived from the file list
        if fmt == stat.S_IFLNK:
            yield dest, 0o777, "symlink", body.decode("utf-8")
        elif fmt == stat.S_IFREG:
            if nlink > 1 and not body:
                raise ValueError("cpio hard link without data: " + name)
            body = relocate_macho(body, rel, abs_prefix)
            yield dest, 0o755 if mode & 0o111 else 0o644, "file", body


def make_icns(png_dir):
    """icns with 128/256/512/1024 px PNG entries from the light mark."""
    entries = [(b"ic07", 128), (b"ic08", 256), (b"ic09", 512), (b"ic10", 1024)]
    body = b""
    for tag, px in entries:
        png = open(os.path.join(png_dir, "mark-light-%d.png" % px), "rb").read()
        body += tag + struct.pack(">I", 8 + len(png)) + png
    return b"icns" + struct.pack(">I", 8 + len(body)) + body


def tree_files(root, rel_root, arc_root, skip=("__pycache__",)):
    base = os.path.join(root, rel_root)
    if not os.path.isdir(base):
        return
    for d, dirs, files in os.walk(base):
        dirs[:] = sorted(x for x in dirs if x not in skip)
        for fn in sorted(files):
            if fn.endswith((".pyc", ".pyo")):
                continue
            full = os.path.join(d, fn)
            arc = os.path.join(arc_root, os.path.relpath(full, base))
            yield arc, full


def collect(repo, version, pkg, lock):
    items = {}  # arcname -> (mode, kind, payload)

    def add_file(arc, data, mode=0o644):
        items[arc] = (mode, "file", data)

    def add_disk(arc, full):
        mode = 0o755 if os.access(full, os.X_OK) else 0o644
        add_file(arc, open(full, "rb").read(), mode)

    obi = os.path.join(repo, "tools", "obinstall")
    # install.sh gets the minimum macOS from the lock.
    sh = open(os.path.join(obi, "install.sh"), "rb").read()
    add_file("install.sh", sh.replace(b"@OB_MIN_MACOS@", lock["min_macos"].encode()), 0o755)
    add_file("VERSION", (version + "\n").encode())
    add_file("logo.icns", make_icns(os.path.join(repo, "assets", "logo", "png")))
    add_disk("devices/t6050/j716s.toml", os.path.join(repo, "devices", "t6050", "j716s.toml"))
    for rel, arc in (("tools/obinstall/src", "src"), ("tools/obinstall/step2", "step2"),
                     ("tools/obfwextract", "obfwextract"), ("tools/slot", "slot"), ("LICENSES", "LICENSES")):
        for a, full in tree_files(repo, rel, arc):
            add_disk(a, full)
    for a, full in tree_files(repo, "tools/install/kc", "install/kc"):
        add_disk(a, full)
    add_disk("install/mkkit.py", os.path.join(repo, "tools", "install", "mkkit.py"))
    add_disk("install/obpack.py", os.path.join(repo, "tools", "obpack.py"))
    add_disk("ui_mtp_mtfw.py", os.path.join(repo, "tools", "ui_mtp_mtfw.py"))   # obfwextract/mtfw.py imports it from `..`
    for arc, mode, kind, payload in python_members(pkg, lock):
        items[arc] = (mode, kind, payload)
    return items


def write_tar(items, out):
    dirs = set()
    for arc in items:
        parts = arc.split("/")[:-1]
        for i in range(1, len(parts) + 1):
            dirs.add("/".join(parts[:i]))
    entries = [(d, None) for d in dirs] + [(a, v) for a, v in items.items()]
    entries.sort(key=lambda e: e[0].encode())
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.GNU_FORMAT) as tf:
        for arc, v in entries:
            ti = tarfile.TarInfo(arc)
            ti.mtime = 0
            ti.uid = ti.gid = 0
            ti.uname = ti.gname = ""
            if v is None:
                ti.type = tarfile.DIRTYPE
                ti.mode = 0o755
                tf.addfile(ti)
                continue
            mode, kind, payload = v
            ti.mode = mode
            if kind == "symlink":
                ti.type = tarfile.SYMTYPE
                ti.linkname = payload
                tf.addfile(ti)
            else:
                ti.size = len(payload)
                tf.addfile(ti, io.BytesIO(payload))
    with open(out, "wb") as f:
        f.write(buf.getvalue())


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo", required=True)
    ap.add_argument("--lock", required=True)
    ap.add_argument("--pkg", required=True)
    ap.add_argument("--version", required=True)
    ap.add_argument("--out", required=True, help="uncompressed tar to write")
    a = ap.parse_args(argv)
    lock = read_lock(a.lock)
    write_tar(collect(a.repo, a.version, a.pkg, lock), a.out)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
