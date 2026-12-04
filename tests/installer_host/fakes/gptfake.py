# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Synthetic two-gap GPT of the same shape as a real Mac (legacy install in the middle, two free gaps), shifted and rounded,
plus a fake `diskutil` that edits a GPT image, renumbers `disk0sN` after every write and can reorder the array."""
import os
import plistlib
import re
import sys
from types import SimpleNamespace

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(ROOT, "tools", "obinstall", "src"))

import gptread  # noqa: E402
from gptread import Entry  # noqa: E402

G = gptread.G
NSZE = 41_500_006
DISK = b"\x5a" * 16
VG_LEG = b"\x31" * 16
NGUID = b"\x11" * 16
EUI = b"\x22" * 8

# layout (LBAs): iSC, container, legacy ESP/MSR/Basic/WinRE (area), gap A, log, gap B, recovery
AREA = (30_000_256, 39_999_999)
GAP_A = (40_000_000, 40_634_999)  # 635,000 LBAs: holds 2.5 GB (610,352 LBAs) but not 2.5 GiB (655,360)
LOG = (40_635_000, 40_700_535)
RECOVERY = (40_885_000, 41_499_999)
CONTAINER = (128_006, 30_000_000)


def base_entries():
    return [G.entry(G.T_APFS_ISC, G.uid(10), 6, 128_005, 0, "iSC"),
            G.entry(G.T_APFS, G.uid(11), *CONTAINER, 0, "Container"),
            G.entry(G.T_ESP, G.uid(1), 30_000_256, 30_128_255, 0, "EFI"),
            G.entry(G.T_MSR, G.uid(2), 30_128_256, 30_160_255),
            G.entry(G.T_BASIC, G.uid(3), 30_160_259, 39_500_000),  # 3-LBA hole before it
            G.entry(G.T_WINRE, G.uid(4), 39_500_001, 39_999_999),
            G.entry(G.T_BASIC, G.uid(900), *LOG, 0, "OBLLLOG"),
            G.entry(G.T_RECOVERY, G.uid(12), *RECOVERY, 0, "Recovery")]


def gpt(entries=None, nsze=NSZE):
    ents = base_entries() if entries is None else entries
    return gptread.Gpt(nsze, DISK, tuple(Entry(i, e) for i, e in enumerate(ents)))


def legacy_slot(g=None):
    g = g or gpt()
    ap = [e.raw for e in g.entries if e.last < AREA[0] or e.first > AREA[1]]
    ap = [r for r in ap if r[16:32] != G.uid(900)]
    return dict(empty=False, mode=2, vgid=VG_LEG, disk_guid=DISK, nsze=g.nsze, lba_bytes=4096, nguid=NGUID, eui64=EUI,
                area_first=AREA[0], area_last=AREA[1], apple_entries=ap, log_guid=G.uid(900), log_first=LOG[0],
                log_last=LOG[1])


class FakeDisk:
    """argv -> result. Edits `self.g`; `writes` counts write commands (for interruption tests)."""

    def __init__(self, g, reorder=False, misplace=0, resize_off=0, stop_at_write=None, tamper=None, rule="measured",
                 extra_entry=None, fail_after_write=False):
        self.g, self.reorder, self.misplace, self.resize_off = g, reorder, misplace, resize_off
        self.rule = rule
        self.extra_entry = extra_entry  # a raw entry the next addPartition also creates (APFS reserved partitions etc.)
        self.fail_after_write = fail_after_write  # addPartition writes, then reports failure
        self.stop_at_write, self.tamper = stop_at_write, tamper
        self.epoch = 0
        self.writes = 0
        self.log = []
        self.counter = 1000

    # numbering: by LBA order, shifted by the epoch so names go stale after every write
    def _dev(self, e):
        order = sorted(self.g.entries, key=lambda x: x.first)
        return "disk0s%d" % (order.index(e) + 1 + self.epoch)

    def _by_dev(self, dev):
        for e in self.g.entries:
            if self._dev(e) == dev:
                return e
        return None

    def read_gpt(self):
        return gptread.parse_dump(gptread.encode(self.g))

    def _set(self, ents):
        ents = sorted(ents, key=lambda e: e.first)
        if self.reorder:
            ents = list(reversed(ents))
        self.g = gptread.with_entries(self.g, [Entry(i, e.raw) for i, e in enumerate(ents)])

    def _gaps(self):
        cur, out = 6, []
        for e in sorted(self.g.entries, key=lambda e: e.first):
            if e.first > cur:
                out.append((cur, e.first - 1))
            cur = max(cur, e.last + 1)
        if cur <= self.g.nsze - 7:
            out.append((cur, self.g.nsze - 7))
        return out

    def _start_rule(self, t, cur, n):
        """Where addPartition puts a partition whose free extent starts at `cur`. 'measured' is what diskutil does on a
        disk image (see tests/installer_mac/FACTS.md); the others are deliberately different diskutils."""
        MIB = 256
        up = lambda v, m: (v + m - 1) // m * m  # noqa: E731
        exact = {G.T_ESP, G.T_MSR, G.T_WINRE, G.T_APFS}
        if self.rule == "measured":
            if t in exact:
                return cur, cur + n - 1
            first = up(cur, MIB)
            return first, (cur + n) // MIB * MIB - 1
        if self.rule == "all-aligned":  # every type rounded inward to 1 MiB
            first = up(cur, MIB)
            return first, (cur + n) // MIB * MIB - 1
        if self.rule == "all-exact":
            return cur, cur + n - 1
        if self.rule == "gap128":  # a 128 MiB gap after the anchor
            first = cur + 128 * MIB
            return first, first + n - 1
        if self.rule == "align-up-256":  # the old fake: start rounded up, length exact
            first = up(cur, 256)
            return first, first + n - 1
        raise AssertionError(self.rule)

    def _wrote(self):
        self.writes += 1
        self.epoch += 1
        if self.tamper:
            self.tamper(self)

    def __call__(self, argv, capture_output=False, **kw):
        argv = tuple(argv)
        self.log.append(argv)
        ok = SimpleNamespace(returncode=0, stdout=b"")
        bad = SimpleNamespace(returncode=1, stdout=b"")
        if argv[:3] == ("diskutil", "info", "-plist"):
            for e in self.g.entries:
                import uuid
                if str(uuid.UUID(bytes_le=e.unique)).upper() == argv[3].upper():
                    return SimpleNamespace(returncode=0, stdout=plistlib.dumps(
                        {"DeviceIdentifier": self._dev(e), "DiskUUID": argv[3].upper(), "ParentWholeDisk": "disk0",
                         "TotalSize": (e.last - e.first + 1) * 4096}))
            return bad
        if argv[0] in ("diskutil", "newfs_msdos"):
            if self.stop_at_write is not None and self.writes >= self.stop_at_write:
                raise KeyboardInterrupt("interrupted")
        if argv[:2] == ("diskutil", "addPartition"):
            anchor = self._by_dev(argv[2])
            if anchor is None or not re.match(r"^\d+B$", argv[5]):
                return bad
            n = int(argv[5][:-1]) // 4096
            t = G.T_APFS if argv[3] == "APFS" else G.guid_bytes(argv[3].strip("%"))
            nxt = min([e.first for e in self.g.entries if e.first > anchor.last] + [self.g.nsze - 6])
            cur = anchor.last + 1
            first, last = self._start_rule(t, cur, n)
            first += self.misplace
            last += self.misplace
            if last < first:
                return bad
            if last >= nxt:  # MediaKit shortens a request to the free extent when the disk has that much free space in total
                free = sum(b - a + 1 for a, b in self._gaps())
                if n > free or first >= nxt:
                    return bad
                last = nxt - 1
            self.counter += 1
            raw = G.entry(t, G.uid(self.counter), first, last, 0, "new")
            ents = list(self.g.entries) + [Entry(99, raw)]
            if self.extra_entry is not None:
                ents.append(Entry(98, self.extra_entry))
                self.extra_entry = None
            self._set(ents)
            self._wrote()
            return bad if self.fail_after_write else ok
        if argv[:3] == ("diskutil", "apfs", "resizeContainer"):
            e = self._by_dev(argv[3])
            if e is None or not re.match(r"^\d+B$", argv[4]):
                return bad
            last = e.first + int(argv[4][:-1]) // 4096 - 1 + self.resize_off
            raw = bytearray(e.raw)
            raw[40:48] = last.to_bytes(8, "little")
            self._set([Entry(x.index, bytes(raw)) if x is e else x for x in self.g.entries])
            self._wrote()
            return ok
        if argv[0] == "newfs_msdos":
            m = re.match(r"^/dev/r(disk0s\d+)$", argv[-1])
            if not m or self._by_dev(m.group(1)) is None:
                return bad
            self._wrote()
            return ok
        return bad
