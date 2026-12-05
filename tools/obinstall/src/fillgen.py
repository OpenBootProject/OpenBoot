# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Generator of the 1TR kit of an in-container stub group (IC11): `fill.sh`, its list, the reduced BuildManifest and the bundle record.

The stub group lives in the same APFS container as the running macOS, so its Preboot and Recovery directories are in the SHARED
Preboot and Recovery volumes, which macOS cannot write (SIP). They are written from a 1TR by `step2/fill.sh.in`. This module bakes
every id, digest and path into that script and returns the kit files; nothing here touches a disk.

    kit_files(...) -> {relative path: bytes}      fill.sh, ob1tr.sh, fill.list, BuildManifest.plist, stub-bundle.json, kit.md5

Rules (same as step2gen): every baked value is checked against a strict pattern before it is rendered, no placeholder may be left,
names with TAB, newline, `..`, a leading `/`, a backslash or a `.part` suffix are refused, the per-install apticket and the source
BuildManifest.plist are never listed (the board's own global apticket.<board>.im4m is, exactly once), and test knobs are baked only with test=True.
[SECURITY-CRITICAL: the list is the whole write plan of a root shell in 1TR. Opus review.]
"""
import hashlib
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import step2gen  # noqa: E402

KIT_DIR = "OpenBoot/1tr"                # on the stub System volume
TAB = "\t"
MD5_RE = re.compile(r"^[0-9a-f]{32}$")
NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9 ._()-]{0,62}$")
BUILD_RE = re.compile(r"^[A-Za-z0-9._ ()-]{1,64}$")
APTICKET_RE = re.compile(r"(^|/)apticket\.[^/]*\.im4m$")
TICKET_RE = re.compile(r"^apticket\.[a-z][a-z0-9]{1,15}\.im4m$")   # the board's own global ticket at the top of restore/ (no ECID): the only one allowed
EXCLUDED = ("BuildManifest.plist", "stub-bundle.json")   # the first comes reduced from the kit, the second from the record


class FillgenError(Exception):
    pass


def safe_rel(rel):
    """A relative member name the fill may use: no TAB/newline/backslash/NUL, no empty, `.` or `..` component, no leading `/`, no .part."""
    if not isinstance(rel, str) or not rel or rel.startswith("/") or rel.endswith(".part"):
        raise FillgenError("unsafe member name %r" % (rel,))
    if any(c in rel for c in ("\t", "\n", "\r", "\\", "\0")):
        raise FillgenError("unsafe member name %r" % (rel,))
    if any(p in ("", ".", "..") for p in rel.split("/")):
        raise FillgenError("unsafe member name %r" % (rel,))
    return rel


def _check_md5(v, what):
    if not isinstance(v, str) or not MD5_RE.match(v):
        raise FillgenError("%s is not a lower-case md5" % what)
    return v


def _check_size(v, what):
    if not isinstance(v, int) or isinstance(v, bool) or v < 0:
        raise FillgenError("%s is not a size" % what)
    return v


def _check_uuid(v, what):
    if not isinstance(v, str) or not step2gen.UUID_RE.match(v):
        raise FillgenError("%s is not a UUID" % what)
    return v.upper()


def _check_link_target(t):
    """A relative link that stays inside the tree (the member_list already refuses the others); TAB/newline would break the list."""
    if not isinstance(t, str) or not t or t.startswith("/") or any(c in t for c in ("\t", "\n", "\r", "\0", "\\")):
        raise FillgenError("unsafe link target %r" % (t,))
    return t


def list_text(members, links, base, admin, kit_extra, rbp):
    """The fill list, sorted: kind, md5, size, destination, source. See the header of fill.sh.in."""
    rows = []
    tickets = 0
    for m in members:
        rel = safe_rel(m["rel"])
        if TICKET_RE.match(rel):
            tickets += 1
        elif rel in EXCLUDED or APTICKET_RE.search(rel):
            raise FillgenError("member %s must not be copied (per-install ticket, another path or reduced file)" % rel)
        rows.append(("f", _check_md5(m["md5"], rel), _check_size(m["size"], rel), rel, rel))
    if tickets != 1:
        raise FillgenError("the list needs exactly one global apticket.<board>.im4m (bputil verifies the manifest with it), got %d" % tickets)
    for rel, tgt in sorted(links.items()):
        rows.append(("l", "-", "-", safe_rel(rel), _check_link_target(tgt)))
    rows.append(("a", _check_md5(admin["md5"], "admin md5"), _check_size(admin["size"], "admin size"),
                 safe_rel(admin["dst"]), safe_rel(admin["src"])))
    rows.append(("r", _check_md5(base["md5"], "BaseSystem md5"), _check_size(base["size"], "BaseSystem size"),
                 safe_rel(base["dst"]), safe_rel(base["src"])))
    for dst, name, data in kit_extra:
        rows.append(("m", hashlib.md5(data).hexdigest(), len(data), safe_rel(dst), safe_rel(name)))
    seen = set()
    for r in rows:   # one destination, one entry
        key = ("rv", r[3]) if r[0] == "r" else ("pb", rbp + "/" + r[3] if r[0] in ("f", "l") else r[3])
        if key in seen:
            raise FillgenError("duplicate destination %s" % r[3])
        seen.add(key)
    rows.sort(key=lambda r: (r[0] == "l", r[0], r[3]))      # files first, links last (the script also runs two passes)
    return "".join(TAB.join(str(c) for c in r) + "\n" for r in rows)


def kit_files(stub_vgid, src_vgid, legacy_vgid, pb_uuid, rv_uuid, s_uuid, d_uuid, name_s, name_d, build, rbp, members, links, base,
              admin, bm_md5, legacy_kc_rel, legacy_kc_md5, reduced_manifest, bundle_record, test=False, prev_kit_ids=()):
    """-> {path relative to <stub System>/OpenBoot/1tr/: bytes}: fill.sh, ob1tr.sh (visit 1), fill.list, BuildManifest.plist,
    stub-bundle.json, kit.md5 (md5 of every other file).

    members: [{"rel", "size", "md5"}] of the source Preboot/<src>/restore (no apticket, no BuildManifest.plist); links {rel: target};
    base {"src": "usr/standalone/firmware/<name>.dmg" (below Recovery/<src>), "dst": the same below Recovery/<stub>, "size", "md5"};
    admin {"src": "var/db/AdminUserRecoveryInfo.plist" (below Preboot/<src>), "dst": the same below Preboot/<stub>, "size", "md5"};
    bm_md5: md5 of the source restore/BuildManifest.plist; reduced_manifest: bytes of the stub's one-identity manifest;
    bundle_record: the stub-bundle.json dict; legacy_kc_rel: the installed legacy kernelcache below Preboot/<legacy>/ and its md5."""
    stub, src, leg = (_check_uuid(v, n) for v, n in ((stub_vgid, "stub vgid"), (src_vgid, "source vgid"), (legacy_vgid, "legacy vgid")))
    if len({stub, src, leg}) != 3:
        raise FillgenError("stub, source and legacy group ids must be three different ids")
    pb, rv, sv, dv = (_check_uuid(v, n) for v, n in ((pb_uuid, "Preboot uuid"), (rv_uuid, "Recovery uuid"), (s_uuid, "System uuid"), (d_uuid, "Data uuid")))
    if len({pb, rv, sv, dv}) != 4:
        raise FillgenError("the four volume UUIDs must differ")
    for n, v in (("System volume name", name_s), ("Data volume name", name_d)):
        if not isinstance(v, str) or not NAME_RE.match(v):
            raise FillgenError("%s is not a plain name" % n)
    if not isinstance(build, str) or not BUILD_RE.match(build):
        raise FillgenError("bad build string")
    safe_rel(rbp)
    if not re.match(r"^[A-Za-z0-9._/-]+$", rbp):
        raise FillgenError("bad restore bundle path")
    safe_rel(legacy_kc_rel)
    if not re.match(r"^[A-Za-z0-9._/-]+$", legacy_kc_rel):
        raise FillgenError("bad legacy kernelcache path")
    if not isinstance(prev_kit_ids, (list, tuple)):
        raise FillgenError("prev_kit_ids is not a list")
    prev = " ".join(_check_md5(v, "previous kit id") for v in prev_kit_ids)
    _check_md5(bm_md5, "source BuildManifest md5")
    _check_md5(legacy_kc_md5, "legacy kernelcache md5")
    if not isinstance(reduced_manifest, bytes) or not reduced_manifest:
        raise FillgenError("no reduced BuildManifest")
    record = dict(bundle_record)
    record_bytes = (json.dumps(record, sort_keys=True, indent=1) + "\n").encode()
    extra = [(rbp + "/BuildManifest.plist", "BuildManifest.plist", reduced_manifest), ("stub-bundle.json", "stub-bundle.json", record_bytes)]
    lst = list_text(members, links, base, admin, extra, rbp)
    kit_id = hashlib.md5(lst.encode()).hexdigest()
    tpl = open(os.path.join(step2gen.step2_dir(), "fill.sh.in")).read()
    script = step2gen._render(tpl, {
        "OB_STUB": stub, "OB_MAC": src, "OB_LEG": leg, "OB_PB_UUID": pb, "OB_RV_UUID": rv, "OB_S_UUID": sv, "OB_D_UUID": dv,
        "OB_NAME_S": name_s, "OB_NAME_D": name_d, "OB_BUILD": build, "OB_RBP": rbp, "OB_BM_MD5": bm_md5, "OB_LEGKC": legacy_kc_rel,
        "OB_LEGKCMD5": legacy_kc_md5, "OB_KIT_ID": kit_id, "OB_PREV_KITS": prev, "OB_TEST": "1" if test else "0"})
    orch = step2gen._render(open(os.path.join(step2gen.step2_dir(), "ob1tr.sh.in")).read(), {
        "OB_STUB": stub, "OB_LEG": leg, "OB_S_UUID": sv, "OB_NAME_S": name_s, "OB_BUILD": build, "OB_KIT_ID": kit_id, "OB_PREV_KITS": prev, "OB_TEST": "1" if test else "0"})
    files = {"fill.sh": script.encode(), "ob1tr.sh": orch.encode(), "fill.list": lst.encode(), "BuildManifest.plist": reduced_manifest,
             "stub-bundle.json": record_bytes}
    files["kit.md5"] = "".join("%s  %s\n" % (hashlib.md5(files[n]).hexdigest(), n) for n in sorted(files)).encode()
    return files


def main(argv=None):
    print("fillgen is a library: tools/obinstall/src/hooks.py calls kit_files()", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
