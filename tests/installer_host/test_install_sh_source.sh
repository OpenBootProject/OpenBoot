#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# install.sh from a source tree (placeholder not substituted) stops with a clear message; a substituted copy without the bundled
# Python stops too; install.sh never reaches the system Python. Fake uname/sw_vers/sysctl, nothing real is run.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail=0
ok() { echo "ok $1"; }
bad() { echo "FAIL $1${2:+ ($2)}"; fail=1; }
mkdir "$T/bin" "$T/src" "$T/rel"
printf '#!/bin/sh\necho Darwin\n' > "$T/bin/uname"
printf '#!/bin/sh\necho 27.3\n' > "$T/bin/sw_vers"
printf '#!/bin/sh\necho 0\n' > "$T/bin/sysctl"
printf '#!/bin/sh\necho "SYSTEM PYTHON WAS RUN" >&2\nexit 0\n' > "$T/bin/python3"
chmod +x "$T/bin/"*
cp "$ROOT/tools/obinstall/install.sh" "$T/src/install.sh"
sed "s/@OB_MIN_MACOS@/26.0/g" "$ROOT/tools/obinstall/install.sh" > "$T/rel/install.sh"

out=$(PATH="$T/bin:$PATH" sh "$T/src/install.sh" --version-check 2>&1); rc=$?
[ $rc -ne 0 ] && ok source-tree-refused || bad source-tree-refused "rc=$rc"
echo "$out" | grep -q "source-tree copy" && ok source-tree-message || bad source-tree-message "$out"
echo "$out" | grep -q "too old" && bad no-misleading-too-old "$out" || ok no-misleading-too-old
echo "$out" | grep -q "SYSTEM PYTHON" && bad no-system-python || ok no-system-python

out=$(PATH="$T/bin:$PATH" sh "$T/rel/install.sh" --version-check 2>&1); rc=$?
[ $rc -ne 0 ] && ok no-bundled-python-refused || bad no-bundled-python-refused "rc=$rc"
echo "$out" | grep -q "bundled Python is missing" && ok no-bundled-python-message || bad no-bundled-python-message "$out"
echo "$out" | grep -q "SYSTEM PYTHON" && bad no-system-fallback || ok no-system-fallback

# the only interpreter install.sh ever execs is the bundled one
stray=$(grep -n 'python' "$ROOT/tools/obinstall/install.sh" | grep -vE '^[0-9]+:[[:space:]]*#' | grep -vE 'python/(bin|lib|Python)')
[ -z "$stray" ] && ok only-bundled-python || bad only-bundled-python "$stray"
[ $fail = 0 ] && echo "test_install_sh_source: PASS" || { echo "test_install_sh_source: FAIL"; exit 1; }
