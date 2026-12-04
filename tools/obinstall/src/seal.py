# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Per-install sealing of the measured slot (Task 4.6): fill the slot region of a release object for one install.

    seal.py fresh  --object <release obj> --gpt <raw dump> --vgid <uuid> --area <f>:<l> [--log <guid>] [--tp <blob>] [--n1 <ftab>]
                   --esp-guid <guid> (--nguid <hex> --eui64 <hex> | --no-nguid) --keyset <id> -o <sealed>
    seal.py update --installed <kernelcache.custom or raw slot/object> --object <new obj> --gpt <live raw dump>
                   [--tp <blob>] [--n1 <ftab>] [--accept-apple-change] --keyset <id> -o <sealed>
    seal.py adopt  --installed <old kernelcache.custom or raw slot/object> --object <new obj> --gpt <live raw dump> --vgid <uuid>
                   [--install-id HEX] [--max-version 1|2] [--tp <blob>] [--n1 <ftab>] --keyset <id> -o <sealed>
    seal.py check  --slot <installed object or raw slot> --gpt <raw dump>        derive verdict for `obinstall check`

An adopt re-binds an installed slot to another volume group (the stub adopting the install that already owns the area, log and
ESP): the same carried fields as an update, but a new vgid and a fresh random install id (or the given one, so a main object and
its rollback object share one id). The Apple set is recomputed from the live table; a difference is printed as `apple_diff`
lines and needs no typed word (the new group is exactly what changed the table). `--max-version 1` seals a v1 slot for an
object that parses v1 only: the N1 pin and ESP fields are dropped with a printed note, and a new N1 is refused.

The release object carries an all-zero slot region at OBJECT_SLOT_OFF; sealing refuses anything else. A fresh seal writes
slot version 2. An update carries these fields from the installed slot unchanged: install_id, vgid, disk_guid, nguid, eui64,
nsze, lba_bytes, mode, area_first, area_last, log_guid, log_first, log_last. It recomputes the Apple set from the live GPT
(a difference is printed as `apple_diff` lines and needs the typed `accept-apple-change`), takes the trackpad blob from the
new extract (kept from the installed slot when none is given), sets n1_size/n1_sha256/esp_guid (new; kept from the installed
v2 slot when no new N1 is given) and sealed_by. The result is checked with the independent derive model against the live
table before it is returned: anything but `window` refuses.
Output: the sealed object, a seal.json record, and md5 + sha256 of the sealed object for out-of-band comparison.

