# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Markdown to HTML for the documentation builder (CommonMark + tables)."""
import html
import re

from markdown_it import MarkdownIt
from pygments import highlight
from pygments.formatters import HtmlFormatter
from pygments.lexers import get_lexer_by_name
from pygments.util import ClassNotFound

ILLUSTRATIVE_PREFIX = "ex:"
_SCHEME = re.compile(r"^[a-zA-Z][a-zA-Z0-9+.-]*:|^//")


def slugify(text):
    s = re.sub(r"[^a-z0-9]+", "-", text.lower()).strip("-")
    return s or "section"


def _make_md():
    md = MarkdownIt("commonmark", {"html": False}).enable("table")

    def fence(self, tokens, idx, options, env):
        tok = tokens[idx]
        words = tok.info.split()
        lang = words[0] if words else ""
        cls = "hl illustrative" if "illustrative" in words[1:] else "hl"
        code = None
        if lang and lang != "illustrative":
            try:
                lexer = get_lexer_by_name(lang)
                code = highlight(tok.content, lexer,
                                 HtmlFormatter(nowrap=True))
            except ClassNotFound:
                code = None
        if code is None:
            code = html.escape(tok.content, quote=False)
        return f'<pre class="{cls}"><code>{code}</code></pre>\n'

    md.add_render_rule("fence", fence)
    return md


_MD = _make_md()


def _rewrite_href(href):
    if not href or _SCHEME.match(href) or href.startswith("#"):
        return href
    path, sep, frag = href.partition("#")
    if path.endswith(".md"):
        path = path[:-3] + ".html"
    return path + sep + frag


def _prepare(body):
    tokens = _MD.parse(body)
    heads, seen = [], {}
    for i, t in enumerate(tokens):
        if t.type == "heading_open":
            text = tokens[i + 1].content
            base = slugify(text)
            n = seen.get(base, 0) + 1
            seen[base] = n
            hid = base if n == 1 else f"{base}-{n}"
            t.attrSet("id", hid)
            heads.append((int(t.tag[1]), text, hid))
        if t.type == "inline" and t.children:
            for c in t.children:
                if c.type == "link_open":
                    c.attrSet("href", _rewrite_href(c.attrGet("href") or ""))
                elif c.type == "code_inline" and \
                        c.content.startswith(ILLUSTRATIVE_PREFIX):
                    c.content = c.content[len(ILLUSTRATIVE_PREFIX):]
                    c.attrSet("class", "illustrative")
    return tokens, heads


def render_markdown(body):
    """Return (html, [(level, text, id), ...])."""
    tokens, heads = _prepare(body)
    out = _MD.renderer.render(tokens, _MD.options, {})
    out = re.sub(
        r'<h([2-4]) id="([^"]+)">(.*?)</h\1>',
        lambda m: (f'<h{m.group(1)} id="{m.group(2)}">{m.group(3)}'
                   f'<a class="anchor" href="#{m.group(2)}" '
                   f'aria-label="Link to this section">#</a></h{m.group(1)}>'),
        out)
    return out, heads


def plain_text(body):
    """Plain text of a Markdown body, for the search index."""
    tokens, _ = _prepare(body)
    parts = []
    for t in tokens:
        if t.type == "inline":
            parts.append("".join(c.content for c in t.children
                                 if c.type in ("text", "code_inline")))
        elif t.type == "fence":
            parts.append(t.content)
    return re.sub(r"\s+", " ", " ".join(parts)).strip()


def pygments_css():
    """Token colours live in style.css (theme tokens); nothing to add."""
    return ""


_HEX = re.compile(r"0[xX][0-9a-fA-F]{2,}")


def needs_facts_source(body):
    """True if the page has a table or a non-illustrative hex constant."""
    tokens, _ = _prepare(body)
    for t in tokens:
        if t.type == "table_open":
            return True
        if t.type == "fence" and "illustrative" not in t.info.split()[1:] \
                and _HEX.search(t.content):
            return True
        if t.type == "inline":
            for c in t.children:
                if c.type == "text" and _HEX.search(c.content):
                    return True
                if c.type == "code_inline" and \
                        "illustrative" not in (c.attrGet("class") or "") \
                        and _HEX.search(c.content):
                    return True
    return False
