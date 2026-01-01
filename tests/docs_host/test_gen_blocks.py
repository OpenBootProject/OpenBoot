# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Hardware blocks page: classification of device-tree nodes against the component table."""
import re
import struct
import sys

import pytest

from conftest import ROOT

sys.path.insert(0, str(ROOT / "tools" / "adtsan"))
import adtlib  # noqa: E402
import gen_blocks  # noqa: E402

FIXTURE = ROOT / "tests" / "dbg_host" / "fixtures" / "t6050_adt_analysis.bin"
DEVCOMP = ROOT / "openboot" / "src" / "devcomp.c"


def node(name, compat=None, reg=True, children=()):
    props = [adtlib.Prop("name", name.encode() + b"\0")]
    if compat is not None:
        props.append(adtlib.Prop("compatible", b"".join(c.encode() + b"\0" for c in compat)))
    if reg:
        props.append(adtlib.Prop("reg", struct.pack("<QQ", 0x1000, 0x100)))
    return adtlib.Node(props, list(children))


def tree(*arm_io_children):
    chosen = adtlib.Node([adtlib.Prop("name", b"chosen\0"),
                          adtlib.Prop("chip-id", struct.pack("<I", 0x1234)),
                          adtlib.Prop("board-id", struct.pack("<I", 0x5))])
    arm = node("arm-io", None, False, arm_io_children)
    root = adtlib.Node([adtlib.Prop("name", b"device-tree\0")], [chosen, arm])
    return adtlib.emit(root)


def test_component_table_is_read_from_devcomp_c():
    comps = gen_blocks.load_components(DEVCOMP)
    by = {c["name"]: c for c in comps}
    assert by["aic"]["versions"] == ["aic,1", "aic,2", "aic,3"]
    assert by["aic"]["needed"] is True and by["atc-phy"]["needed"] is False
    assert by["dptx-phy"]["src"] == "dcp/dptx_phy.c"
    assert len(comps) == 13


def test_classify_green_yellow_red():
    comps = gen_blocks.load_components(DEVCOMP)
    assert gen_blocks.classify(["aic,2"], comps)[0] == "green"
    colour, comp = gen_blocks.classify(["aic,9", "x"], comps)
    assert colour == "yellow" and comp["name"] == "aic"
    assert gen_blocks.classify(["something,else"], comps) == ("red", None)


def test_analyse_counts_and_demotion_without_reg():
    comps = gen_blocks.load_components(DEVCOMP)
    adt = tree(node("aic", ["aic,2"]), node("mcc", ["mcc,t6000"], reg=False),
               node("dart-x", ["dart,t8110"]), node("odd", ["vendor,thing"]),
               node("nocompat", None), node("deep", None, True, [node("leaf", ["iommu-mapper"])]))
    r = gen_blocks.analyse(adt, comps)
    assert (r["green"], r["yellow"], r["red"]) == (2, 1, 2)
    assert r["needed_ok"] is True
    yellow = [x for x in r["rows"] if x["colour"] == "yellow"][0]
    assert yellow["path"] == "/arm-io/mcc" and "reg" in yellow["why"]


def test_missing_needed_block_is_reported():
    comps = gen_blocks.load_components(DEVCOMP)
    r = gen_blocks.analyse(tree(node("aic", ["aic,2"])), comps)
    assert r["needed_ok"] is False and r["missing"] == ["dart", "mcc"]


def test_bad_adt_raises():
    with pytest.raises(ValueError):
        gen_blocks.analyse(b"\x01\x00", gen_blocks.load_components(DEVCOMP))


def test_counts_equal_the_firmware_analyzer_on_the_m5_pro_fixture():
    # The same counts the C analyzer (tests/dbg_host/build/devanalyze) prints for this fixture.
    r = gen_blocks.analyse(FIXTURE.read_bytes(), gen_blocks.load_components(DEVCOMP))
    assert (r["green"], r["yellow"], r["red"]) == (63, 7, 396)
    assert r["needed_ok"] is True


def test_page_lists_names_and_compatibles_but_no_addresses():
    page = gen_blocks.blocks_page(ROOT, "m5")
    assert page.startswith("+++\n")
    assert "`/arm-io/aic`" in page
    assert "| Compatible | Nodes | Named by path in the code |" in page
    assert not re.search(r"\b0[xX][0-9a-fA-F]{2}", page)


def test_page_rejects_family_without_fixture():
    with pytest.raises(ValueError):
        gen_blocks.blocks_page(ROOT, "m1")


def test_bucket_is_named_for_the_component_table_not_for_missing_drivers():
    page = gen_blocks.blocks_page(ROOT, "m5")
    assert "### Compatibles not in the analyzer's component table" in page
    assert "### Compatibles with no driver" not in page
    assert "| No driver |" not in page


def test_code_paths_read_literals_and_formats(tmp_path):
    (tmp_path / "a.c").write_text('x("/arm-io/sgx"); y("/arm-io/atc-phy%d"); z("/chosen");')
    pats = gen_blocks.load_code_paths(tmp_path)
    assert gen_blocks.path_named(pats, "/arm-io/sgx")
    assert gen_blocks.path_named(pats, "/arm-io/atc-phy3")
    assert not gen_blocks.path_named(pats, "/arm-io/atc-phy3/x")
    assert not gen_blocks.path_named(pats, "/arm-io/mtp")


def test_path_bound_nodes_are_marked_on_the_m5_page():
    page = gen_blocks.blocks_page(ROOT, "m5")
    row = next(ln for ln in page.splitlines() if ln.startswith("| `usb-drd,t6050`"))
    assert row.split("|")[3].strip() == "3"                 # all three nodes are named by path in openboot/src
    assert "an empty cell is not proof" in page


def test_analyse_marks_rows_by_path():
    adt = tree(node("sgx", ["gpu,t6050"]), node("zzz", ["zzz,1"]))
    comps = gen_blocks.load_components(DEVCOMP)
    pats = gen_blocks.load_code_paths(ROOT / "openboot" / "src")
    r = gen_blocks.analyse(adt, comps, pats)
    by = {x["path"]: x["by_path"] for x in r["rows"]}
    assert by == {"/arm-io/sgx": True, "/arm-io/zzz": False}