[SECURITY-CRITICAL: what gets measured into the object. Opus review.]
"""
import argparse
import hashlib
import json
import os
import sys
import uuid

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "slot"))
import accept  # noqa: E402
import gptread  # noqa: E402
import obslot  # noqa: E402

SEALED_BY = "obinstall seal 2"
SEALED_BY_ADOPT = "obinstall adopt 1"
OBJECT_SLOT_OFF = accept.OBJECT_SLOT_OFF
ZERO16 = bytes(16)
ESP_TYPE = None  # derive.T_ESP, imported lazily so the module imports without tools/slot on the path


class SealError(Exception):
    pass


def _derive():
    import derive
    return derive


def _guid(g):
    if isinstance(g, (bytes, bytearray)):
        return bytes(g)
    return uuid.UUID(g).bytes_le


def esp_entry_in_area(gpt, area, esp_guid):
    """The ESP-type entry with this unique GUID, wholly inside the area, or a SealError."""
    d = _derive()
    e = gpt.by_unique(esp_guid)
    if e is None:
        raise SealError("esp-guid: no partition with that GUID in the live table")
    if e.type_guid != d.T_ESP:
        raise SealError("esp-guid: the partition is not an ESP")
    if e.first < area[0] or e.last > area[1]:
        raise SealError("esp-guid: the ESP is not inside the install's area")
    return e


def area_esp(gpt, area):
    """The one ESP inside the area (the install's own); refuses none or several."""
    d = _derive()
    esps = [e for e in gpt.entries if e.type_guid == d.T_ESP and e.first >= area[0] and e.last <= area[1]]
    if len(esps) != 1:
        raise SealError("esp-guid: %d ESP entries inside the area (exactly one expected)" % len(esps))
    return esps[0]


def apple_set(gpt, area, log_guid):
    """Raw entries of the live table outside the area, minus the log entry, in array order."""
    af, al = area
    return [e.raw for e in sorted(gpt.entries, key=lambda e: e.index)
            if (e.last < af or e.first > al) and not (log_guid != ZERO16 and e.unique == log_guid)]


def _log_range(gpt, area, log_guid):
    if log_guid == ZERO16:
        return 0, 0
    e = gpt.by_unique(log_guid)
    if e is None:
        raise SealError("log: no partition with the log GUID in the live table")
    if not (e.last < area[0] or e.first > area[1]):
        raise SealError("log: the log partition touches the area")
    return e.first, e.last


def _derive_result(slot, gpt):
    d = _derive()
    geo = d.Geometry(gpt.nsze, 4096, 1, slot["nguid"], slot["eui64"], 1)
    return d.derive(slot, gptread.to_view(gpt), geo, slot["vgid"])


def verdict(slot, gpt):
    r = _derive_result(slot, gpt)
    return "window" if not isinstance(r, str) else r


def window_line(slot, gpt):
    """`window=<first>-<last>[+<log first>-<log last>]`: the window text the firmware prints, from the independent model."""
    import expect
    r = _derive_result(slot, gpt)
    if isinstance(r, str):
        raise SealError("no window to describe (%s)" % r)
    return "window=" + expect.window_text(r)


def _n1_fields(n1, esp_guid):
    if n1 is None:
        return {}
    if not n1:
        raise SealError("n1: empty file")
    return dict(n1_size=len(n1), n1_sha256=hashlib.sha256(n1).digest(), esp_guid=esp_guid)


def build_fresh(gpt, vgid, area, log_guid, tp, n1, esp_guid, nguid, eui64, install_id=None, sealed_by=SEALED_BY, no_nguid=False):
    """The Apple ANS reports NGUID and EUI-64 as all zero (plan facts, row NN=3): that case is `no_nguid=True`, recorded in
    sealed_by like mkslot does; a zero identity without it, or a nonzero one with it, refuses."""
    if vgid == ZERO16:
        raise SealError("the volume group id must not be all zero")
    if len(nguid) != 16 or len(eui64) != 8:
        raise SealError("nguid is 16 bytes, eui64 is 8 bytes")
    if no_nguid:
        if any(nguid) or any(eui64):
            raise SealError("--no-nguid excludes a nonzero NGUID or EUI-64")
        sealed_by = (sealed_by + " no-nguid")[:31]
    elif not (any(nguid) or any(eui64)):
        raise SealError("the namespace identity is all zero: say --no-nguid to bind to neither (recorded in the slot)")
    if gpt.lba != 4096:
        raise SealError("4096-byte blocks only")
    log_guid = log_guid or ZERO16
    lf, ll = _log_range(gpt, area, log_guid)
    esp_entry_in_area(gpt, area, esp_guid)
    f = dict(version=2, install_id=install_id or os.urandom(16), vgid=vgid, disk_guid=gpt.disk_guid, nguid=nguid, eui64=eui64,
             nsze=gpt.nsze, lba_bytes=4096, mode=2 if log_guid != ZERO16 else 1, area_first=area[0], area_last=area[1],
             apple_entries=apple_set(gpt, area, log_guid), log_guid=log_guid, log_first=lf, log_last=ll,
             sealed_by=sealed_by)
    if tp:
        f["tp"] = tp
    f.update(_n1_fields(n1, esp_guid))
    return f


def build_update(old, gpt, tp, n1, accept_change, sealed_by=SEALED_BY, out=print):
    """Fields of the new slot from the installed slot `old` (dict of obslot.parse) and the live table."""
    area = (old["area_first"], old["area_last"])
    if old["mode"] == 0:
        raise SealError("the installed slot is read-only (mode 0): nothing to update")
    if gpt.disk_guid != old["disk_guid"] or gpt.nsze != old["nsze"]:
        raise SealError("the live table is not the disk this install was sealed for (disk GUID or size differs)")
    carried = {k: old[k] for k in ("install_id", "vgid", "disk_guid", "nguid", "eui64", "nsze", "lba_bytes", "mode", "area_first",
                                   "area_last", "log_guid", "log_first", "log_last")}
    apple = apple_set(gpt, area, old["log_guid"])
    if apple != list(old["apple_entries"]):
        lines = accept.diff_lines(old, gpt)
        for ln in lines:
            out("apple_diff: " + ln)
        if not accept_change:
            raise SealError("the Apple partition set differs from the sealed one; sealing needs the typed `accept-apple-change`")
    lf, ll = _log_range(gpt, area, old["log_guid"])
    if (lf, ll) != (old["log_first"], old["log_last"]):
        raise SealError("log: the log partition moved since the install was sealed")
    esp = area_esp(gpt, area)
    f = dict(carried, version=2, apple_entries=apple, sealed_by=sealed_by)
    t = tp if tp else old.get("tp")
    if t:
        f["tp"] = t
    if n1 is not None:
        f.update(_n1_fields(n1, esp.unique))
    elif old.get("n1_size"):
        # no new N1: keep the pinned one, but its ESP must still be this install's ESP
        if old["esp_guid"] != esp.unique:
            raise SealError("esp-guid: the pinned N1's ESP is not the area's ESP any more; give a new --n1")
        f.update(n1_size=old["n1_size"], n1_sha256=old["n1_sha256"], esp_guid=old["esp_guid"])
    return f


def build_adopt(old, gpt, new_vgid, install_id=None, tp=None, n1=None, max_version=2, sealed_by=SEALED_BY_ADOPT, out=print,
                expect_added=None):
    """Fields of the new slot for a new volume group that adopts the area of the installed slot `old`.
    expect_added: unique GUIDs (16 bytes) of the entries this install itself added (the stub). When given, the live Apple set may
    differ from the old slot's only by those ADDED entries; any other difference (R3 baseline drift) is refused, not sealed."""
    if max_version not in (1, 2):
        raise SealError("max-version is 1 or 2")
    if new_vgid == ZERO16:
        raise SealError("the volume group id must not be all zero")
    if new_vgid == old["vgid"]:
        raise SealError("the new volume group id equals the adopted one (that is an update, not an adopt)")
    if old["mode"] == 0:
        raise SealError("the adopt source slot is read-only (mode 0): nothing to adopt")
    if gpt.disk_guid != old["disk_guid"] or gpt.nsze != old["nsze"]:
        raise SealError("the live table is not the disk this install was sealed for (disk GUID or size differs)")
    if install_id is not None and (len(install_id) != 16 or install_id == ZERO16):
        raise SealError("install id: 16 bytes, not all zero")
    if n1 is not None and max_version < 2:
        raise SealError("n1: a version 1 slot cannot pin an N1 (max-version 1)")
    area = (old["area_first"], old["area_last"])
    carried = {k: old[k] for k in ("disk_guid", "nguid", "eui64", "nsze", "lba_bytes", "mode", "area_first", "area_last",
                                   "log_guid", "log_first", "log_last")}
    apple = apple_set(gpt, area, old["log_guid"])
    if apple != list(old["apple_entries"]):
        lines = accept.diff_lines(old, gpt)
        for ln in lines:
            out("apple_diff: " + ln)
        if expect_added is not None:
            allowed = {"ADDED   %s" % accept._guid(g) for g in expect_added}
            other = [ln for ln in lines if ln not in allowed]
            if other:
                raise SealError("the live Apple partition set differs from the adopt source's sealed set beyond this install's own "
                                "entries (%s); sealing it would make that drift the new baseline" % "; ".join(other[:3]))
    if _log_range(gpt, area, old["log_guid"]) != (old["log_first"], old["log_last"]):
        raise SealError("log: the log partition moved since the install was sealed")
    f = dict(carried, install_id=install_id or os.urandom(16), vgid=new_vgid, apple_entries=apple, sealed_by=sealed_by)
    t = tp if tp else old.get("tp")
    if t:
        f["tp"] = t
    if max_version < 2:
        f["version"] = 1
        if old.get("n1_size"):
            out("note: n1 pin and esp_guid dropped (max-version 1: the object parses slot version 1 only)")
        return f
    f["version"] = 2
    esp = area_esp(gpt, area)
    if n1 is not None:
        f.update(_n1_fields(n1, esp.unique))
    elif old.get("n1_size"):
        if old["esp_guid"] != esp.unique:
            raise SealError("esp-guid: the pinned N1's ESP is not the area's ESP any more; give a new --n1")
        f.update(n1_size=old["n1_size"], n1_sha256=old["n1_sha256"], esp_guid=old["esp_guid"])
    return f


def seal_object(obj, slot_bytes):
    """Write the slot into a release object whose slot region is all zero."""
    end = OBJECT_SLOT_OFF + obslot.REGION_SIZE
    if len(obj) < end:
        raise SealError("object too short for the slot region")
    if any(obj[OBJECT_SLOT_OFF:end]):
        raise SealError("object slot region is not all zero (not a release object)")
    return obj[:OBJECT_SLOT_OFF] + slot_bytes + obj[end:]


def finish(obj, fields, gpt, keyset, keyset_line=None):
    """Pack, parse back, derive-check against the live table, embed, describe."""
    try:
        raw = obslot.pack(fields)
    except ValueError as e:
        raise SealError("slot: %s" % e)
    parsed = obslot.parse(raw)
    if isinstance(parsed, str):
        raise SealError("slot: the packed slot does not parse (%s)" % parsed)
    v = verdict(parsed, gpt)
    if v != "window":
        raise SealError("the sealed slot would not open a window on the live table (%s); nothing written" % v)
    sealed = seal_object(obj, raw)
    rec = dict(install_id=parsed["install_id"].hex(), install_id8=parsed["install_id"].hex()[:8], mode=parsed["mode"],
               window_line=window_line(parsed, gpt), keyset_line=keyset_line, vgid=str(uuid.UUID(bytes_le=parsed["vgid"])).upper(),
               area=[parsed["area_first"], parsed["area_last"]], slot_version=parsed["version"],
               slot_sha256=parsed["sha256"].hex(), n1_size=parsed["n1_size"], n1_sha256=parsed["n1_sha256"].hex(),
               esp_guid=str(uuid.UUID(bytes_le=parsed["esp_guid"])).upper() if parsed["n1_size"] else None,
               md5=hashlib.md5(sealed).hexdigest(), object_md5=hashlib.md5(sealed).hexdigest(),
               sha256=hashlib.sha256(sealed).hexdigest(), secureboot_keyset=keyset)
    return sealed, rec


def read_gpt_dump(path):
    with open(path, "rb") as f:
        return gptread.parse_dump(f.read())


def _read(path):
    with open(path, "rb") as f:
        return f.read()


def _write_new(path, data):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())


