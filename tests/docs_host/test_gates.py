# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import shutil

import gates


def run(site, facts=None, deny=(), release=False):
    return {f.code for f in gates.check_all(site, facts, list(deny), release)}


def edit(site, rel, old, new):
    p = site / rel
    t = p.read_text()
    assert old in t, (rel, old)
    p.write_text(t.replace(old, new, 1))


def test_clean_sample_passes(site):
    assert run(site) == set()


def test_rejects_private_path(site):
    edit(site, "index.html", "This is a sample page.", "See /home/someone/x.")
    assert "private-path" in run(site)
    edit(site, "index.html", "/home/someone/x", "./scratch/y and /Users/z")
    assert "private-path" in run(site)


def test_rejects_rfc1918(site):
    for ip in ("10.1.2.3", "192.168.0.7", "172.16.5.5", "172.31.255.1"):
        edit(site, "index.html", "This is a sample page.", f"host {ip} here.")
        assert "private-ip" in run(site), ip
        edit(site, "index.html", f"host {ip} here.", "This is a sample page.")
    edit(site, "index.html", "This is a sample page.", "host 172.32.0.1 and 8.8.8.8.")
    assert "private-ip" not in run(site)


def test_unknown_hex_constant_fails(site, facts):
    edit(site, "index.html", "This is a sample page.", "Value 0xdead1234 here.")
    assert "unknown-hex" in run(site, facts)


def test_known_hex_constant_passes(site, facts):
    edit(site, "index.html", "This is a sample page.", "Value 0x4D and 0x01000 here.")
    assert "unknown-hex" not in run(site, facts)


def test_illustrative_hex_ignored_and_no_corpus_fails_closed(site):
    # the sample stub has marked values only
    assert "unknown-hex" not in run(site)
    edit(site, "index.html", "This is a sample page.", "Value 0x4d here.")
    assert "unknown-hex" in run(site, None)


def test_facts_corpus_excludes_site_and_docs_src(tmp_path, site):
    root = tmp_path / "root"
    (root / "docs-src").mkdir(parents=True)
    (root / "docs-src" / "page.md").write_text("0xabcdef\n")
    (root / "docs-src" / "hardware-results.md").write_text("0x7777\n")
    corpus = gates.facts_corpus(root, site)
    assert 0x7777 in corpus and 0xABCDEF not in corpus


def test_denied_path_name_fails(site):
    edit(site, "index.html", "This is a sample page.", "see docs-src/m5/hardware-results.md now.")
    assert "denied-path" in run(site, deny=["docs-src/m5/hardware-results.md"])
    assert "denied-path" not in run(site, deny=["other/thing"])


def test_missing_footer_fails(site):
    # REUSE-IgnoreStart
    edit(site, "index.html", "SPDX-License-Identifier: CC-BY-4.0", "x")
    # REUSE-IgnoreEnd
    assert "footer" in run(site)


def test_missing_copyright_fails(site):
    edit(site, "stub.html", "Copyright 2026 Sasha Kot and OpenBoot contributors", "x")
    assert "footer" in run(site)


def test_broken_anchor_fails(site):
    edit(site, "index.html", "legal/licences.html#code", "legal/licences.html#nope")
    assert "broken-anchor" in run(site)


def test_broken_link_fails(site):
    edit(site, "index.html", 'href="stub.html"', 'href="gone.html"')
    assert "broken-link" in run(site)


def test_skipped_heading_level_fails(site):
    edit(site, "legal/licences.html", "<h2", "<h4")
    assert "heading-order" in run(site)


def test_second_h1_fails(site):
    edit(site, "legal/licences.html", "<h2", "<h1")
    assert "heading-order" in run(site)


def test_missing_alt_fails(site):
    edit(site, "index.html", "This is a sample page.", '<img src="x.png">')
    assert "image-alt" in run(site)


def test_wrong_lang_fails(site):
    edit(site, "index.html", 'lang="en"', 'lang="de"')
    assert "lang" in run(site)


def test_home_credit_required(site):
    edit(site, "index.html", "Created by Sasha Kot.", "Made.")
    assert "home-credit" in run(site)


def test_page_sets_equal(site):
    assert "page-set" not in run(site)
    edit(site, "llms.txt", "- [Stub page](stub.html): A draft stub.\n", "")
    assert "page-set" in run(site)


def test_page_set_llms_full_and_search(site):
    t = (site / "llms-full.txt").read_text()
    i = t.index("# Stub page")
    (site / "llms-full.txt").write_text(t[:i])
    assert "page-set" in run(site)


def test_page_set_search_index(site):
    (site / "extra.html").write_text((site / "stub.html").read_text())
    assert "page-set" in run(site)


def test_draft_banner_and_release_refuses(site):
    assert "draft-in-release" not in run(site)
    assert "draft-in-release" in run(site, release=True)
    edit(site, "stub.html", 'class="draft-banner"', 'class="nothing"')
    assert "draft-banner" in run(site)


def test_status_meta_required(site):
    edit(site, "index.html", 'name="ob-status"', 'name="other"')
    assert "front-matter" in run(site)


def test_hex_page_needs_facts_source(site):
    edit(site, "stub.html", 'name="ob-facts-source"', 'name="other"')
    assert "front-matter" in run(site)


def test_search_index_is_global_js_no_fetch(site):
    idx = (site / "search-index.js").read_text()
    assert idx.startswith("window.OB_SEARCH=")
    assert "fetch(" not in (site / "search.js").read_text()
    assert run(site) == set()
    (site / "search.js").write_text("fetch('x')")
    assert "network" in run(site)


