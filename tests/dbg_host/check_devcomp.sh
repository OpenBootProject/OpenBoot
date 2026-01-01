#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The component table (openboot/src/devcomp.c) is tied to the drivers it describes, so it is not a second binding list:
#  1. every version string of a row appears as a string literal in the row's binding source file;
#  2. every compatible-looking string literal in a listed source file that starts with a table family appears in the
#     table, unless it is on the exemption list below (each with a reason).
# Usage: check_devcomp.sh [devcomp.c [srcdir]]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
tbl=${1:-$here/../../openboot/src/devcomp.c}
src=${2:-$here/../../openboot/src}
exec python3 -I - "$tbl" "$src" <<'PY'
import re, sys
tbl, src = sys.argv[1], sys.argv[2]
text = open(tbl).read()
arrays = {}
for m in re.finditer(r'static const char \*const (\w+)\[\] = \{(.*?)\};', text, re.S):
    arrays[m.group(1)] = re.findall(r'"([^"]*)"', m.group(2))
rows = []
for m in re.finditer(r'^\s*ROW\("([^"]+)",\s*"([^"]+)",\s*"([^"]+)",\s*(\w+),\s*"([^"]+)",\s*(true|false),\s*(true|false)\)', text, re.M):
    name, path, fam, var, source, need, reg = m.groups()
    if var not in arrays:
        sys.exit("check_devcomp: row %s: unknown version array %s" % (name, var))
    rows.append((name, fam, arrays[var], source))
if not rows:
    sys.exit("check_devcomp: no ROW lines found in " + tbl)
# literals the sources hold with a table family but that are not accepted-version tests:
EXEMPT = {
    # (source file, literal): reason
}
fail = 0
table_versions = {v for _, _, vs, _ in rows for v in vs}
lit = re.compile(r'"([a-z0-9][a-z0-9-]*,[a-z0-9][a-z0-9,]*)"')
for name, fam, versions, source in rows:
    body = open(src + "/" + source).read()
    lits = set(lit.findall(body))
    for v in versions:
        if v not in lits:
            print("check_devcomp: row %s: version %s is not a literal in %s" % (name, v, source)); fail = 1
sources = sorted({r[3] for r in rows})
fams = sorted({r[1] for r in rows})
for source in sources:
    body = open(src + "/" + source).read()
    for l in sorted(set(lit.findall(body))):
        if any(l.startswith(f) for f in fams) and l not in table_versions and (source, l) not in EXEMPT:
            print("check_devcomp: %s: literal %s starts with a table family but is not in the table" % (source, l)); fail = 1
if fail:
    sys.exit(1)
print("check_devcomp: PASS (%d rows, %d source files)" % (len(rows), len(sources)))
PY
