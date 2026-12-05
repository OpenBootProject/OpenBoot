# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""obinstall accept-apple: accept the current Apple partition set of this Mac for one install, from macOS.

Stored form of the value (openboot/src/apple_accept.c): NVRAM variable `ob-apple-accept` of the OpenBoot vendor GUID,
108 upper-case hex characters = "OBACC1" || install_id[16] || live_sha256[32], where live_sha256 is the digest of the raw
Apple entries (those not touching the install's area, minus the log entry) in table order, as tools/slot/derive.py
computes it. The value is bound to the install and to exactly that set. It is a convenience control, not a security
boundary: anyone with root on the Mac can write it.

The command reads the install's slot (read-only), the live raw GPT, runs the independent derive model in live-Apple mode
(it skips only the Apple-set rule R3) and refuses unless every other rule passes. It prints what changed, needs the typed
word `accept`, and needs `replace-accept` to overwrite a value that belongs to another install. It writes with one
`nvram` call and reads the value back.
"""
import argparse
import os
import plistlib
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
for _rel in (("..", "..", "slot"), ("..", "slot")):  # source tree / release tarball layout
    sys.path.insert(0, os.path.join(HERE, *_rel))
import gptread  # noqa: E402
from nvkey import NV_GUID  # noqa: E402

NV_NAME = "ob-apple-accept"
TAG = b"OBACC1"
VALUE_CHARS = 108
OBJECT_SLOT_OFF = 41664512  # install slot inside the layout-3 object (tools/install/install-object.sh)
FIELDS = (("type", 0, 16), ("unique", 16, 32), ("first", 32, 40), ("last", 40, 48), ("attr", 48, 56), ("name", 56, 128))
ZERO16 = bytes(16)


class Refused(Exception):
    pass


def accept_value(install_id: bytes, live_sha: bytes) -> str:
    if len(install_id) != 16 or len(live_sha) != 32:
        raise ValueError("install_id is 16 bytes, live_sha is 32 bytes")
    return (TAG + install_id + live_sha).hex().upper()


def parse_value(text):
    """(install_id, sha) of a stored value, or None when it is not a well formed OBACC1 value."""
    if not isinstance(text, str) or len(text) != VALUE_CHARS or not re.fullmatch(r"[0-9A-F]+", text):
        return None
    raw = bytes.fromhex(text)
    if raw[:6] != TAG:
        return None
    return raw[6:22], raw[22:54]


def _guid(raw16):
    b = raw16
    return "%08X-%04X-%04X-%s-%s" % (int.from_bytes(b[0:4], "little"), int.from_bytes(b[4:6], "little"),
                                      int.from_bytes(b[6:8], "little"), b[8:10].hex().upper(), b[10:16].hex().upper())


def live_apple(slot, gpt):
    """The Apple entries of the live table in table order: used, not touching the area, not the log entry."""
    af, al = slot["area_first"], slot["area_last"]
    lg = slot.get("log_guid", ZERO16)
    return [e for e in gpt.entries if (e.last < af or e.first > al) and not (lg != ZERO16 and e.unique == lg)]


def diff_lines(slot, gpt):
    """Differences between the sealed Apple set and the live one, keyed by unique GUID; a pure order change is a line too."""
    old = {r[16:32]: r for r in slot["apple_entries"]}
    live = live_apple(slot, gpt)
    new = {e.unique: e.raw for e in live}
    out = []
    for u, r in old.items():
        if u not in new:
            out.append("REMOVED %s" % _guid(u))
    for e in live:
        if e.unique not in old:
            out.append("ADDED   %s" % _guid(e.unique))
        elif old[e.unique] != e.raw:
            for name, a, b in FIELDS:
                if old[e.unique][a:b] != e.raw[a:b]:
                    out.append("CHANGED %s %s: %s -> %s" % (_guid(e.unique), name, old[e.unique][a:b].hex(), e.raw[a:b].hex()))
    kept_old = [u for u in old if u in new]
    kept_new = [e.unique for e in live if e.unique in old]
    if kept_old != kept_new:
        out.append("ORDER   table order of the Apple entries changed")
    return out


def evaluate(slot, gpt, derive_mod=None):
    """(live_sha, diff lines). Raises Refused unless the table is acceptable: every rule but R3 passes and R3 is what differs."""
    d = derive_mod
    if d is None:
        import derive as d  # noqa: F811
    geo = d.Geometry(gpt.nsze, slot["lba_bytes"], 1, slot["nguid"], slot["eui64"], 1)
    view = gptread.to_view(gpt)
    r = d.derive(slot, view, geo, slot["vgid"])
    if not isinstance(r, str):
        raise Refused("nothing to accept: the Apple set equals the sealed one (verdict: window)")
    live = d.derive(slot, view, geo, slot["vgid"], skip_r3=True)
    if isinstance(live, str):
        raise Refused("not acceptable: rule %s fails and is not the Apple-set rule" % live)
    sha = live[1]
    return sha, diff_lines(slot, gpt)


# ---- macOS side (every command goes through the injected runner) ----

def read_slot_raw(path):
    """The slot region (REGION_SIZE bytes) of an installed kernelcache.custom file, a whole install object or a bare slot."""
    import obslot
    import im4p
    with open(path, "rb") as f:
        data = f.read()
    if im4p.is_der(data):  # an installed kernelcache.custom file
        try:
            data = im4p.payload(data)
        except im4p.Im4pError as e:
            raise Refused("installed object unreadable: %s" % e)
    if len(data) > obslot.REGION_SIZE and data[:8] != obslot.MAGIC:  # a whole install object
        data = data[OBJECT_SLOT_OFF:OBJECT_SLOT_OFF + obslot.REGION_SIZE]
    return data


def read_slot(path):
    import obslot
    s = obslot.parse(read_slot_raw(path))
    if isinstance(s, str):
        raise Refused("install slot unreadable: %s" % s)
    return s


def read_gpt(run, disk="disk0"):
    """Raw head and tail through dd; size and block size from diskutil. Read only. 4096-byte blocks only; a 512-byte
    DISK IMAGE is read when OB_TEST_IMAGE=1 (tests on the M1), and only if diskutil says it is a disk image."""
    r = run(["diskutil", "info", "-plist", disk], capture_output=True)
    if r.returncode != 0:
        raise Refused("diskutil info %s failed" % disk)
    info = plistlib.loads(r.stdout)
    size, bs = info.get("TotalSize"), info.get("DeviceBlockSize")
    if bs is None:
        raise Refused("diskutil does not report DeviceBlockSize for %s" % disk)
    if bs != gptread.LBA and not (os.environ.get("OB_TEST_IMAGE") == "1" and bs == 512
                                  and info.get("VirtualOrPhysical") == "Virtual" and info.get("BusProtocol") == "Disk Image"):
        raise Refused("%d-byte blocks are not supported (4096 only; 512 only for a disk image with OB_TEST_IMAGE=1)" % bs)
    if not size or size % bs:
        raise Refused("disk size unknown or not a multiple of %d" % bs)
    nsze = size // bs
    _, hl, tl, _ = gptread.dims(bs)
    raw = "/dev/r" + disk
    head = run(["dd", "if=" + raw, "bs=%d" % bs, "count=%d" % hl], capture_output=True)
    tail = run(["dd", "if=" + raw, "bs=%d" % bs, "skip=%d" % (nsze - tl), "count=%d" % tl], capture_output=True)
    if head.returncode != 0 or tail.returncode != 0:
        raise Refused("raw GPT read failed")
    try:
        return gptread.parse(head.stdout, tail.stdout, nsze, bs)
    except gptread.GptError as e:
        raise Refused("GPT unreadable: %s" % e)


def nv_get(run):
    """Stored value text, None when absent. Raises Refused when nvram itself fails.

    Read by name: on macOS 27.3 `nvram -p` / `-xp` never list a variable of a non-Apple GUID (measured on the Mac17,8), so scanning
    the listing finds nothing even right after a successful write. Absent is rc 1 with "data was not found"."""
    key = "%s:%s" % (NV_GUID, NV_NAME)
    r = run(["nvram", key], capture_output=True)
    if r.returncode != 0:
        text = (r.stdout or b"") + (r.stderr or b"")
        if r.returncode == 1 and b"not found" in text:
            return None
        raise Refused("nvram %s failed" % NV_NAME)
    k, _, val = r.stdout.decode("utf-8", "replace").rstrip("\r\n").partition("\t")
    if k.upper() != key.upper():
        raise Refused("nvram printed an unexpected variable name")
    return val.strip()


def run_accept(run, ask, out, slot, gpt):
    iid = slot["install_id"]
    try:
        sha, lines = evaluate(slot, gpt)
    except Refused as e:
        out("REFUSED: %s" % e)
        return 2
    out("Apple partition entries differ from the set sealed with install %s:" % iid.hex())
    for ln in lines:
        out("  " + ln)
    want = accept_value(iid, sha)
    try:
        cur = nv_get(run)
    except Refused as e:
        out("REFUSED: %s" % e)
        return 2
    if cur == want:
        out("already accepted: the stored value matches this install and this exact set; nothing written")
        return 0
    word = "accept"
    if cur is not None:
        p = parse_value(cur.upper() if isinstance(cur, str) else cur)
        if p is None or p[0] != iid:
            out("a value for %s is already stored (another install or unreadable); it will be overwritten"
                % NV_NAME)
            word = "replace-accept"
    if ask('Type "%s" to store the acceptance: ' % word).strip() != word:
        out("not confirmed, nothing changed")
        return 1
    r = run(["nvram", "%s:%s=%s" % (NV_GUID, NV_NAME, want)])
    if r.returncode != 0:
        out("FAILED: nvram refused the write")
        return 4
    try:
        back = nv_get(run)
    except Refused as e:
        out("VERIFY FAILED: %s" % e)
        return 5
    if back != want:
        out("VERIFY FAILED: the value read back differs from the one written")
        return 5
    out("accepted: %s stored and read back" % NV_NAME)
    return 0


def verify_stored(run, slot, gpt):
    """(True, "") when the stored `ob-apple-accept` is exactly the acceptance of this install for the live Apple set, else
    (False, reason). Read only: nvram by name, the live table through the derive model. Used by the adopt hand-off guard."""
    iid = slot["install_id"]
    try:
        cur = nv_get(run)
    except Refused as e:
        return False, str(e)
    if cur is None:
        return False, "no %s is stored" % NV_NAME
    p = parse_value(cur.upper())
    if p is None:
        return False, "the stored %s is not a well formed value" % NV_NAME
    if p[0] != iid:
        return False, "the stored %s belongs to another install (%s)" % (NV_NAME, p[0].hex()[:8])
    try:
        sha, _ = evaluate(slot, gpt)
    except Refused as e:
        return False, str(e)
    if p[1] != sha:
        return False, "the stored %s is for an older Apple partition set (stale)" % NV_NAME
    return True, ""


def run_adopt_accept(run, ask, out, slot, gpt):
    """Stage 1 of an adopt install: accept the Apple set (it now holds the new stub entry) for the adopt source's install.
    0 stored and read back, else the run_accept code."""
    rc = run_accept(run, ask, out, slot, gpt)
    if rc != 0:
        return rc
    ok, why = verify_stored(run, slot, gpt)
    if not ok:
        out("VERIFY FAILED: %s" % why)
        return 5
    out("accepted: %s for %s stored and read back" % (NV_NAME, slot["install_id"].hex()[:8]))
    return 0


def _find_slot(run, vgid, slot_reader):
    """The slot of the object the group's boot policy names (coih), read from the group's own Preboot (read-only mount if needed)."""
    import entry
    import osenum
    cp = osenum.bputil_d(run, vgid)
    words = osenum.coih_words(cp.stdout.decode("utf-8", "replace")) if cp.returncode == 0 else ()
    if not words:
        raise Refused("no coih in the boot policy of group %s: give --object" % vgid)
    with entry.preboot_of_vgid(run, vgid) as pre:
        return slot_reader(entry.installed_object(vgid, words, pre))


def main(argv, run=subprocess.run, ask=input, out=print, slot_reader=read_slot, gpt_reader=read_gpt):
    ap = argparse.ArgumentParser(prog="obinstall accept-apple")
    ap.add_argument("--vgid", required=True, help="volume group of the install to accept for")
    ap.add_argument("--object", help="the install's object (or raw slot file); without it the object is found by the policy's coih in the group's own Preboot")
    ap.add_argument("--disk", default="disk0")
    a = ap.parse_args(argv)
    try:
        if a.object:
            slot = slot_reader(a.object)
        else:
            slot = _find_slot(run, a.vgid, slot_reader)
        if _guid(slot["vgid"]).upper() != a.vgid.upper():
            raise Refused("the slot belongs to volume group %s, not %s" % (_guid(slot["vgid"]), a.vgid.upper()))
        gpt = gpt_reader(run, a.disk)
    except Refused as e:
        out("REFUSED: %s" % e)
        return 2
    return run_accept(run, ask, out, slot, gpt)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
