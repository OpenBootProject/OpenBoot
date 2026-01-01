# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Tests for tools/ui_mtp_mtfw.py: multitouch firmware (mtfw) payload parsing and analysis."""
import base64
import math
import os
import pathlib
import sys

import pytest

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

import ui_mtp_mtfw as m  # noqa: E402

# Optional real firmware, user-supplied: MTFW_PLIST (decoded payload) and MTFW_IM4P (wrapped image).
REAL_PAYLOAD = pathlib.Path(os.environ.get("MTFW_PLIST", "/nonexistent/mtfw.payload.plist"))
REAL_IM4P = pathlib.Path(os.environ.get("MTFW_IM4P", "/nonexistent/mtfw.im4p"))

SYNTH = b"""<?xml version="1.0" encoding="UTF-8"?>
<dict><key>C1FD2,3</key><array>
<dict><key>Address</key><integer size="64">0x10003000</integer>
  <key>Mask</key><integer ID="0" size="64">0xffffffff</integer>
  <key>Type</key><string ID="1">ReadModifyWrite</string>
  <key>Value</key><integer ID="2" size="64">0x2</integer></dict>
<dict><key>Address</key><integer size="64">0x10003060</integer>
  <key>Mask</key><integer IDREF="0"/><key>Type</key><string IDREF="1"/>
  <key>Value</key><integer IDREF="2"/></dict>
<dict><key>Address</key><integer IDREF="3"/>
  <key>Description</key><string>0x0796 (1/2)</string>
  <key>Payload</key><data>
  AAEC AwQF
  Bg==
  </data>
  <key>Type</key><string>Binary</string></dict>
<dict><key>Description</key><string>empty blob</string><key>Payload</key><data></data>
  <key>Address</key><integer ID="3" size="32">0x400a00</integer></dict>
<dict><key>flags</key><array ID="9"><true/><false/></array>
  <key>again</key><array IDREF="9"/>
  <key>fwd</key><integer IDREF="7"/>
  <key>r</key><real>1.5</real>
  <key>dec</key><integer>42</integer>
  <key>late</key><integer ID="7" size="64">0x1088</integer></dict>
</array></dict>
"""


def der_len(n):
    if n < 0x80:
        return bytes([n])
    b = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([0x80 | len(b)]) + b


def tlv(tag, content):
    return bytes([tag]) + der_len(len(content)) + content


def make_im4p(payload, tag=b"mtfw", version=b"1", outer_long3=False):
    body = tlv(0x16, b"IM4P") + tlv(0x16, tag) + tlv(0x16, version) + tlv(0x04, payload)
    if outer_long3:
        # force the 0x83 3-byte length form used by the real file
        return bytes([0x30, 0x80 | 3]) + len(body).to_bytes(3, "big") + body
    return tlv(0x30, body)


# ---------------- plist parsing ----------------

def test_parse_resolves_id_idref_and_hex():
    d = m.parse_mtfw(SYNTH)
    assert list(d.keys()) == ["C1FD2,3"]
    e0, e1 = d["C1FD2,3"][0], d["C1FD2,3"][1]
    assert e0 == {"Address": 0x10003000, "Mask": 0xFFFFFFFF, "Type": "ReadModifyWrite", "Value": 2}
    assert e1 == {"Address": 0x10003060, "Mask": 0xFFFFFFFF, "Type": "ReadModifyWrite", "Value": 2}


def test_parse_forward_idref_and_shared_containers():
    d = m.parse_mtfw(SYNTH)
    e4 = d["C1FD2,3"][4]
    assert e4["fwd"] == 0x1088  # IDREF before its ID
    assert e4["again"] == [True, False] and e4["flags"] == [True, False]
    assert e4["r"] == 1.5 and e4["dec"] == 42


def test_parse_data_base64_to_bytes_with_whitespace_and_empty():
    d = m.parse_mtfw(SYNTH)
    blob = d["C1FD2,3"][2]
    assert blob["Payload"] == bytes([0, 1, 2, 3, 4, 5, 6])
    assert isinstance(blob["Payload"], bytes)
    assert d["C1FD2,3"][3]["Payload"] == b""