def test_external_asset_fails(site):
    edit(site, "index.html", "</head>", '<script src="https://cdn.example.org/a.js"></script></head>')
    assert "network" in run(site)


# ---- neutrality (warning level), required sections of generation driver pages ----

import build  # noqa: E402

SECTIONS = ("Hardware on this generation", "How the code reaches it", "Firmware and tunables",
            "Status", "Not verified or unknown")


def make_site(tmp_path, sample_src, pages):
    """Build the sample site plus extra pages {rel: (body text, [h2 titles])}; returns the site dir."""
    nav = (sample_src / "nav.toml").read_text()
    for rel, (body, h2) in pages.items():
        heads = "".join(f"## {h}\n\ntext\n\n" for h in h2)
        dst = sample_src / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_text('+++\ntitle = "T %s"\nsummary = "s"\nstatus = "draft"\nfacts_source = "spec"\nlast_verified = "not verified"\n+++\n\n'
                       % rel.replace("/", " ").replace(".md", "") + body + "\n\n" + heads)
        nav += f'\n[[section]]\ntitle = "S {rel}"\npages = ["{rel}"]\n'
    (sample_src / "nav.toml").write_text(nav)
    out = tmp_path / "site2"
    build.build(sample_src, out, "dev")
    return out


def neutral(site):
    return list(gates.neutrality_findings(site))


def test_neutrality_flags_soc_board_model_and_hex(tmp_path, sample_src):
    site = make_site(tmp_path, sample_src,
                     {"drivers/x.md": ("On the T6050 board J716s, Mac17,8, the M5 Pro, value 0x1234.", [])})
    got = {f.page: f for f in neutral(site)}
    msg = got["drivers/x.html"].msg
    for tok in ("T6050", "J716s", "Mac17,8", "M5 Pro", "0x1234"):
        assert tok in msg, tok


def test_neutrality_allows_a_bare_generation_name_and_illustrative_values(tmp_path, sample_src):
    site = make_site(tmp_path, sample_src, {"drivers/y.md": ("The M5 series. `ex:0x1234`", [])})
    assert not [f for f in neutral(site) if f.page == "drivers/y.html"]


def test_neutrality_hex_is_exempt_under_oblink_only(tmp_path, sample_src):
    site = make_site(tmp_path, sample_src, {
        "oblink/frames.md": ("Frame type 0x10 and 0x11; the T6050 is not protocol.", []),
        "drivers/h.md": ("Frame type 0x10.", [])})
    got = {f.page: f.msg for f in neutral(site)}
    assert "hex constant" not in got.get("oblink/frames.html", "")
    assert "T6050" in got["oblink/frames.html"]          # the other rules still apply there
    assert "hex constant" in got["drivers/h.html"]


def test_neutrality_flags_pci_ids_and_module_names(tmp_path, sample_src):
    site = make_site(tmp_path, sample_src, {
        "drivers/p.md": ("Bound by `VEN_106B&DEV_1902`, child `OBBT\\N1HCI`, the N1 module.", []),
        "m5/drivers/p.md": ("Bound by `VEN_106B&DEV_1902`, the N1 module.", [])})
    got = {f.page: f.msg for f in neutral(site)}
    msg = got["drivers/p.html"]
    assert "PCI id" in msg and "VEN_106B" in msg and "DEV_1902" in msg
    assert "module name" in msg and "N1" in msg
    assert "m5/drivers/p.html" not in got


def test_neutrality_exempt_pages(tmp_path, sample_src):
    body = ("T6050 and Mac17,8 and 0x6050.", [])
    pages = {rel: body for rel in ("m5/drivers/z.md", "m5/status.md", "hardware/index.md",
                                   "project/faq.md", "start/glossary.md", "legal/third-party.md")}
    site = make_site(tmp_path, sample_src, pages)
    edit(site, "index.html", "This is a sample page.", "T6050 and 0x6050.")
    assert not neutral(site)


def test_neutrality_is_a_warning_by_default_and_an_error_on_request(tmp_path, sample_src, capsys):
    site = make_site(tmp_path, sample_src, {"drivers/x.md": ("T6050", [])})
    facts = tmp_path / "f"
    facts.mkdir()
    (facts / "a.c").write_text("0x6050\n")
    args = ["--site", str(site), "--facts-root", str(facts)]
    assert gates.main(args) == 0
    assert "warning: drivers/x.html: [neutrality]" in capsys.readouterr().out
    assert gates.main(args + ["--neutrality", "error"]) == 1
    assert "neutrality" not in {f.code for f in gates.check_all(site, [facts], [], False)}


def test_generation_driver_page_needs_the_five_sections_in_order(tmp_path, sample_src):
    for n, (h2, code) in enumerate((((), "missing-section"),
                                    (SECTIONS[1:2] + SECTIONS[:1] + SECTIONS[2:], "section-order"),
                                    (SECTIONS, None))):
        d = tmp_path / f"case{n}"
        d.mkdir()
        src = d / "src"
        shutil.copytree(sample_src, src)
        site = make_site(d, src, {"m5/drivers/x.md": ("text", list(h2))})
        codes = run(site)
        if code:
            assert code in codes
        else:
            assert "missing-section" not in codes and "section-order" not in codes


def test_other_generation_pages_have_no_required_sections(tmp_path, sample_src):
    site = make_site(tmp_path, sample_src, {"m5/boot.md": ("text", [])})
    assert "missing-section" not in run(site)
