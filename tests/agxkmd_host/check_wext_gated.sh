#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# W3 B4: the external displays (wddm/agx_wext.c) are behind the registry switch DisplayExt. With DisplayExt 0 AGX_WDISP.ext is NULL and every path of agxkmd is the one of before.
# Checks, on the sources:
#  1. only wddm/agx_wext.c/.h, wddm/agx_wdisp.c and wddm/agx_wddm.c name an agx_wext_ function;
#  2. in agx_wdisp.c every line that names agx_wext_ has `->ext` on the same line or one of the two lines before it (the call sits behind the pointer check); agx_wext_start is called
#     only under `cfg2b->ext`;
#  3. agx_wddm.c names only agx_wext_extra, agx_wext_isr and agx_wext_dpc, and each of those three starts from `d->ext` (NULL = nothing happens) in agx_wext.c; every other public function
#     of agx_wext.c reads `d->ext` (or `x == NULL`) before it does anything;
#  4. the source-0 code of agx_wdisp.c is unchanged: against the base commit (CHECK_WEXT_BASE, default the commit before B4) the diff of agx_wdisp.c has no removed line and every added
#     line is a dispatch line (names agx_wext_, `->ext`, a "W3 B4" comment, the status variable of the visibility dispatch) or a brace; the diff of agx_wdisp.h only adds.
# CHECK_WEXT_DIR overrides the agxkmd directory (the self-test plants a violation in a copy); CHECK_WEXT_BASE=none skips check 4.
set -u
here=$(cd "$(dirname "$0")" && pwd)
top="$here/../.."
dir="${CHECK_WEXT_DIR:-$top/win/gpu/agxkmd}"
base="${CHECK_WEXT_BASE:-a46d77e}"
for f in "$dir/wddm/agx_wext.c" "$dir/wddm/agx_wext.h" "$dir/wddm/agx_wdisp.c" "$dir/wddm/agx_wddm.c"; do
    [ -r "$f" ] || { echo "check_wext_gated: FAIL (cannot read $f)"; exit 1; }
done
fail=0
bad() { echo "check_wext_gated: FAIL: $*"; fail=1; }

# 1
others=$(grep -rl 'agx_wext_' "$dir" --include='*.c' --include='*.h' --include='*.cmd' 2>/dev/null | grep -v -e '/wddm/agx_wext\.[ch]$' -e '/wddm/agx_wdisp\.[ch]$' -e '/wddm/agx_wddm\.c$' || true)
[ -z "$others" ] || bad "agx_wext_ named outside agx_wext / agx_wdisp.c / agx_wddm.c: $others"

# 2
python3 -I - "$dir/wddm/agx_wdisp.c" <<'PY' || fail=1
import re, sys
lines = open(sys.argv[1]).read().split('\n')
bad = 0
for i, l in enumerate(lines):
    if 'agx_wext_' not in l or l.lstrip().startswith('#include'):
        continue
    ctx = ' '.join(lines[max(0, i - 2):i + 1])
    if '->ext' not in ctx:
        print("check_wext_gated: FAIL: agx_wdisp.c:%d names agx_wext_ without a `->ext` check on this or the two lines before: %s" % (i + 1, l.strip()))
        bad = 1
    if 'agx_wext_start' in l and 'cfg2b->ext' not in ' '.join(lines[max(0, i - 1):i + 1]):
        print("check_wext_gated: FAIL: agx_wdisp.c:%d agx_wext_start is not under cfg2b->ext" % (i + 1))
        bad = 1
sys.exit(bad)
PY

# 3
python3 -I - "$dir/wddm/agx_wddm.c" "$dir/wddm/agx_wext.c" <<'PY' || fail=1
import re, sys
wddm = open(sys.argv[1]).read()
ext = open(sys.argv[2]).read()
bad = 0
names = set(re.findall(r'\bagx_wext_\w+', wddm)) - {'agx_wext_h'}
allowed = {'agx_wext_extra', 'agx_wext_isr', 'agx_wext_dpc'}
if names - allowed:
    print("check_wext_gated: FAIL: agx_wddm.c names %s (only %s may be called unguarded)" % (sorted(names - allowed), sorted(allowed)))
    bad = 1

def body(name):
    m = re.search(r'^[A-Za-z][^\n;{]*\b' + name + r'\([^)]*\)\n\{\n(.*?)^\}', ext, flags=re.S | re.M)
    return m.group(1) if m else None

for n in sorted(allowed):
    b = body(n)
    if b is None:
        print("check_wext_gated: FAIL: no definition of %s in agx_wext.c" % n)
        bad = 1
    elif 'd->ext' not in b.split('\n\n')[0] + '\n' + b[:400]:
        print("check_wext_gated: FAIL: %s does not start from d->ext" % n)
        bad = 1
for m in re.finditer(r'^(?:[A-Za-z][^\n;{(]*?\s)\**(agx_wext_\w+)\([^)]*\)\n\{\n', ext, flags=re.M):
    n = m.group(1)
    if n in ('agx_wext_start', 'agx_wext_stop') or n in allowed:
        continue
    b = body(n) or ''
    first = b[:700]
    if 'd->ext' not in first and 'x == NULL' not in first:
        print("check_wext_gated: FAIL: %s does not look at d->ext before it works" % n)
        bad = 1
b = body('agx_wext_stop') or ''
if 'x == NULL' not in b[:200]:
    print("check_wext_gated: FAIL: agx_wext_stop does not return at once for a NULL ext")
    bad = 1
sys.exit(bad)
PY

# 4
if [ "$base" != none ]; then
    if git -C "$top" rev-parse --verify -q "$base^{commit}" >/dev/null 2>&1; then
        rel=win/gpu/agxkmd/wddm
        [ -n "${CHECK_WEXT_DIR:-}" ] && { echo "check_wext_gated: note: check 4 reads the git tree, not CHECK_WEXT_DIR"; }
        python3 -I - "$top" "$base" "$rel" <<'PY' || fail=1
import re, subprocess, sys
top, base, rel = sys.argv[1:4]
def diff(path):
    return subprocess.run(['git', '-C', top, 'diff', '-U0', base, '--', path], capture_output=True, text=True).stdout.split('\n')
ok = 1
c = diff(rel + '/agx_wdisp.c')
removed = [l for l in c if l.startswith('-') and not l.startswith('---')]
if removed:
    print("check_wext_gated: FAIL: agx_wdisp.c has %d removed line(s) against %s, e.g. %s" % (len(removed), base, removed[0]))
    ok = 0
allow = re.compile(r'agx_wext[_.]|->ext|W3 B4|xst|D3DDDI_ID_ALL|^\+\s*[{}]?\s*$')
for l in c:
    if l.startswith('+') and not l.startswith('+++') and not allow.search(l):
        print("check_wext_gated: FAIL: agx_wdisp.c added line is not a dispatch line: %s" % l[1:].strip())
        ok = 0
h = diff(rel + '/agx_wdisp.h')
if [l for l in h if l.startswith('-') and not l.startswith('---')]:
    print("check_wext_gated: FAIL: agx_wdisp.h has removed lines against %s" % base)
    ok = 0
sys.exit(0 if ok else 1)
PY
    else
        echo "check_wext_gated: note: base $base not in this git history: check 4 skipped"
    fi
fi

if [ "$fail" -ne 0 ]; then
    exit 1
fi
echo "check_wext_gated: ok (agx_wext_ reached only through ->ext checks; agx_wdisp.c source-0 code unchanged apart from dispatch lines)"