def test_parse_idref_forward_reference_to_later_id():
    d = m.parse_mtfw(SYNTH)
    # entry 2 uses IDREF "3" whose ID is defined later in entry 3
    assert d["C1FD2,3"][2]["Address"] == 0x400A00
    assert d["C1FD2,3"][3]["Address"] == 0x400A00


def test_parse_tolerates_trailing_nul_and_bom_and_plist_wrapper():
    wrapped = b"\xef\xbb\xbf" + b'<plist version="1.0">' + SYNTH.split(b"?>", 1)[1].strip() + b"</plist>\x00\x00\n"
    d = m.parse_mtfw(wrapped)
    assert d["C1FD2,3"][0]["Value"] == 2


def test_parse_accepts_str_and_no_xml_header():
    d = m.parse_mtfw("<dict><key>k</key><integer>0x10</integer></dict>\x00")
    assert d == {"k": 16}


def test_parse_rejects_unknown_idref_duplicate_id_and_cycles():
    with pytest.raises(ValueError, match="unknown"):
        m.parse_mtfw(b"<dict><key>a</key><integer IDREF='9'/></dict>")
    with pytest.raises(ValueError, match="duplicate"):
        m.parse_mtfw(b"<dict><key>a</key><integer ID='1'>1</integer><key>b</key><integer ID='1'>2</integer></dict>")
    with pytest.raises(ValueError, match="cycle"):
        m.parse_mtfw(b"<dict><key>a</key><array ID='1'><integer IDREF='1'/></array></dict>")


def test_parse_rejects_malformed_and_non_dict_root():
    with pytest.raises(ValueError):
        m.parse_mtfw(b"<dict><key>a</key>")
    with pytest.raises(ValueError):
        m.parse_mtfw(b"\x00\x01binary")
    with pytest.raises(ValueError, match="dict"):
        m.parse_mtfw(b"<array><integer>1</integer></array>")


def test_parse_detects_compressed_payload():
    with pytest.raises(m.CompressedPayloadError, match="lzfse"):
        m.parse_mtfw(b"bvx2" + b"\x00" * 20)
    with pytest.raises(m.CompressedPayloadError, match="lzss"):
        m.parse_mtfw(b"complzss" + b"\x00" * 20)
    assert issubclass(m.CompressedPayloadError, ValueError)


# ---------------- IM4P ----------------

def test_im4p_parses_short_and_long_length_forms():
    payload = SYNTH
    for long3 in (False, True):
        im = m.parse_im4p_bytes(make_im4p(payload, outer_long3=long3))
        assert im.tag == "mtfw" and im.version == "1"
        assert im.payload == payload
        assert im.compression is None


def test_im4p_reports_compression_without_crashing():
    im = m.parse_im4p_bytes(make_im4p(b"bvx2" + b"\x01" * 16))
    assert im.compression == "lzfse"
    im = m.parse_im4p_bytes(make_im4p(b"complzss" + b"\x01" * 16))
    assert im.compression == "lzss"
    im = m.parse_im4p_bytes(make_im4p(b"bvx9" + b"\x01" * 16))
    assert im.compression == "apple-bvx"


def test_im4p_rejects_wrong_fourcc_and_truncation(tmp_path):
    bad = make_im4p(SYNTH).replace(b"IM4P", b"IM4R", 1)
    with pytest.raises(ValueError, match="IM4P"):
        m.parse_im4p_bytes(bad)
    good = make_im4p(SYNTH)
    with pytest.raises(ValueError):
        m.parse_im4p_bytes(good[:-10])
    p = tmp_path / "x.im4p"
    p.write_bytes(good)
    assert m.load_im4p(p).payload == SYNTH


# ---------------- analysis helpers ----------------

def test_entropy_extremes():
    assert m.entropy(b"\x00" * 1000) == 0.0
    assert abs(m.entropy(bytes(range(256)) * 4) - 8.0) < 1e-9
    assert m.entropy(b"") == 0.0