def main(argv, out=print):
    ap = argparse.ArgumentParser(prog="seal")
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("fresh", "update", "adopt"):
        p = sub.add_parser(name)
        p.add_argument("--object", required=True)
        p.add_argument("--gpt", required=True)
        p.add_argument("--tp")
        p.add_argument("--n1")
        p.add_argument("--keyset", required=True)
        p.add_argument("--keyset-line", default=None, help="the exact `sb: keyset pk=.. kek=.. db=..` line of the enrolled key set (verify compares it)")
        p.add_argument("-o", "--output", required=True)
        if name == "fresh":
            p.add_argument("--vgid", required=True)
            p.add_argument("--area", required=True)
            p.add_argument("--log")
            p.add_argument("--esp-guid", required=True)
            p.add_argument("--nguid", default="00" * 16)
            p.add_argument("--eui64", default="00" * 8)
            p.add_argument("--no-nguid", action="store_true", help="the namespace reports neither (Apple ANS): bind to neither, recorded in sealed_by")
        else:
            p.add_argument("--installed", required=True)
        if name == "update":
            p.add_argument("--accept-apple-change", action="store_true")
        if name == "adopt":
            p.add_argument("--vgid", required=True)
            p.add_argument("--install-id", help="32 hex digits; default a fresh random id")
            p.add_argument("--max-version", type=int, default=2, choices=(1, 2))
    c = sub.add_parser("check")
    c.add_argument("--slot", required=True)
    c.add_argument("--gpt", required=True)
    a = ap.parse_args(argv)
    try:
        gpt = read_gpt_dump(a.gpt)
        if a.cmd == "check":
            slot = accept.read_slot(a.slot)
            v = verdict(slot, gpt)
            out("verdict: %s" % v)
            return 0 if v == "window" else 1
        obj = _read(a.object)
        tp = _read(a.tp) if a.tp else None
        n1 = _read(a.n1) if a.n1 else None
        if a.cmd == "fresh":
            af, _, al = a.area.partition(":")
            f = build_fresh(gpt, _guid(a.vgid), (int(af), int(al)), _guid(a.log) if a.log else None, tp, n1, _guid(a.esp_guid),
                            bytes.fromhex(a.nguid), bytes.fromhex(a.eui64), no_nguid=a.no_nguid)
        elif a.cmd == "adopt":
            iid = bytes.fromhex(a.install_id) if a.install_id else None
            f = build_adopt(accept.read_slot(a.installed), gpt, _guid(a.vgid), iid, tp, n1, a.max_version, out=out)
        else:
            f = build_update(accept.read_slot(a.installed), gpt, tp, n1, a.accept_apple_change, out=out)
        sealed, rec = finish(obj, f, gpt, a.keyset, a.keyset_line)
        _write_new(a.output, sealed)
        with open(a.output + ".json", "x") as jf:
            json.dump(rec, jf, indent=1, sort_keys=True)
    except (SealError, accept.Refused, gptread.GptError, OSError, ValueError) as e:
        out("REFUSED: %s" % e)
        return 2
    out("sealed %s" % a.output)
    out("md5    %s" % rec["md5"])
    out("sha256 %s" % rec["sha256"])
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
