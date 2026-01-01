# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import json

import pytest

import build
import render


def test_build_deterministic(tmp_path, sample_src):
    a, b = tmp_path / "a", tmp_path / "b"
    build.build(sample_src, a, "dev")
    build.build(sample_src, b, "dev")
    fa = sorted(p.relative_to(a) for p in a.rglob("*") if p.is_file())
    fb = sorted(p.relative_to(b) for p in b.rglob("*") if p.is_file())
    assert fa == fb and fa
    for f in fa:
        assert (a / f).read_bytes() == (b / f).read_bytes(), f


def test_outputs_exist(site):
    for n in ("index.html", "legal/licences.html", "stub.html", "llms.txt",
              "llms-full.txt", "search-index.js", "style.css", "search.js"):
        assert (site / n).is_file(), n


def test_footer_and_release_stamp(tmp_path, sample_src):
    import shutil
    (sample_src / "stub.md").write_text(
        (sample_src / "stub.md").read_text().replace('"draft"', '"reviewed"'))
    out = tmp_path / "o"
    build.build(sample_src, out, "v1.2.3")
    t = (out / "legal" / "licences.html").read_text()
    # REUSE-IgnoreStart
    assert "SPDX-License-Identifier: CC-BY-4.0" in t
    # REUSE-IgnoreEnd
    assert "Copyright 2026 Sasha Kot and OpenBoot contributors" in t
    assert "v1.2.3" in t
    assert '<html lang="en">' in t


def test_release_build_refuses_drafts(tmp_path, sample_src):
    with pytest.raises(build.BuildError, match="draft"):
        build.build(sample_src, tmp_path / "o", "v1.0.0")


def test_draft_banner_rendered(site):
    t = (site / "stub.html").read_text()
    assert 'class="draft-banner"' in t and 'content="draft"' in t


def test_site_assets_relative_depth(site):
    t = (site / "legal" / "licences.html").read_text()
    assert 'href="../style.css"' in t and 'src="../search-index.js"' in t


def test_search_index_content(site):
    t = (site / "search-index.js").read_text()
    assert t.startswith("window.OB_SEARCH=") and t.endswith(";\n")
    data = json.loads(t[len("window.OB_SEARCH="):-2])
    assert [d["p"] for d in data] == ["index.html", "legal/licences.html", "stub.html"]
    assert data[0]["t"] == "Sample home"


def test_llms_files(site):
    t = (site / "llms.txt").read_text()
    assert t.startswith("# Sample\n")
    assert "Created by Sasha Kot" in t
    assert "- [Licences](legal/licences.html): Licence summary for the sample site." in t
    assert "## Legal" in t
    full = (site / "llms-full.txt").read_text()
    assert "# Sample home\nPath: index.html\n" in full
    assert full.index("# Sample home") < full.index("# Licences") < full.index("# Stub page")
    assert "ex:" not in full
    assert "```python" in full


def test_orphan_and_missing_pages(sample_src):
    (sample_src / "orphan.md").write_text((sample_src / "stub.md").read_text())
    with pytest.raises(build.BuildError, match="orphan"):
        build.load_pages(sample_src)
    (sample_src / "orphan.md").unlink()
    (sample_src / "_notes").mkdir()
    (sample_src / "_notes" / "x.md").write_text("notes")
    build.load_pages(sample_src)
    (sample_src / "stub.md").unlink()
    with pytest.raises(build.BuildError, match="missing"):
        build.load_pages(sample_src)


def test_front_matter_validation(sample_src):
    p = sample_src / "legal" / "licences.md"
    good = p.read_text()
    bad = [
        ("status = \"reviewed\"", "status = \"ok\""),
        ("summary = \"Licence summary for the sample site.\"\n", ""),
        ("last_verified = \"n/a\"", "last_verified = \"abc123\""),
        ("last_verified = \"n/a\"", "last_verified = \"n/a\"\nextra = 1"),
        ("+++\n", ""),
    ]
    for old, new in bad:
        p.write_text(good.replace(old, new, 1))
        with pytest.raises(build.BuildError):
            build.load_pages(sample_src)
    p.write_text(good)
    build.load_pages(sample_src)


def test_facts_source_required_for_hex_or_table(sample_src):
    p = sample_src / "legal" / "licences.md"
    p.write_text(p.read_text() + "\nValue 0x4d.\n")
    with pytest.raises(build.BuildError, match="facts_source"):
        build.load_pages(sample_src)
    p.write_text(p.read_text().replace("Value 0x4d.", "Value `ex:0x4d`."))
    build.load_pages(sample_src)
    p.write_text(p.read_text() + "\n| a | b |\n|---|---|\n| 1 | 2 |\n")
    with pytest.raises(build.BuildError, match="facts_source"):
        build.load_pages(sample_src)


def test_last_verified_forms(sample_src):
    p = sample_src / "legal" / "licences.md"
    for v in ("v1.2.3", "ci: make test", "not verified", "n/a"):
        p.write_text(p.read_text().replace('last_verified = "n/a"', f'last_verified = "{v}"'))
        build.load_pages(sample_src)
        p.write_text(p.read_text().replace(f'last_verified = "{v}"', 'last_verified = "n/a"'))


def test_raw_html_escaped():
    html, _ = render.render_markdown("<script>alert(1)</script>\n\nx <b>y</b>\n")
    assert "<script>" not in html and "&lt;script&gt;" in html and "<b>" not in html


def test_md_links_rewritten():
    html, _ = render.render_markdown("[a](x/y.md#z) [b](https://e.org/q.md) [c](#top)\n")
    assert 'href="x/y.html#z"' in html
    assert 'href="https://e.org/q.md"' in html
    assert 'href="#top"' in html


def test_heading_ids_unique():
    html, heads = render.render_markdown("## Same\n\n## Same\n\n### Other thing!\n")
    assert 'id="same"' in html and 'id="same-2"' in html and 'id="other-thing"' in html
    assert [h[0] for h in heads] == [2, 2, 3]


def test_illustrative_markers():
    html, _ = render.render_markdown("`ex:0x10` and `0x20`\n\n```text illustrative\n0x30\n```\n")
    assert '<code class="illustrative">0x10</code>' in html
    assert "<code>0x20</code>" in html
    assert 'hl illustrative' in html.split("</p>")[-1]


def test_table_and_highlight():
    html, _ = render.render_markdown("| a |\n|---|\n| b |\n\n```python\nx = 1\n```\n")
    assert "<table>" in html
    assert 'class="hl"' in html


def test_plain_text_for_search():
    assert render.plain_text("## H\n\nSome `code` and [link](x.md).\n").split() == \
        ["H", "Some", "code", "and", "link."]
