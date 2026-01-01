# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""llms.txt and llms-full.txt writers."""
from pathlib import Path

CREDIT = "Created by Sasha Kot"


def write_llms(pages, nav, out: Path):
    """pages: list of build.Page in nav order; nav: build.Nav."""
    lines = [f"# {nav.site}", "", f"> {CREDIT}. {nav.tagline}", ""]
    by_path = {p.path: p for p in pages}
    for title, paths in nav.sections:
        lines += [f"## {title}", ""]
        for rel in paths:
            p = by_path[rel]
            lines.append(f"- [{p.title}]({p.html_path}): {p.summary}")
        lines.append("")
    (out / "llms.txt").write_text("\n".join(lines), encoding="utf-8")
    full = []
    for p in pages:
        body = p.body.replace("`ex:", "`").rstrip("\n")
        full.append(f"# {p.title}\nPath: {p.html_path}\n\n{body}\n")
    (out / "llms-full.txt").write_text("\n".join(full), encoding="utf-8")
