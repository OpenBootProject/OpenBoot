#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Build synthetic variants of an ADT by editing it.

remove PATH IN OUT | set-compatible PATH VALUE IN OUT | set-ids CHIP BOARD IN OUT | drop-prop PATH NAME IN OUT
VALUE lists the compatible entries separated by `;` (`a,b;c,d` is the NUL-separated list a,b / c,d)."""
import copy
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import adtlib  # noqa: E402


def _node(root, path):
    n = root.find(path)
    if n is None:
        raise KeyError(path)
    return n


def remove(root, path):
    root = copy.deepcopy(root)
    parent_path, _, name = path.rstrip("/").rpartition("/")
    parent = _node(root, parent_path or "/")
    for i, c in enumerate(parent.children):
        if c.name == name:
            del parent.children[i]
            return root
    raise KeyError(path)


def _setprop(node, name, value):
    for p in node.props:
        if p.name == name:
            p.value = value
            return
    node.props.append(adtlib.Prop(name, value))


def set_compatible(root, path, value):
    root = copy.deepcopy(root)
    entries = value.split(";")
    _setprop(_node(root, path), "compatible", b"".join(e.encode("ascii") + b"\0" for e in entries))
    return root


def set_ids(root, chip, board):
    root = copy.deepcopy(root)
    ch = _node(root, "/chosen")
    _setprop(ch, "chip-id", int(chip).to_bytes(4, "little"))
    _setprop(ch, "board-id", int(board).to_bytes(4, "little"))
    return root


def drop_prop(root, path, name):
    root = copy.deepcopy(root)
    n = _node(root, path)
    if n.get(name) is None:
        raise KeyError(path + " " + name)
    n.props = [p for p in n.props if p.name != name]
    return root


def main(argv):
    try:
        cmd, a = argv[0], argv[1:]
        with open(a[-2], "rb") as f:
            root = adtlib.parse(f.read())
        if cmd == "remove" and len(a) == 3:
            out = remove(root, a[0])
        elif cmd == "set-compatible" and len(a) == 4:
            out = set_compatible(root, a[0], a[1])
        elif cmd == "set-ids" and len(a) == 4:
            out = set_ids(root, int(a[0], 0), int(a[1], 0))
        elif cmd == "drop-prop" and len(a) == 4:
            out = drop_prop(root, a[0], a[1])
        else:
            raise IndexError
    except (IndexError, KeyError, ValueError, OSError, adtlib.AdtError) as e:
        print(__doc__)
        print("mkvariant: %s" % (e,), file=sys.stderr)
        return 2
    with open(a[-1], "wb") as f:
        f.write(adtlib.emit(out))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
