# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Independent Python model of derive_window: slot + live GPT + geometry + VGID -> write window or a refusal.

Written from the rule list (R0 slot state, R1 binding, R2' canonical GPT geometry, R2 4096-byte LBAs, R3 Apple
entries verbatim, R4 area sane, R5 only Windows inside, R6 ESP, R7 result). It operates on a slot given as a dict and
does not depend on the binary slot layout.

slot keys: empty(bool), mode(0 readonly,1 window,2 window+log), vgid, disk_guid, nsze, lba_bytes, nguid, eui64,
           area_first, area_last, apple_entries(list of 128-byte entries), log_guid, log_first, log_last.
Returns Window or a reason string.
"""
import hashlib
import struct
import zlib
from dataclasses import dataclass
from typing import List, Optional, Tuple, Union

from gptmodel import (ENTRY_COUNT, ENTRY_SIZE, HDR_SIZE, REV, T_BASIC, T_ESP, T_MSR, T_WINRE, Geometry, GptView)

WIN_TYPES = (T_ESP, T_MSR, T_BASIC, T_WINRE)
ZERO16 = b"\0" * 16
MAX_APPLE = 16
REASONS = ("slot-empty slot-readonly slot-vgid disk-guid slot-geometry nn ns-id gpt-geometry gpt-rev gpt-hdrsize "
           "gpt-crc gpt-mismatch lba-size apple-entries apple-count usable straddle type dup-guid esp-dup "
           "esp-outside log-dup log-inside log-overlap").split()


@dataclass(frozen=True)
class Window:
    first: int
    last: int
    log_first: Optional[int]
    log_last: Optional[int]
    esp_guid: Optional[bytes]


class Refuse(Exception):
    def __init__(self, why):
        assert why in REASONS, why
        self.why = why


def _hdr(h: bytes):
    if len(h) < HDR_SIZE or h[:8] != b"EFI PART":
        raise Refuse("gpt-geometry")
    rev, hsize, crc = struct.unpack_from("<III", h, 8)
    my, alt, fu, lu = struct.unpack_from("<QQQQ", h, 24)
    guid = h[56:72]
    elba, cnt, esz, acrc = struct.unpack_from("<QIII", h, 72)
    return dict(rev=rev, hsize=hsize, crc=crc, my=my, alt=alt, fu=fu, lu=lu, guid=guid, elba=elba, cnt=cnt,
                esz=esz, acrc=acrc, raw=h)


def _check_hdr(d):
    if d["rev"] != REV:
        raise Refuse("gpt-rev")
    if d["hsize"] != HDR_SIZE:
        raise Refuse("gpt-hdrsize")
    raw = bytearray(d["raw"][:HDR_SIZE])
    struct.pack_into("<I", raw, 16, 0)
    if zlib.crc32(bytes(raw)) & 0xFFFFFFFF != d["crc"]:
        raise Refuse("gpt-crc")


def _entries(arr: bytes):
    out = []
    for i in range(ENTRY_COUNT):
        e = arr[i * ENTRY_SIZE:(i + 1) * ENTRY_SIZE]
        t = e[:16]
        if t == ZERO16:
            continue
        first, last = struct.unpack_from("<QQ", e, 32)
        out.append((e, t, e[16:32], first, last))
    return out


def _live_parts(v: GptView, g: Geometry):
    """R2 + R2': returns (primary header dict, used entries)."""
    if g.lba_bytes != 4096:
        raise Refuse("lba-size")
    if len(v.pri_entries) != ENTRY_COUNT * ENTRY_SIZE or len(v.bak_entries) != ENTRY_COUNT * ENTRY_SIZE \
            or len(v.pri_hdr) < HDR_SIZE or len(v.bak_hdr) < HDR_SIZE:
        raise Refuse("gpt-geometry")
    p, b = _hdr(v.pri_hdr), _hdr(v.bak_hdr)
    for d in (p, b):
        _check_hdr(d)
    alen = ENTRY_COUNT * ENTRY_SIZE // g.lba_bytes
    if (p["cnt"], p["esz"], b["cnt"], b["esz"]) != (ENTRY_COUNT, ENTRY_SIZE, ENTRY_COUNT, ENTRY_SIZE):
        raise Refuse("gpt-geometry")
    if p["my"] != 1 or p["alt"] != g.nsze - 1 or p["elba"] != 2:
        raise Refuse("gpt-geometry")
    if b["my"] != g.nsze - 1 or b["alt"] != 1 or b["elba"] != g.nsze - 1 - alen:
        raise Refuse("gpt-geometry")
    for arr, d in ((v.pri_entries, p), (v.bak_entries, b)):
        if zlib.crc32(arr) & 0xFFFFFFFF != d["acrc"]:
            raise Refuse("gpt-crc")
    if v.pri_entries != v.bak_entries or (p["guid"], p["fu"], p["lu"]) != (b["guid"], b["fu"], b["lu"]):
        raise Refuse("gpt-mismatch")
    if p["fu"] < 2 + alen or p["lu"] > g.nsze - 2 - alen or p["fu"] > p["lu"]:
        raise Refuse("gpt-geometry")
    return p, _entries(v.pri_entries)


