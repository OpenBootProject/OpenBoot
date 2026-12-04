# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Read single members out of a remote ZIP (an IPSW or OTA package) with HTTP range requests, with resume.

The approach (central directory first, then only the members that are needed) is the one the Asahi installer uses for the
same job; this module is an independent implementation, no code is copied. Network access goes through an injected
transport, so tests never touch a network:

    transport.size(url) -> int
    transport.read(url, start, end_inclusive) -> bytes     (exactly end-start+1 bytes, or raises)

A member is downloaded as its stored (possibly deflated) bytes into `<dest>.part`, appending from the current length when the
file already exists (resume), then decoded, checked against the central directory (size and CRC32) and renamed into place.
"""
import hashlib
import os
import struct
import zlib

CHUNK = 4 << 20
TAIL = 1 << 16
MAX_MEMBER = 16 << 30


class ZipError(Exception):
    pass


def safe_member(name):
    """A member name that stays inside the output directory; the same rule is applied to every path we create."""
    if not name or name.startswith("/") or "\\" in name or "\0" in name:
        raise ZipError("unsafe member name %r" % name)
    if any(p in ("", ".", "..") for p in name.split("/")):
        raise ZipError("unsafe member name %r" % name)
    return name


def relative_link_target(root, link):
    """The target of the symlink `link` when it is relative and every step of it stays inside `root`, else None.
    Checked twice: the lexical path (a '..' that climbs out of the tree) and the real path (a chain of links)."""
    try:
        target = os.readlink(link)
    except OSError:
        return None
    if not target or target.startswith("/") or "\\" in target or "\0" in target:
        return None
    base = os.path.realpath(root)
    lexical = os.path.normpath(os.path.join(os.path.realpath(os.path.dirname(link)), target))
    if os.path.commonpath([lexical, base]) != base:
        return None
    if os.path.commonpath([os.path.realpath(link), base]) != base:
        return None
    return target


class UrllibTransport:
    """Real transport. https only; refuses a server that ignores Range."""

    def __init__(self, timeout=60):
        self.timeout = timeout

    def _open(self, req):
        import urllib.request
        return urllib.request.urlopen(req, timeout=self.timeout)

    def size(self, url):
        import urllib.request
        if not url.startswith("https://"):
            raise ZipError("only https URLs are fetched")
        req = urllib.request.Request(url, method="HEAD")
        with self._open(req) as r:
            n = r.headers.get("Content-Length")
        if n is None:
            raise ZipError("server gave no Content-Length")
        return int(n)

    def read(self, url, start, end):
        import urllib.request
        if not url.startswith("https://"):
            raise ZipError("only https URLs are fetched")
        req = urllib.request.Request(url, headers={"Range": "bytes=%d-%d" % (start, end)})
        with self._open(req) as r:
            if r.status != 206:
                raise ZipError("server ignored the Range request (status %d)" % r.status)
            data = r.read()
        if len(data) != end - start + 1:
            raise ZipError("short range read")
        return data


class Member:
    def __init__(self, name, method, csize, usize, crc, offset):
        self.name, self.method, self.csize, self.usize, self.crc, self.offset = name, method, csize, usize, crc, offset


class RemoteZip:
    def __init__(self, url, transport):
        self.url, self.t = url, transport
        self.size = transport.size(url)
        self.members = {}
        self._load()

    def _read(self, a, b):
        return self.t.read(self.url, a, b)

    def _load(self):
        n = min(TAIL, self.size)
        tail = self._read(self.size - n, self.size - 1)
        i = tail.rfind(b"PK\x05\x06")
        if i < 0 or len(tail) - i < 22:
            raise ZipError("no end-of-central-directory record")
        (_, _, _, _, total, cdsize, cdoff, _) = struct.unpack_from("<IHHHHIIH", tail, i)
        if 0xFFFFFFFF in (cdsize, cdoff) or total == 0xFFFF:
            j = tail.rfind(b"PK\x06\x07", 0, i)
            if j < 0:
                raise ZipError("zip64 locator missing")
            (_, _, off64, _) = struct.unpack_from("<IIQI", tail, j)
            rec = self._read(off64, off64 + 55)
            if rec[:4] != b"PK\x06\x06":
                raise ZipError("bad zip64 end record")
            total, cdsize, cdoff = struct.unpack_from("<QQQ", rec, 32)
        if cdoff + cdsize > self.size:
            raise ZipError("central directory outside the file")
        cd = self._read(cdoff, cdoff + cdsize - 1) if cdsize else b""
        p = 0
        for _ in range(total):
            if cd[p:p + 4] != b"PK\x01\x02" or p + 46 > len(cd):
                raise ZipError("bad central directory entry")
            (_, _, _, flags, method, _, _, crc, cs, us, nl, el, cl, _, _, _, lho) = struct.unpack_from(
                "<IHHHHHHIIIHHHHHII", cd, p)
            name = cd[p + 46:p + 46 + nl].decode("utf-8", "replace")
            extra = cd[p + 46 + nl:p + 46 + nl + el]
            q = 0
            while q + 4 <= len(extra):
                tag, sz = struct.unpack_from("<HH", extra, q)
                if tag == 1:
                    f = q + 4
                    if us == 0xFFFFFFFF:
                        us, = struct.unpack_from("<Q", extra, f)
                        f += 8
                    if cs == 0xFFFFFFFF:
                        cs, = struct.unpack_from("<Q", extra, f)
                        f += 8
                    if lho == 0xFFFFFFFF:
                        lho, = struct.unpack_from("<Q", extra, f)
                        f += 8
                q += 4 + sz
            if flags & 1:
                raise ZipError("member %s is encrypted" % name)
            self.members[name] = Member(name, method, cs, us, crc, lho)
            p += 46 + nl + el + cl

    def _data_offset(self, m):
        lh = self._read(m.offset, m.offset + 29)
        if lh[:4] != b"PK\x03\x04":
            raise ZipError("bad local header for %s" % m.name)
        nl, el = struct.unpack_from("<HH", lh, 26)
        return m.offset + 30 + nl + el

    def fetch(self, name, dest):
        """Download `name` to `dest` (decoded). Returns sha256 hex of the decoded bytes. Resumes `<dest>.part`."""
        safe_member(name)
        m = self.members.get(name)
        if m is None:
            raise ZipError("member not in package: %s" % name)
        if m.method not in (0, 8):
            raise ZipError("member %s uses compression method %d" % (name, m.method))
        if m.usize > MAX_MEMBER or m.csize > MAX_MEMBER:
            raise ZipError("member %s is implausibly large" % name)
        start = self._data_offset(m)
        if start + m.csize > self.size:
            raise ZipError("member %s runs past the end of the file" % name)
        os.makedirs(os.path.dirname(os.path.abspath(dest)), exist_ok=True)
        part = dest + ".part"
        have = os.path.getsize(part) if os.path.exists(part) else 0
        if have > m.csize:
            os.unlink(part)
            have = 0
        with open(part, "ab") as f:
            while have < m.csize:
                n = min(CHUNK, m.csize - have)
                f.write(self._read(start + have, start + have + n - 1))
                f.flush()
                have += n
        d = zlib.decompressobj(-15) if m.method == 8 else None
        crc, h, total = 0, hashlib.sha256(), 0
        tmp = dest + ".tmp"
        try:
            with open(part, "rb") as src, open(tmp, "wb") as out:
                for blob in iter(lambda: src.read(1 << 20), b""):
                    blob = d.decompress(blob) if d else blob
                    crc = zlib.crc32(blob, crc)
                    h.update(blob)
                    total += len(blob)
                    out.write(blob)
                if d:
                    blob = d.flush()
                    crc = zlib.crc32(blob, crc)
                    h.update(blob)
                    total += len(blob)
                    out.write(blob)
            if total != m.usize or (crc & 0xFFFFFFFF) != m.crc:
                raise ZipError("member %s failed its size/CRC check" % name)
            os.replace(tmp, dest)
        except (zlib.error, ZipError) as e:
            for p in (tmp, part):  # a corrupt partial must not be resumed again
                if os.path.exists(p):
                    os.unlink(p)
            if isinstance(e, zlib.error):
                raise ZipError("member %s does not decode: %s" % (name, e))
            raise
        os.unlink(part)
        return h.hexdigest()
