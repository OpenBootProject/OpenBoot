# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Helper of gates/c9-accept.sh: the raw-GPT checks of the accept rehearsal (the partition added in a gap and removed again).

Read only: it parses raw GPT dumps (head and tail blocks as `dd` made them) and `diskutil info -plist` answers that the
script saved, and prints one result line. Exit 0 = the check holds, 1 = it does not (the reason is the last line printed),
2 = unusable input. Subcommands:
  geom   INFO.plist                  -> "<block size> <blocks> <head blocks> <tail blocks>"
  before INFO HEAD TAIL BASE ...     the anchor is the entry right before the gap, the gap is free and maximal, and
                                     partition.check_placement puts the new partition exactly at the expected range;
                                     writes BASE (one `GUID rawhex` line per entry)
  after  INFO HEAD TAIL BASE ...     every baseline entry is byte-identical by GUID and exactly one new entry exists, an
                                     Basic Data partition at the expected range; prints its GUID
  restored INFO HEAD TAIL BASE       the table holds exactly the baseline entries, byte-identical by GUID
  slice  GUID [--size BYTES]         the slice that holds this partition GUID right now (devmap.resolve)
Common options for before/after: --anchor-guid G --gap-first N --gap-last N --expect FIRST-LAST --bytes N
"""
import argparse
import os
import plistlib
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
for _rel in (("..", "..", "slot"), ("..", "slot")):  # source tree / release tarball layout
    sys.path.insert(0, os.path.join(HERE, *_rel))
import devmap  # noqa: E402
import gptread  # noqa: E402
import partition  # noqa: E402


class Bad(Exception):
    pass


def load(info_path, head_path, tail_path):
    with open(info_path, "rb") as f:
        info = plistlib.loads(f.read())
    bs, size = info.get("DeviceBlockSize"), info.get("TotalSize")
    if not isinstance(bs, int) or not isinstance(size, int) or bs <= 0 or size % bs:
        raise Bad("diskutil info has no usable DeviceBlockSize/TotalSize")
    with open(head_path, "rb") as f:
        head = f.read()
    with open(tail_path, "rb") as f:
        tail = f.read()
    try:
        return gptread.parse(head, tail, size // bs, bs)
    except gptread.GptError as e:
        raise Bad("GPT unreadable: %s" % e)


def read_base(path):
    out = {}
    with open(path) as f:
        for ln in f:
            g, _, raw = ln.strip().partition(" ")
            if g:
                out[g] = bytes.fromhex(raw)
    return out


def table(g):
    return {devmap.guid_text(e.unique): e.raw for e in g.entries}


def need_base_intact(g, base):
    t = table(g)
    for guid, raw in base.items():
        if guid not in t:
            raise Bad("baseline entry %s is gone" % guid)
        if t[guid] != raw:
            raise Bad("baseline entry %s changed" % guid)
    return t


def rng(text):
    a, _, b = text.partition("-")
    return int(a), int(b)


def cmd_before(a):
    g = load(a.info, a.head, a.tail)
    want = devmap.guid_text(a.anchor_guid)
    anchor = next((e for e in g.entries if devmap.guid_text(e.unique) == want), None)
    if anchor is None:
        raise Bad("anchor %s is not in the table" % want)
    if anchor.last + 1 != a.gap_first:
        raise Bad("anchor ends at %d, the gap is given as starting at %d" % (anchor.last, a.gap_first))
    later = sorted(e.first for e in g.entries if e.first > anchor.last)
    nxt = later[0] if later else None
    if nxt is None or nxt != a.gap_last + 1:
        raise Bad("the free gap after the anchor is %d-%s, the given gap is %d-%d"
                  % (a.gap_first, "?" if nxt is None else nxt - 1, a.gap_first, a.gap_last))
    exp = rng(a.expect)
    try:
        partition.check_placement([(e.first, e.last) for e in g.entries], [], anchor.last, partition.tguid(partition.BASIC_T).hex(),
                                  a.bytes, exp, g.lba, gptread.usable_range(g)[1])
    except partition.PlacementError as e:
        raise Bad(str(e))
    with open(a.base, "w") as f:
        for e in g.entries:
            f.write("%s %s\n" % (devmap.guid_text(e.unique), e.raw.hex()))
    print("placement ok: %d-%d after anchor %s; baseline of %d entries written" % (exp[0], exp[1], want, len(g.entries)))


def cmd_after(a):
    g = load(a.info, a.head, a.tail)
    base = read_base(a.base)
    t = need_base_intact(g, base)
    new = [k for k in t if k not in base]
    if len(new) != 1:
        raise Bad("%d new entries, expected exactly 1" % len(new))
    e = next(x for x in g.entries if devmap.guid_text(x.unique) == new[0])
    if e.type_guid != partition.tguid(partition.BASIC_T):
        raise Bad("the new entry is not a Basic Data partition")
    if (e.first, e.last) != rng(a.expect):
        raise Bad("the new entry is at %d-%d, expected %s" % (e.first, e.last, a.expect))
    print(new[0])


def cmd_restored(a):
    g = load(a.info, a.head, a.tail)
    base = read_base(a.base)
    t = need_base_intact(g, base)
    extra = [k for k in t if k not in base]
    if extra:
        raise Bad("entries not in the baseline: %s" % " ".join(extra))
    print("table equals the baseline (%d entries, byte-identical by GUID)" % len(base))


def main(argv):
    p = argparse.ArgumentParser(prog="c9gate")
    sub = p.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("geom")
    s.add_argument("info")
    for n in ("before", "after", "restored"):
        s = sub.add_parser(n)
        for x in ("info", "head", "tail", "base"):
            s.add_argument(x)
        if n != "restored":
            s.add_argument("--anchor-guid", default=None)
            s.add_argument("--gap-first", type=int, default=None)
            s.add_argument("--gap-last", type=int, default=None)
            s.add_argument("--expect", required=True)
            s.add_argument("--bytes", type=int, required=True)
    s = sub.add_parser("slice")
    s.add_argument("guid")
    s.add_argument("--size", type=int, default=None, help="refuse unless the slice has exactly this many bytes")
    a = p.parse_args(argv)
    try:
        if a.cmd == "geom":
            with open(a.info, "rb") as f:
                d = plistlib.loads(f.read())
            bs, size = d["DeviceBlockSize"], d["TotalSize"]
            alen, hl, tl, _ = gptread.dims(bs)
            print(bs, size // bs, hl, tl)
        elif a.cmd == "slice":
            print(devmap.resolve(a.guid, size=a.size))
        elif a.cmd == "before":
            if None in (a.anchor_guid, a.gap_first, a.gap_last):
                raise Bad("--anchor-guid, --gap-first and --gap-last are required")
            cmd_before(a)
        elif a.cmd == "after":
            cmd_after(a)
        else:
            cmd_restored(a)
    except Bad as e:
        print(str(e))
        return 1
    except (OSError, KeyError, ValueError, devmap.DevmapError, plistlib.InvalidFileException) as e:
        print("unusable input: %s" % e)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
