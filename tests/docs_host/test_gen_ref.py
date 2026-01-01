# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import sys
import tomllib

import pytest

import gates
from conftest import ROOT

sys.path.insert(0, str(ROOT / "tools" / "devgen"))
import build  # noqa: E402
import devgen  # noqa: E402
import gen_ref  # noqa: E402

SRC = ROOT / "docs-src"
DEVICES = ROOT / "devices"
T6050 = DEVICES / "t6050" / "j716s.toml"
T6051 = DEVICES / "t6051" / "j716s.toml"


def test_schema_reference_lists_every_key():
    page = gen_ref.schema(SRC / "_notes" / "schema-keys.md")
    keys = (set(devgen.DEVICE_KEYS) | set(devgen.LAYOUT_KEYS) | set(devgen.CPU_KEYS)
            | {"names"} | set(devgen.QUIRK_KEYS))
    for k in sorted(keys):
        assert f"`{k}`" in page, k
    for t in ("[device]", "[layout]", "[cpu]", "[quirks]"):
        assert t in page, t
    assert page.startswith("+++\n")


def test_schema_rejects_missing_or_unknown_key(tmp_path):
    good = (SRC / "_notes" / "schema-keys.md").read_text()
    bad = tmp_path / "s.md"
    bad.write_text(good.replace("`dbg_base`", "`dbg_basex`"))
    with pytest.raises(ValueError):
        gen_ref.schema(bad)


def test_device_page_has_tier_chip_and_board_ids():
    p = gen_ref.device_page(T6050, None)
    assert "Support tier: **supported**" in p
    assert "0x6050" in p and "0xc" in p
    assert "pmc-dvfs-voter" in p and "mcc-adt-carveouts" in p
    assert "0x210e20020" in p
    q = gen_ref.device_page(T6051, None)
    assert "Support tier: **experimental**" in q
    assert "0x6051" in q
    assert "pmc-dvfs-voter" not in q
    assert "No quirks" in q


def test_device_page_appends_notes(tmp_path):
    n = tmp_path / "n.md"
    n.write_text("## Notes\n\nHand-written text.\n")
    p = gen_ref.device_page(T6050, n)
    assert p.rstrip().endswith("Hand-written text.")
    assert "Hand-written text." not in gen_ref.device_page(T6050, None)


def test_device_page_front_matter_is_draft_unverified():
    p = gen_ref.device_page(T6050, None)
    head = tomllib.loads(p.split("+++\n")[1])
    assert head["status"] == "draft"
    assert head["last_verified"] == "not verified"
    assert head["facts_source"] == "own-code"
    assert head["title"] == "Mac17,8 (J716s)"


def test_generated_files_are_current():
    for rel, text in gen_ref.generate_all(ROOT).items():
        assert (SRC / rel).read_text() == text, f"{rel}: run python3 tools/docs/gen_ref.py"


def test_quirks_page_names_every_quirk():
    page = (SRC / "devices" / "quirks.md").read_text()
    with open(DEVICES / "quirks.toml", "rb") as f:
        rows = tomllib.load(f)["quirk"]
    for r in rows:
        assert f"`{r['name']}`" in page, r["name"]


def test_every_descriptor_has_a_nav_page():
    nav = (SRC / "nav.toml").read_text()
    for d in devgen.load_descriptors(str(DEVICES)):
        assert f"m5/devices/{d['soc']}-{d['board']}.md" in nav


def test_device_docs_build_with_zero_gate_findings(tmp_path):
    out = tmp_path / "site"
    build.build(SRC, out, "dev")
    findings = gates.check_all(out, [ROOT], [], False)
    assert findings == [], findings


# Protocol tables under oblink/ are exempt from the hex rule, so no page is expected to warn.
NEUTRALITY_KNOWN = set()


def test_converted_pages_are_neutral(tmp_path):
    out = tmp_path / "site"
    build.build(SRC, out, "dev")
    left = {f.page for f in gates.neutrality_findings(out)}
    assert left <= NEUTRALITY_KNOWN, sorted(left - NEUTRALITY_KNOWN)


def test_every_generation_directory_is_a_family_with_a_descriptor():
    import gen_support
    fams = gen_support.load(ROOT)["families"]
    for base in (SRC, SRC / "_notes" / "pages"):
        for d in base.glob("m[0-9]*"):
            assert d.name in fams and fams[d.name]["devices"], d


def test_gen_ref_runs_isolated_as_documented():
    import subprocess
    r = subprocess.run([sys.executable, "-I", str(ROOT / "tools" / "docs" / "gen_ref.py"),
                        "--root", str(ROOT), "--check"], capture_output=True, text=True)
    assert "ModuleNotFoundError" not in r.stderr, r.stderr
