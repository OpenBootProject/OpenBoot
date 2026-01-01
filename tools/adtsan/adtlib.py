# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Parse and emit the Apple device tree (ADT) wire format.

A node is: u32 property count, u32 child count, the properties, the children.
A property is: 32-byte NUL-padded name, u32 size (bit 31 is a flag that is kept
as is), the value padded to a multiple of 4 bytes.
"""
import struct


class AdtError(Exception):
    pass


class Prop:
    __slots__ = ("name", "flags", "value")

    def __init__(self, name, value, flags=0):
        self.name = name
        self.value = bytes(value)
        self.flags = flags

    def __eq__(self, o):
        return (self.name, self.flags, self.value) == (o.name, o.flags, o.value)

    def __repr__(self):
        return "Prop(%r, %d bytes)" % (self.name, len(self.value))


class Node:
    __slots__ = ("props", "children")

    def __init__(self, props=None, children=None):
        self.props = props or []
        self.children = children or []

    def get(self, name):
        for p in self.props:
            if p.name == name:
                return p.value
        return None

    @property
    def name(self):
        v = self.get("name")
        return v.split(b"\0")[0].decode("ascii", "replace") if v is not None else ""

    def child(self, name):
        for c in self.children:
            if c.name == name:
                return c
        return None

    def find(self, path):
        n = self
        for part in [p for p in path.split("/") if p]:
            n = n.child(part)
            if n is None:
                return None
        return n

    def walk(self, path=""):
        """Yield (path, node) for every node, the root as '/'."""
        here = path or "/"
        yield here, self
        for c in self.children:
            yield from c.walk((path if path != "/" else "") + "/" + c.name)


def _parse(b, off):
    if off + 8 > len(b):
        raise AdtError("truncated node header at %d" % off)
    np_, nc = struct.unpack_from("<II", b, off)
    off += 8
    node = Node()
    for _ in range(np_):
        if off + 36 > len(b):
            raise AdtError("truncated property at %d" % off)
        raw = b[off:off + 32]
        name = raw.split(b"\0")[0].decode("ascii", "replace")
        sz = struct.unpack_from("<I", b, off + 32)[0]
        n = sz & 0x7FFFFFFF
        flags = sz >> 31
        if off + 36 + n > len(b):
            raise AdtError("property %r runs past the end" % name)
        node.props.append(Prop(name, b[off + 36:off + 36 + n], flags))
        off += 36 + (n + 3) // 4 * 4
    for _ in range(nc):
        c, off = _parse(b, off)
        node.children.append(c)
    return node, off


def parse(buf):
    """Parse a whole ADT; trailing bytes (the dump is page padded) are ignored."""
    node, _ = _parse(bytes(buf), 0)
    return node


def emit(node):
    out = bytearray()
    out += struct.pack("<II", len(node.props), len(node.children))
    for p in node.props:
        out += p.name.encode("ascii").ljust(32, b"\0")
        out += struct.pack("<I", len(p.value) | (p.flags << 31))
        out += p.value + b"\0" * ((-len(p.value)) % 4)
    for c in node.children:
        out += emit(c)
    return bytes(out)
