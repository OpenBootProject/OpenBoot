# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host tests of what the installed-OpenBoot chain makes and sends before it touches the machine: the boot object (the ref's own obpack.py, then a byte-for-byte check
here), the push tool's source and its gate, the upload by hash, and the hold-tool gate that now waits for a proxy-stage machine. No hardware, no network, no real git.
"""
import hashlib, json, os, pathlib, subprocess, zlib

import pytest

import test_hwrun as T
import test_hwrun_held as H
import test_hwrun_tadfu_run as R

hw, m1 = T.hw, T.m1
OBPACK = T.FIX / "sideload-ref" / "tools" / "obpack.py"
GOOD_JSON = {"firmware_base": 0x10110000000, "firmware_size": 0x800000, "firmware_entry": 0x10110011800, "fv_base": 0x10110020000, "fv_size": 0x7e0000}


def cp(rc=0, out=""):
    return subprocess.CompletedProcess([], rc, out, "")


def packable(tmp_path, monkeypatch, js=GOOD_JSON, packer=None, cleared=True, **kw):
    """A run that has built and proved an image (0x2000000 bytes) and staged a cleared firmware (8 MiB); the ref's tools/obpack.py is the fixture."""
    tmp_path.mkdir(parents=True, exist_ok=True)
    run = hw.Run(T.args("probe", **kw), link=None, rundir=str(tmp_path))
    img, fd = tmp_path / "openboot.bin", tmp_path / "firmware.fd"
    img.write_bytes(bytes(range(256)) * (0x2000000 // 256))
    fd.write_bytes(b"EDK2" * (0x800000 // 4))
    (tmp_path / "handoff.json").write_text(json.dumps(js))
    run.sha, run.short = "c" * 40, "ccccccc"
    run.img, run.proofs = str(img), {"bin": hw.sha256(str(img))}
    run.fd, run.json, run.fd_cleared = str(fd), str(tmp_path / "handoff.json"), cleared
    monkeypatch.setattr(hw, "git_blob", lambda sha, path: (packer if packer is not None else OBPACK.read_bytes()) if path == "tools/obpack.py" else None)
    return run


# ------------------------------------------------------------------------------------------------ the object
def test_the_object_is_packed_by_the_refs_own_obpack_and_checked_here(tmp_path, monkeypatch):
    run = packable(tmp_path, monkeypatch)
    run.plan_object()
    # the fixture is the layout-2 packer: accepted for one release, with a warning
    assert os.path.getsize(run.obj) == hw.OBJECT_SIZE_L2 == 0x2804000 and run.obj_full is True
    assert hw.object_layout_note(run.obj) is not None
    assert hw.object_problems(run.obj, run.img, run.fd) == []
    o = run.res["object"]
    assert o["image_sha256"] == run.proofs["bin"] and o["fd_sha256"] == hw.sha256(run.fd) and o["payload_tag"] == "ccccccc"
    assert run.obj_crc == zlib.crc32(open(run.obj, "rb").read()) and o["crc32"] == "0x%08x" % run.obj_crc
    assert run.fd_crc == zlib.crc32(open(run.fd, "rb").read()) and run.fd_tag == hw.sha256(run.fd)[:16]      # what the new image's `fd` must say
    assert o["obpack_sha256"] == hashlib.sha256(OBPACK.read_bytes()).hexdigest()


REAL_OBPACK = pathlib.Path(__file__).resolve().parents[2] / "tools" / "obpack.py"


def test_a_layout_3_object_is_packed_checked_and_carries_no_warning(tmp_path, monkeypatch):
    run = packable(tmp_path, monkeypatch, packer=REAL_OBPACK.read_bytes())
    run.plan_object()
    assert os.path.getsize(run.obj) == hw.OBJECT_SIZE == 0x2844000 and run.obj_full is True
    assert hw.object_layout_note(run.obj) is None
    assert hw.object_problems(run.obj, run.img, run.fd) == []
    # the FD sits behind the 256 KiB slot: a package with the FD at the layout-2 offset is not this object
    with open(run.obj, "rb") as f:
        f.seek(0x2000000 + 0x44000)
        assert f.read(4) == b"EDK2"


def test_a_layout_3_object_with_the_firmware_in_the_wrong_slot_is_refused(tmp_path, monkeypatch):
    run = packable(tmp_path, monkeypatch, packer=REAL_OBPACK.read_bytes())
    run.plan_object()
    with open(run.obj, "r+b") as f:
        f.seek(0x2000000 + 0x44000)
        f.write(b"XXXX")
    assert any("firmware slot" in p for p in hw.object_problems(run.obj, run.img, run.fd))


def test_an_image_that_is_not_the_proved_one_is_not_packed(tmp_path, monkeypatch):
    run = packable(tmp_path, monkeypatch)
    open(run.img, "ab").write(b"x")
    with pytest.raises(hw.Stop) as e:
        run.plan_object()
    assert e.value.kind == "REFUSED" and "proofs" in e.value.reason and run.obj is None


def test_a_firmware_that_was_not_cleared_is_not_packed(tmp_path, monkeypatch):
    run = packable(tmp_path, monkeypatch, cleared=False)
    with pytest.raises(hw.Stop) as e:
        run.plan_object()
    assert e.value.kind == "REFUSED" and "SAFE_FDS" in e.value.reason


def test_a_firmware_that_does_not_fit_the_package_is_not_packed(tmp_path, monkeypatch):
    run = packable(tmp_path, monkeypatch, js=dict(GOOD_JSON, firmware_base=0x10020000000))
    with pytest.raises(hw.Stop) as e:
        run.plan_object()
    assert e.value.kind == "REFUSED" and "firmware_base" in e.value.reason


def test_a_ref_without_obpack_cannot_load_the_installed_openboot(tmp_path, monkeypatch):
    run = packable(tmp_path, monkeypatch)
    monkeypatch.setattr(hw, "git_blob", lambda sha, path: None)
    with pytest.raises(hw.Stop) as e:
        run.plan_object()
    assert e.value.kind == "USAGE" and "obpack" in e.value.reason


LYING_PACKER = b'''import sys
a = sys.argv
if a[1] == "pack":
    open(a[a.index("-o") + 1], "wb").write(b"\\x07" * 0x2000000 + b"OBFDPKG1" + bytes(0x3FF8) + b"\\x09" * 0x800000)
print("obpack: PASS size=0x2804000")
'''


def test_a_packer_that_lies_is_caught_by_the_byte_check(tmp_path, monkeypatch):
    """The ref's packer says PASS for an object that is neither the proved image nor the cleared firmware: the run compares the bytes itself."""
    run = packable(tmp_path, monkeypatch, packer=LYING_PACKER)
    with pytest.raises(hw.Stop) as e:
        run.plan_object()
    assert e.value.kind == "REFUSED" and "proved" in e.value.reason and run.obj is None


def test_a_packer_that_fails_is_refused_with_its_line(tmp_path, monkeypatch):
    run = packable(tmp_path, monkeypatch, packer=b'import sys\nprint("obpack: FAIL the image is 0x1 bytes, not 0x2000000")\nsys.exit(1)\n')
    with pytest.raises(hw.Stop) as e:
        run.plan_object()
    assert e.value.kind == "REFUSED" and "obpack pack" in e.value.reason and "0x2000000" in e.value.reason


# ------------------------------------------------------------------------------------------------ the push tool's source
SRC = b"// a tool that talks to the debug device\n"


def tool_run(tmp_path, monkeypatch, data=SRC, **kw):
    tmp_path.mkdir(parents=True, exist_ok=True)
    run = hw.Run(T.args("probe", **kw), link=None, rundir=str(tmp_path))
    run.sha = "c" * 40
    monkeypatch.setattr(hw, "git_blob", lambda sha, path: data if path == "tools/host/tadfu_push.m" else None)
    return run


def test_the_listed_reviewed_source_is_the_only_one(tmp_path):
    assert set(hw.TADFU_SOURCES) == {"2672cd9a686e93fd2f06d8c0da87bd6b7447d21f3505c09471f20eaf09f9f06d"}


def test_a_listed_source_is_taken_and_recorded(tmp_path, monkeypatch):
    monkeypatch.setitem(hw.TADFU_SOURCES, hashlib.sha256(SRC).hexdigest(), "test")
    run = tool_run(tmp_path, monkeypatch)
    run.tadfu_tool()
    assert pathlib.Path(run.tadfu_src).read_bytes() == SRC
    assert run.res["tadfu"]["tool"] == {"sha256": hashlib.sha256(SRC).hexdigest(), "listed": True, "what": "test", "reason": None}


def test_an_unlisted_source_needs_the_callers_reason(tmp_path, monkeypatch):
    run = tool_run(tmp_path, monkeypatch)
    with pytest.raises(hw.Stop) as e:
        run.tadfu_tool()
    assert e.value.kind == "REFUSED" and "--tadfu-tool-ok" in e.value.reason and run.tadfu_src is None
    ok = tool_run(tmp_path / "ok", monkeypatch, tadfu_tool_ok="read it, owner go")
    ok.tadfu_tool()
    t = ok.res["tadfu"]["tool"]
    assert t["listed"] is False and t["reason"] == "read it, owner go" and t["sha256"] == hashlib.sha256(SRC).hexdigest()


def test_a_blank_reason_is_no_reason(tmp_path, monkeypatch):
    with pytest.raises(hw.Stop) as e:
        tool_run(tmp_path, monkeypatch, tadfu_tool_ok="  ").tadfu_tool()
    assert e.value.kind == "REFUSED" and "needs a reason" in e.value.reason


def test_a_ref_without_the_tool_cannot_push(tmp_path, monkeypatch):
    run = tool_run(tmp_path, monkeypatch, data=None)
    with pytest.raises(hw.Stop) as e:
        run.tadfu_tool()
    assert e.value.kind == "USAGE" and "tadfu_push.m" in e.value.reason


# ------------------------------------------------------------------------------------------------ upload by hash
def blob_run(tmp_path):
    tmp_path.mkdir(parents=True, exist_ok=True)
    run = hw.Run(T.args("probe"), link=None, rundir=str(tmp_path))
    a, b = tmp_path / "a", tmp_path / "b"
    a.write_bytes(b"object")
    b.write_bytes(b"tool")
    return run, {hw.sha256(str(a)): str(a), hw.sha256(str(b)): str(b)}


def test_the_object_and_the_tool_go_up_by_hash_and_are_verified_on_the_m1(tmp_path, monkeypatch):
    run, blobs = blob_run(tmp_path)
    cmds, have = [], []

    def sh(cmd, **kw):
        cmds.append(cmd)
        if cmd[0] == "ssh":
            return cp(0, "".join("%s  %s\n" % (h, h) for h in have))
        have[:] = list(blobs)                                       # scp put them there
        return cp(0)
    monkeypatch.setattr(hw, "sh", sh)
    run.m1_blobs(blobs)
    assert [c[0] for c in cmds] == ["ssh", "scp", "scp", "ssh"]
    assert {c[-1].split("/")[-1] for c in cmds if c[0] == "scp"} == set(blobs)
    assert run.blob == {p: "%s/blobs/%s" % (hw.M1DIR, h) for h, p in blobs.items()}


def test_blobs_the_m1_already_holds_are_not_sent_again(tmp_path, monkeypatch):
    run, blobs = blob_run(tmp_path)
    cmds = []
    monkeypatch.setattr(hw, "sh", lambda cmd, **kw: cmds.append(cmd) or cp(0, "".join("%s  %s\n" % (h, h) for h in blobs)))
    run.m1_blobs(blobs)
    assert [c[0] for c in cmds] == ["ssh"]


def test_a_blob_that_arrives_wrong_is_refused(tmp_path, monkeypatch):
    run, blobs = blob_run(tmp_path)
    monkeypatch.setattr(hw, "sh", lambda cmd, **kw: cp(0, "") if cmd[0] == "ssh" else cp(0))      # the M1 never reports the hash
    with pytest.raises(hw.Stop) as e:
        run.m1_blobs(blobs)
    assert e.value.kind == "REFUSED" and "sha256" in e.value.reason


def test_an_unreachable_m1_is_a_hardware_failure(tmp_path, monkeypatch):
    run, blobs = blob_run(tmp_path)
    monkeypatch.setattr(hw, "sh", lambda cmd, **kw: cp(255, ""))
    with pytest.raises(hw.Stop) as e:
        run.m1_blobs(blobs)
    assert e.value.kind == "HW"


def test_chain_tadfu_sends_none_of_the_m1n1_chains_blobs(tmp_path, monkeypatch):
    run = hw.Run(T.args("probe", chain="tadfu"), link=None, rundir=str(tmp_path))
    (tmp_path / "img").write_bytes(b"i")
    run.img, run.proofs, run.fd, run.json, run.held = str(tmp_path / "img"), {"bin": hw.sha256(str(tmp_path / "img"))}, None, None, None
    cmds = []
    monkeypatch.setattr(hw, "sh", lambda cmd, **kw: cmds.append(cmd) or cp(0, "2\n"))
    run.m1_prepare()
    assert run.blob == {} and "shasum" not in " ".join(c[-1] for c in cmds)          # the kit only
    (tmp_path / "img").write_bytes(b"changed")
    with pytest.raises(hw.Stop):                                                       # the image is still the proved one
        run.m1_prepare()


# ------------------------------------------------------------------------------------------------ the hold tool's gate waits for a proxy-stage machine
class Both(H.OtherTool, R.TadfuRun):
    """A ref whose obhold tool is not a reviewed one (H.OtherTool), run through the installed-OpenBoot chain (TadfuRun)."""
    pass


def both(tmp_path, machine, **kw):
    link = R.FakeM5(machine, object=R.TadfuRun.obj_bytes)
    tmp_path.mkdir(parents=True, exist_ok=True)
    run = Both(H.hargs("probe", **dict(dict(held="auto"), **kw)), link=link, rundir=str(tmp_path))
    return run, link


# ------------------------------------------------------------------------------------------------ the command line
def test_the_command_line_has_the_chain_options(monkeypatch, tmp_path):
    got = {}

    class Stopper(Exception):
        pass

    class FakeRun:
        def __init__(self, a, rundir=None):
            got["a"] = a
            raise Stopper()
    monkeypatch.setattr(hw, "Run", FakeRun)
    monkeypatch.setattr(hw, "HWDIR", str(tmp_path / "hw"))
    monkeypatch.setattr(hw.signal, "signal", lambda *a: None)
    with pytest.raises(Stopper):
        hw.main(["probe", "--ref", "main", "--label", "c1"])
    assert got["a"].chain == "tadfu"
    with pytest.raises(Stopper):
        hw.main(["probe", "--ref", "main", "--label", "c2", "--chain", "tadfu"])
    assert got["a"].chain == "tadfu"
    with pytest.raises(SystemExit):
        hw.main(["probe", "--ref", "main", "--label", "c3", "--chain", "m1n1"])
