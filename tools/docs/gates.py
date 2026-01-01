# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Public, generic gates for a built documentation site.

Usage: python3 -I tools/docs/gates.py --site site --facts-root DIR
           [--deny-list FILE] [--release] [--neutrality warn|error]
Standard library only; does not import the builder.
"""
import argparse
import json
import re
import sys
from dataclasses import dataclass
from html.parser import HTMLParser
from pathlib import Path

# REUSE-IgnoreStart
FOOTER = ("SPDX-License-Identifier: CC-BY-4.0",
          "Copyright 2026 Sasha Kot and OpenBoot contributors")
# REUSE-IgnoreEnd
CREDIT = "Created by Sasha Kot"
STATUSES = ("draft", "reviewed")
HEX = re.compile(r"\b0[xX]([0-9a-fA-F]{2,})")
CORPUS_HEX = re.compile(r"0[xX]([0-9a-fA-F][0-9a-fA-F_']*)")
PRIVATE_PATH = re.compile(r"(?<![A-Za-z0-9_.\-])/(?:home|data|Users)/")
RFC1918 = re.compile(
    r"(?<![\d.])(?:10\.\d{1,3}\.\d{1,3}\.\d{1,3}"
    r"|192\.168\.\d{1,3}\.\d{1,3}"
    r"|172\.(?:1[6-9]|2\d|3[01])\.\d{1,3}\.\d{1,3})(?!\d)")
SCHEME = re.compile(r"^(?:[a-zA-Z][a-zA-Z0-9+.\-]*:|//)")
NETWORK_JS = re.compile(r"fetch\s*\(|XMLHttpRequest|WebSocket|sendBeacon|"
                        r"https?://|import\s*\(")
CORPUS_SUFFIXES = {".c", ".h", ".S", ".s", ".cc", ".cpp", ".rs", ".py",
                   ".toml", ".md", ".txt", ".json", ".sh", ".inf", ".asm",
                   ".mk", ".lds", ".ld", ".yml", ".yaml"}
CORPUS_SKIP_DIRS = {".git", "node_modules", "__pycache__"}
DOCS_FACT_FILES = {"hardware-results.md"}
TEXT_SUFFIXES = {".html", ".txt", ".js", ".css"}

# Generation driver pages (m<N>/drivers/*.html) carry these second-level sections, in this order.
GEN_DRIVER_PAGE = re.compile(r"^m\d+/drivers/[^/]+\.html$")
REQUIRED_SECTIONS = ("Hardware on this generation", "How the code reaches it",
                     "Firmware and tunables", "Status", "Not verified or unknown")

# Neutrality: outside a generation tree and outside these pages, no SoC, board, model id or hex constant.
NEUTRAL_EXEMPT_PAGES = {"index.html", "project/faq.html", "start/glossary.html", "legal/third-party.html"}
NEUTRAL_EXEMPT_PREFIXES = ("hardware/",)
# Protocol tables are not SoC-specific: their hex constants are not reported (the other rules still apply).
NEUTRAL_HEX_EXEMPT_PREFIXES = ("oblink/",)
GENERATION_DIR = re.compile(r"^m\d+/")
NEUTRAL_PATTERNS = (
    ("SoC", re.compile(r"\bT\d{4}[a-z]?\b", re.I)),
    ("board", re.compile(r"\bJ\d{3}[a-z]?\b", re.I)),
    ("model id", re.compile(r"\bMac\d{1,2},\d{1,2}\b")),
    ("marketing SoC name", re.compile(r"\bM\d\s+(?:Pro|Max|Ultra)\b")),
    ("hex constant", HEX),
    ("PCI id", re.compile(r"\b(?:VEN|DEV|SUBSYS)_[0-9A-Fa-f]{4,8}\b")),
    ("module name", re.compile(r"\bN\d\w*\b")),
)


@dataclass(frozen=True)
class Finding:
    page: str
    code: str
    msg: str

    def __str__(self):
        return f"{self.page}: [{self.code}] {self.msg}"


class PageParser(HTMLParser):
    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.lang = None
        self.meta = {}
        self.ids = set()
        self.links = []      # (tag, attr, value)
        self.headings = []
        self.h2 = []         # text of every second-level heading
        self._h2buf = None
        self.bad_imgs = 0
        self.banner = False
        self.has_table = False
        self.text = []       # visible text outside illustrative / script / style
        self.all_text = []
        self.article = []    # visible text of <article> outside illustrative blocks (no navigation, no footer)
        self._in_article = False
        self._ill = []       # stack of illustrative tag names
        self._skip = 0
        self._head = None

    def handle_starttag(self, tag, attrs):
        a = dict(attrs)
        if tag == "html":
            self.lang = a.get("lang")
        if tag == "meta" and "name" in a:
            self.meta[a["name"]] = a.get("content", "")
        if "id" in a:
            self.ids.add(a["id"])
        if tag == "a" and "name" in a:
            self.ids.add(a["name"])
        if tag == "a" and "href" in a:
            self.links.append((tag, "href", a["href"]))
        elif tag in ("link", ) and "href" in a:
            self.links.append((tag, "href", a["href"]))
        for attr in ("src", "data", "poster"):
            if attr in a:
                self.links.append((tag, attr, a[attr]))
        if tag == "img" and "alt" not in a:
            self.bad_imgs += 1
        if re.fullmatch(r"h[1-6]", tag):
            self.headings.append(int(tag[1]))
        if tag == "h2":
            self._h2buf = []
        if tag == "article":
            self._in_article = True
        if tag == "table":
            self.has_table = True
        classes = (a.get("class") or "").split()
        if "draft-banner" in classes:
            self.banner = True
        if "illustrative" in classes:
            self._ill.append(tag)
        if tag in ("script", "style"):
            self._skip += 1

    def handle_endtag(self, tag):
        if tag == "article":
            self._in_article = False
        if tag == "h2" and self._h2buf is not None:
            self.h2.append("".join(self._h2buf).rstrip("#").strip())  # the anchor link adds "#"
            self._h2buf = None
        if self._ill and self._ill[-1] == tag:
            self._ill.pop()
        if tag in ("script", "style") and self._skip:
            self._skip -= 1

    def handle_data(self, data):
        if self._skip:
            return
        self.all_text.append(data)
        if self._h2buf is not None:
            self._h2buf.append(data)
        if not self._ill:
            self.text.append(data)
            if self._in_article:
                self.article.append(data)


def parse_page(path: Path) -> PageParser:
    p = PageParser()
    p.feed(path.read_text(encoding="utf-8"))
    p.close()
    return p


def facts_corpus(root, site=None):
    """Set of integer values of all 0x constants in the facts root."""
    found = set()
    if root is None:
        return found
    roots = root if isinstance(root, (list, tuple)) else [root]
    site = Path(site).resolve() if site else None
    for r in roots:
        for f in Path(r).rglob("*"):
            if not f.is_file() or f.suffix not in CORPUS_SUFFIXES:
                continue
            parts = f.relative_to(r).parts
            if any(d in CORPUS_SKIP_DIRS or d.startswith(".venv")
                   for d in parts[:-1]):
                continue
            if site and (f.resolve() == site or site in f.resolve().parents):
                continue
            if "docs-src" in parts[:-1] and f.name not in DOCS_FACT_FILES:
                continue
            try:
                text = f.read_text(encoding="utf-8", errors="ignore")
            except OSError:
                continue
            for m in CORPUS_HEX.finditer(text):
                digits = m.group(1).replace("_", "").replace("'", "")
                found.add(int(digits, 16))
    return found


def _links(site, rel, parser, cache, out):
    here = (site / rel).parent
    for tag, attr, val in parser.links:
        if SCHEME.match(val):
            if tag != "a":
                out.append(Finding(rel, "network", f"<{tag} {attr}={val}>"))
            continue
        path, _, frag = val.partition("#")
        path = path.partition("?")[0]
        if not path:
            target, tparser = site / rel, parser
        else:
            target = (here / path).resolve()
            if site not in target.parents or not target.is_file():
                out.append(Finding(rel, "broken-link", val))
                continue
            tparser = None
        if frag:
            if tparser is None and target.suffix == ".html":
                if target not in cache:
                    cache[target] = parse_page(target)
                tparser = cache[target]
            if tparser is not None and frag not in tparser.ids:
                out.append(Finding(rel, "broken-anchor", val))


def _page_checks(site, rel, release_mode, corpus, cache, out):
    p = parse_page(site / rel)
    if p.lang != "en":
        out.append(Finding(rel, "lang", f"lang={p.lang!r}"))
    status = p.meta.get("ob-status")
    if status not in STATUSES or "ob-last-verified" not in p.meta:
        out.append(Finding(rel, "front-matter", "status/last_verified meta"))
    text = "".join(p.all_text)
    for s in FOOTER:
        if s not in text:
            out.append(Finding(rel, "footer", f"missing {s!r}"))
    levels = p.headings
    if levels.count(1) != 1 or levels[:1] != [1] or any(
            b > a + 1 for a, b in zip(levels, levels[1:])):
        out.append(Finding(rel, "heading-order", str(levels)))
    if p.bad_imgs:
        out.append(Finding(rel, "image-alt", f"{p.bad_imgs} image(s) without alt"))
    if status == "draft":
        if not p.banner:
            out.append(Finding(rel, "draft-banner", "draft without banner"))
        if release_mode:
            out.append(Finding(rel, "draft-in-release", "draft page"))
    _links(site, rel, p, cache, out)
    if GEN_DRIVER_PAGE.match(rel):
        _sections(rel, p, out)
    unknown = {m.group(0) for m in HEX.finditer("".join(p.text))
               if int(m.group(1), 16) not in corpus}
    if unknown:
        out.append(Finding(rel, "unknown-hex", ", ".join(sorted(unknown))))
    if (unknown or HEX.search("".join(p.text)) or p.has_table) and \
            "ob-facts-source" not in p.meta:
        out.append(Finding(rel, "front-matter", "facts_source missing"))
    if rel == "index.html" and CREDIT not in text:
        out.append(Finding(rel, "home-credit", CREDIT))


def _sections(rel, p, out):
    missing = [t for t in REQUIRED_SECTIONS if t not in p.h2]
    if missing:
        out.append(Finding(rel, "missing-section", "; ".join(missing)))
        return
    order = [t for t in p.h2 if t in REQUIRED_SECTIONS]
    if order != list(REQUIRED_SECTIONS):
        out.append(Finding(rel, "section-order", " > ".join(order)))


def neutrality_findings(site):
    """Findings of the neutrality rule: pages outside a generation tree, `hardware/*`, the home page,
    the FAQ and the glossary must not name a SoC, a board, a model id or a hex constant."""
    site = Path(site).resolve()
    out = []
    for f in sorted(site.rglob("*.html")):
        rel = f.relative_to(site).as_posix()
        if (rel in NEUTRAL_EXEMPT_PAGES or rel.startswith(NEUTRAL_EXEMPT_PREFIXES)
                or GENERATION_DIR.match(rel)):
            continue
        text = "".join(parse_page(f).article)
        hits = []
        for kind, rx in NEUTRAL_PATTERNS:
            if kind == "hex constant" and rel.startswith(NEUTRAL_HEX_EXEMPT_PREFIXES):
                continue
            found = sorted({m.group(0) for m in rx.finditer(text)})
            if found:
                hits.append(f"{kind}: {', '.join(found[:6])}")
        if hits:
            out.append(Finding(rel, "neutrality", "; ".join(hits)))
    return out


def _page_sets(site, html_pages, out):
    sets = {"html": set(html_pages)}
    try:
        sets["llms.txt"] = set(re.findall(
            r"^- \[[^\]]*\]\(([^)]+)\)", (site / "llms.txt").read_text(
                encoding="utf-8"), re.M))
        if CREDIT not in (site / "llms.txt").read_text(encoding="utf-8"):
            out.append(Finding("llms.txt", "home-credit", CREDIT))
        sets["llms-full.txt"] = set(re.findall(
            r"^# .+\nPath: (\S+)$", (site / "llms-full.txt").read_text(
                encoding="utf-8"), re.M))
        idx = (site / "search-index.js").read_text(encoding="utf-8")
        prefix = "window.OB_SEARCH="
        if not idx.startswith(prefix):
            out.append(Finding("search-index.js", "search-index",
                               "must start with window.OB_SEARCH="))
            sets["search-index.js"] = set()
        else:
            sets["search-index.js"] = {
                d["p"] for d in json.loads(idx[len(prefix):].rstrip().rstrip(";"))}
    except (OSError, ValueError, KeyError) as e:
        out.append(Finding("site", "missing-file", str(e)))
        return
    for name, s in sets.items():
        if s != sets["html"]:
            out.append(Finding(name, "page-set",
                               f"differs from html: {sorted(s ^ sets['html'])}"))


def check_all(site, facts_root, deny, release_mode):
    site = Path(site).resolve()
    out = []
    corpus = facts_corpus(facts_root, site)
    html_pages = sorted(f.relative_to(site).as_posix()
                        for f in site.rglob("*.html"))
    cache = {}
    for rel in html_pages:
        _page_checks(site, rel, release_mode, corpus, cache, out)
    _page_sets(site, html_pages, out)
    for f in sorted(site.rglob("*")):
        if not f.is_file() or f.suffix not in TEXT_SUFFIXES:
            continue
        rel = f.relative_to(site).as_posix()
        text = f.read_text(encoding="utf-8", errors="replace")
        if PRIVATE_PATH.search(text):
            out.append(Finding(rel, "private-path", PRIVATE_PATH.search(text).group(0)))
        m = RFC1918.search(text)
        if m:
            out.append(Finding(rel, "private-ip", m.group(0)))
        for d in deny:
            if d and d in text:
                out.append(Finding(rel, "denied-path", d))
        if f.suffix == ".js" and f.name != "search-index.js":
            m = NETWORK_JS.search(text)
            if m:
                out.append(Finding(rel, "network", m.group(0)))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--site", required=True, type=Path)
    ap.add_argument("--facts-root", action="append", type=Path, default=[])
    ap.add_argument("--deny-list", type=Path)
    ap.add_argument("--release", action="store_true")
    ap.add_argument("--neutrality", choices=("warn", "error"), default="warn",
                    help="report neutrality findings as warnings (exit 0) or as errors")
    a = ap.parse_args(argv)
    deny = []
    if a.deny_list:
        deny = [ln.strip() for ln in a.deny_list.read_text().splitlines()
                if ln.strip() and not ln.startswith("#")]
    findings = check_all(a.site, a.facts_root or None, deny, a.release)
    neutral = neutrality_findings(a.site)
    for f in findings:
        print(f)
    for f in neutral:
        print(f if a.neutrality == "error" else f"warning: {f}")
    if a.neutrality == "error":
        findings = findings + neutral
        print(f"{len(findings)} finding(s)")
    else:
        print(f"{len(findings)} finding(s), {len(neutral)} neutrality warning(s)")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
