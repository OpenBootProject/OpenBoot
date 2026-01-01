# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""OpenBoot documentation builder: docs-src/ -> site/.

Usage: python3 -I tools/docs/build.py --src docs-src --out site [--release vX.Y.Z]
"""
import argparse
import html
import json
import re
import shutil
import sys
import tomllib
from dataclasses import dataclass, field
from pathlib import Path
from string import Template

sys.path.insert(0, str(Path(__file__).resolve().parent))
import llms  # noqa: E402
import render  # noqa: E402

TEMPLATES = Path(__file__).resolve().parent / "templates"
KEYS_REQUIRED = ("title", "summary", "status", "last_verified")
KEYS_ALLOWED = set(KEYS_REQUIRED) | {"facts_source"}
STATUSES = ("draft", "reviewed")
FACTS_SOURCES = ("own-hw", "own-code", "spec")
LAST_VERIFIED = re.compile(r"^(v\d+\.\d+\.\d+\S*|ci: \S.*|not verified|n/a)$")
# REUSE-IgnoreStart
FOOTER_LICENCE = "SPDX-License-Identifier: CC-BY-4.0"
# REUSE-IgnoreEnd
FOOTER_COPYRIGHT = "Copyright 2026 Sasha Kot and OpenBoot contributors"


class BuildError(Exception):
    pass


@dataclass
class Page:
    path: str            # source path relative to src, posix
    title: str
    summary: str
    body: str
    meta: dict = field(default_factory=dict)

    @property
    def html_path(self):
        return self.path[:-3] + ".html"


@dataclass
class Nav:
    site: str
    tagline: str
    sections: list      # [(title, [relative .md paths])]


def load_nav(src: Path) -> Nav:
    try:
        data = tomllib.loads((src / "nav.toml").read_text(encoding="utf-8"))
    except (OSError, tomllib.TOMLDecodeError) as e:
        raise BuildError(f"nav.toml: {e}")
    for k in ("site", "tagline", "section"):
        if k not in data:
            raise BuildError(f"nav.toml: missing '{k}'")
    secs = []
    for s in data["section"]:
        if "title" not in s or "pages" not in s:
            raise BuildError("nav.toml: section needs title and pages")
        secs.append((s["title"], list(s["pages"])))
    return Nav(data["site"], data["tagline"], secs)


def parse_page(path: str, text: str) -> Page:
    m = re.match(r"\+\+\+\n(.*?)\n\+\+\+\n(.*)\Z", text, re.S)
    if not m:
        raise BuildError(f"{path}: missing +++ front matter")
    try:
        meta = tomllib.loads(m.group(1))
    except tomllib.TOMLDecodeError as e:
        raise BuildError(f"{path}: front matter: {e}")
    for k in KEYS_REQUIRED:
        if not isinstance(meta.get(k), str) or not meta[k].strip():
            raise BuildError(f"{path}: front matter needs '{k}'")
    extra = set(meta) - KEYS_ALLOWED
    if extra:
        raise BuildError(f"{path}: unknown front matter keys {sorted(extra)}")
    if meta["status"] not in STATUSES:
        raise BuildError(f"{path}: status must be one of {STATUSES}")
    if not LAST_VERIFIED.match(meta["last_verified"]):
        raise BuildError(f"{path}: bad last_verified {meta['last_verified']!r}")
    fs = meta.get("facts_source")
    if fs is not None and fs not in FACTS_SOURCES:
        raise BuildError(f"{path}: facts_source must be one of {FACTS_SOURCES}")
    body = m.group(2)
    if fs is None and render.needs_facts_source(body):
        raise BuildError(f"{path}: facts_source required (hex constant or table)")
    return Page(path, meta["title"], meta["summary"], body, meta)


def load_pages(src: Path, nav: Nav = None) -> list:
    nav = nav or load_nav(src)
    listed = [p for _, ps in nav.sections for p in ps]
    if len(set(listed)) != len(listed):
        raise BuildError("nav.toml lists a page twice")
    for rel in listed:
        if not rel.endswith(".md") or not (src / rel).is_file():
            raise BuildError(f"nav.toml: missing page {rel}")
    for f in sorted(src.rglob("*.md")):
        rel = f.relative_to(src).as_posix()
        if any(part.startswith("_") for part in rel.split("/")):
            continue
        if rel not in listed:
            raise BuildError(f"orphan page not in nav.toml: {rel}")
    return [parse_page(rel, (src / rel).read_text(encoding="utf-8"))
            for rel in listed]


HOME_CARDS = (
    ("hardware/index.md", "Supported hardware",
     "Which generations and devices OpenBoot knows, and what works on each."),
    ("architecture/overview.md", "How it works",
     "Architecture, boot flow, device model and the debug link."),
    ("drivers/index.md", "Drivers",
     "Windows drivers and the devices each is verified on."),
    ("users/index.md", "For Users",
     "Prerequisites and install status."),
    ("start/build.md", "For Developers",
     "Build, tests, hardware runs and adding a device."),
    ("project/about.md", "Project",
     "About, glossary, FAQ and legal."),
)


def _logo(cls):
    svg = (TEMPLATES / "logo.svg").read_text(encoding="utf-8").strip()
    return Template(svg).substitute(cls=cls)


def _nav_html(nav, pages, current, root):
    by_path = {p.path: p for p in pages}
    out = []
    for title, paths in nav.sections:
        opened = " open" if current in paths else ""
        out.append(f"<details{opened}><summary>{html.escape(title)}</summary><ul>")
        for rel in paths:
            p = by_path[rel]
            cur = ' aria-current="page"' if rel == current else ""
            out.append(f'<li><a href="{root}{p.html_path}"{cur}>'
                       f"{html.escape(p.title)}</a></li>")
        out.append("</ul></details>")
    return "\n".join(out)


def _toc_html(heads):
    items = [(lv, t, i) for lv, t, i in heads if lv in (2, 3)]
    if sum(1 for lv, _, _ in items if lv == 2) < 3:
        return ""
    lis = "".join(f'<li class="l{lv}"><a href="#{i}">{html.escape(t)}</a></li>'
                  for lv, t, i in items)
    return ('<nav class="toc" aria-label="On this page">'
            f'<p class="toc-title">On this page</p><ul>{lis}</ul></nav>\n')


def _pager_html(p, pages, root):
    i = [q.path for q in pages].index(p.path)
    parts = []
    if i > 0:
        q = pages[i - 1]
        parts.append(f'<a class="prev" rel="prev" href="{root}{q.html_path}">'
                     f'<span class="dir">Previous</span>'
                     f'<span class="ttl">{html.escape(q.title)}</span></a>')
    if i + 1 < len(pages):
        q = pages[i + 1]
        parts.append(f'<a class="next" rel="next" href="{root}{q.html_path}">'
                     f'<span class="dir">Next</span>'
                     f'<span class="ttl">{html.escape(q.title)}</span></a>')
    return ('<nav class="pager" aria-label="Previous and next page">'
            + "".join(parts) + "</nav>\n") if parts else ""


def _lead_html(p, nav, pages, root):
    title = html.escape(p.title)
    badge = ('<span class="badge">Draft</span>'
             if p.meta["status"] == "draft" else "")
    if p.path != "index.md":
        return f"<h1>{title}{badge}</h1>"
    have = {q.path for q in pages}
    cards = "".join(
        f'<li><a class="card" href="{root}{rel[:-3]}.html">'
        f'<span class="card-t">{html.escape(t)}</span>'
        f'<span class="card-d">{html.escape(d)}</span></a></li>'
        for rel, t, d in HOME_CARDS if rel in have)
    return (f'<div class="hero">{_logo("logo-l")}<div>'
            f"<h1>{title}{badge}</h1>"
            f'<p class="tagline">{html.escape(nav.tagline)}</p></div></div>\n'
            f'<ul class="cards">{cards}</ul>')


def render_page(p: Page, nav: Nav, pages: list, release: str) -> str:
    root = "../" * p.html_path.count("/")
    body, heads = render.render_markdown(p.body)
    meta = [f'<meta name="ob-status" content="{p.meta["status"]}">',
            f'<meta name="ob-last-verified" '
            f'content="{html.escape(p.meta["last_verified"])}">',
            f'<meta name="ob-release" content="{html.escape(release)}">']
    if "facts_source" in p.meta:
        meta.append(f'<meta name="ob-facts-source" '
                    f'content="{p.meta["facts_source"]}">')
    banner = ""
    if p.meta["status"] == "draft":
        banner = ('<div class="draft-banner" role="note">Draft: this page is '
                  "not reviewed yet.</div>\n")
    tpl = Template((TEMPLATES / "page.html").read_text(encoding="utf-8"))
    home = p.path == "index.md"
    return tpl.substitute(
        title=html.escape(p.title), site=html.escape(nav.site),
        summary=html.escape(p.summary, quote=True), meta="\n".join(meta),
        root=root, banner=banner, body=body,
        nav=_nav_html(nav, pages, p.path, root),
        logo_small=_logo("logo-s"),
        article_cls=' class="is-home"' if home else "",
        lead=_lead_html(p, nav, pages, root),
        toc="" if home else _toc_html(heads),
        pager=_pager_html(p, pages, root),
        license=FOOTER_LICENCE, copyright=FOOTER_COPYRIGHT,
        release=html.escape(release),
        verified=html.escape(p.meta["last_verified"]))


def build(src: Path, out: Path, release: str = "dev") -> None:
    src, out = Path(src), Path(out)
    nav = load_nav(src)
    pages = load_pages(src, nav)
    if release != "dev":
        drafts = [p.path for p in pages if p.meta["status"] == "draft"]
        if drafts:
            raise BuildError(f"release build refuses draft pages: {drafts}")
    if out.exists():
        if any(out.iterdir()) and not (out / "search-index.js").exists():
            raise BuildError(f"{out} exists and is not a site output")
        shutil.rmtree(out)
    out.mkdir(parents=True)
    for p in pages:
        dst = out / p.html_path
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_text(render_page(p, nav, pages, release), encoding="utf-8")
    css = (TEMPLATES / "style.css").read_text(encoding="utf-8")
    (out / "style.css").write_text(css + "\n" + render.pygments_css(),
                                   encoding="utf-8")
    shutil.copyfile(TEMPLATES / "search.js", out / "search.js")
    index = [{"p": p.html_path, "t": p.title, "s": p.summary,
              "b": render.plain_text(p.body)} for p in pages]
    (out / "search-index.js").write_text(
        "window.OB_SEARCH=" + json.dumps(index, sort_keys=True,
                                         separators=(",", ":")) + ";\n",
        encoding="utf-8")
    llms.write_llms(pages, nav, out)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--src", default="docs-src", type=Path)
    ap.add_argument("--out", default="site", type=Path)
    ap.add_argument("--release", default="dev")
    a = ap.parse_args(argv)
    try:
        build(a.src, a.out, a.release)
    except BuildError as e:
        print(f"build: {e}", file=sys.stderr)
        return 1
    print(f"built {a.out} (release {a.release})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