def test_magic_identifies_known_headers():
    assert m.magic_info(b"MTFW\x00\x00")["kind"] == "MTFW"
    assert m.magic_info(b"IM4P\x00")["kind"] == "IM4P"
    assert m.magic_info(b"\x7fELF\x02")["kind"] == "ELF"
    assert m.magic_info(b"\xcf\xfa\xed\xfe" + b"\x00" * 8)["kind"] == "Mach-O 64"
    mi = m.magic_info(bytes(range(16)))
    assert mi["kind"] == "unknown" and mi["first16_hex"].startswith("00 01 02")


def test_register_ops_and_page_grouping():
    d = m.parse_mtfw(SYNTH)
    ops = m.register_ops(d)
    assert [hex(o.address) for o in ops] == ["0x10003000", "0x10003060"]
    assert all(o.mask == 0xFFFFFFFF and o.type == "ReadModifyWrite" for o in ops)
    groups = m.group_registers(ops, page=0x1000)
    assert list(groups) == [0x10003000]
    assert len(groups[0x10003000]) == 2


def test_blobs_names_and_dump(tmp_path):
    d = m.parse_mtfw(SYNTH)
    blobs = m.blobs(d)
    names = [b.name for b in blobs]
    assert names == ["0x0796_1_2", "empty_blob"]
    written = m.dump_blobs(d, tmp_path)
    assert (tmp_path / "0x0796_1_2.bin").read_bytes() == bytes([0, 1, 2, 3, 4, 5, 6])
    assert (tmp_path / "empty_blob.bin").read_bytes() == b""
    assert len(written) == 2


def test_sections_classification():
    d = m.parse_mtfw(SYNTH)
    kinds = [m.classify_entry(e) for e in d["C1FD2,3"]]
    assert kinds == ["register", "register", "blob", "blob", "other"]


# ---------------- real firmware (skipped when the dump is absent) ----------------

@pytest.mark.skipif(not REAL_PAYLOAD.exists(), reason="set MTFW_PLIST / MTFW_IM4P to run against real firmware")
def test_real_payload_structure():
    d = m.parse_mtfw(REAL_PAYLOAD.read_bytes())
    arr = d["C1FD2,3"]
    assert len(arr) == 14
    blobs = m.blobs(d)
    assert [b.name for b in blobs] == [
        "0x0796_1_2", "0x0796_2_2", "J716-touchcal-dummy-0x0796", "J716-forcecal-dummy-0x0796",
    ]
    assert [len(b.data) for b in blobs] == [65248, 10908, 2492, 392]
    assert [b.address for b in blobs] == [0x0, 0x400A00, 0x400000, 0x10009580]


@pytest.mark.skipif(not REAL_IM4P.exists(), reason="set MTFW_PLIST / MTFW_IM4P to run against real firmware")
def test_real_im4p_matches_payload():
    im = m.load_im4p(REAL_IM4P)
    assert im.tag == "mtfw" and im.compression is None
    assert im.payload == REAL_PAYLOAD.read_bytes()


# ---------------- added: vector table, pointer xrefs, report rendering ----------------

def test_magic_identifies_arm32_vector_table():
    vec = b"\x18\xf0\x9f\xe5" * 8  # ldr pc, [pc, #0x18] x8
    assert m.magic_info(vec)["kind"] == "ARM32 vector table"


def test_pointer_xrefs_between_blobs():
    import struct as _s
    a = _s.pack("<I", 0x400010) + _s.pack("<I", 0x400000) + _s.pack("<I", 0xDEAD)
    parsed = {"C1FD2,3": [
        {"Address": 0x0, "Description": "A", "Payload": a},
        {"Address": 0x400000, "Description": "B", "Payload": b"\x00" * 0x100},
    ]}
    xr = m.pointer_xrefs(parsed)
    assert xr[("A", "B")] == 2
    assert ("B", "A") not in xr


def test_render_does_not_label_non_interface_entry_as_interface():
    parsed = {"C1FD2,3": [
        {"Type": "Config", "Config": {"Interface Config": [
            {"Reporters": [], "bInterfaceNumber": 0, "InterfaceName": "multi-touch", "InterfaceType": "HID"},
            {"HIDRecorder Descriptor": {"enable": True}},
        ]}},
    ]}
    text = m.render_structure(parsed)
    assert "Interface `multi-touch`" in text
    assert "Interface `None`" not in text
    assert "HIDRecorder Descriptor" in text