def _touch(e, af, al):
    return not (e[4] < af or e[3] > al)


def _inside(e, af, al):
    return e[3] >= af and e[4] <= al


def derive(slot: Optional[dict], v: GptView, g: Geometry, vgid: bytes,
           skip_r3: bool = False) -> Union[Window, str, Tuple[Window, bytes]]:
    try:
        w, live = _derive(slot, v, g, vgid, skip_r3)
    except Refuse as r:
        return r.why
    return (w, live) if skip_r3 else w


def _derive(slot, v, g, vgid, skip_r3):
    # R0
    if not slot or slot.get("empty"):
        raise Refuse("slot-empty")
    if slot["mode"] not in (1, 2):
        raise Refuse("slot-readonly")
    # R1 (needs no GPT except the disk GUID)
    if vgid is None or vgid == ZERO16 or slot["vgid"] != vgid:
        raise Refuse("slot-vgid")
    if (slot["nsze"], slot["lba_bytes"]) != (g.nsze, g.lba_bytes) or slot["nguid"] != g.nguid \
            or slot["eui64"] != g.eui64:
        raise Refuse("slot-geometry")
    if g.nn != 1:
        raise Refuse("nn")
    if g.nsid != 1:
        raise Refuse("ns-id")
    if len(v.pri_hdr) < HDR_SIZE or v.pri_hdr[:8] != b"EFI PART":
        raise Refuse("gpt-geometry")
    if v.pri_hdr[56:72] != slot["disk_guid"]:
        raise Refuse("disk-guid")
    # R2, R2'
    p, ents = _live_parts(v, g)
    af, al = slot["area_first"], slot["area_last"]
    # R4 area sane (also covers area beyond nsze, LBAs 0..5, backup structures)
    if af > al or af < p["fu"] or al > p["lu"]:
        raise Refuse("usable")
    for e in ents:
        if e[3] > e[4] or e[3] < p["fu"] or e[4] > p["lu"]:
            raise Refuse("usable")
    # log entry: ours, outside the Apple set; a log GUID on two entries is its own refusal
    lg = slot.get("log_guid", ZERO16)
    log_ents = [e for e in ents if lg != ZERO16 and e[2] == lg]
    if len(log_ents) > 1:
        raise Refuse("log-dup")
    guids = [e[2] for e in ents]
    if len(set(guids)) != len(guids) or ZERO16 in guids:
        raise Refuse("dup-guid")
    # R3 Apple set = used entries not touching the area, minus our log entry
    apple = [e for e in ents if not _touch(e, af, al) and e not in log_ents]
    h = hashlib.sha256()
    for e in apple:
        h.update(e[0])
    live_sha = h.digest()
    if not skip_r3:
        want = list(slot["apple_entries"])
        if len(want) > MAX_APPLE or len(want) != len(apple):
            raise Refuse("apple-count")
        if any(a[0] != w for a, w in zip(apple, want)):
            raise Refuse("apple-entries")
    # R5
    inside_ents = [e for e in ents if _touch(e, af, al) and e not in log_ents]
    for e in inside_ents:
        if not _inside(e, af, al):
            raise Refuse("straddle")
    for e in inside_ents:
        if e[1] not in WIN_TYPES:
            raise Refuse("type")
    # R6
    if any(e[1] == T_ESP for e in apple):
        raise Refuse("esp-outside")
    esps = [e for e in inside_ents if e[1] == T_ESP]
    if len(esps) > 1:
        raise Refuse("esp-dup")
    # R7 + log window
    lf = ll = None
    if log_ents:
        le = log_ents[0]
        if _touch(le, af, al):
            raise Refuse("log-inside")
        if (le[3], le[4]) != (slot["log_first"], slot["log_last"]) or any(
                not (a[4] < le[3] or a[3] > le[4]) for a in apple):
            raise Refuse("log-overlap")
        lf, ll = le[3], le[4]
    w = Window(af, al, lf, ll, esps[0][2] if esps else None)
    return w, live_sha
