#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# docs/debug-channel.md must list every monitor command the firmware has and point at the OBLink documents.
# Each command is one table row, `name` in the first column, so a name that is a prefix of another
# ("log" and "log clear") cannot be satisfied by the longer one. Usage: check_docs.sh [doc]
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
doc=${1:-$root/docs/debug-channel.md}
mon=$root/openboot/src/dbg/dbg_mon.c
fail=0

if [ ! -f "$doc" ]; then
    echo "check_docs: $doc does not exist" >&2
    exit 1
fi

# command rows only: a table row starts its line (`    {"name", "help"},`); a compound literal inside a function ({"port-interrupt", ...}[i]) is not a command
names=$(grep -oE '^ *\{ *"[a-z0-9 -]*", *"' "$mon" | sed -E 's/^ *\{ *"//; s/", *"$//')
if [ -z "$names" ]; then
    echo "check_docs: no command names found in $(basename "$mon")" >&2
    exit 1
fi
while IFS= read -r name; do
    if ! grep -qF "| \`$name\` |" "$doc"; then
        echo "check_docs: monitor command '$name' has no table row" >&2
        fail=1
    fi
done <<<"$names"

for s in 'OBLink' 'tools/oblink/PROTOCOL.md' 'hw-runs-standard.md' 'oblinkd'; do
    if ! grep -qF -- "$s" "$doc"; then
        echo "check_docs: the doc lacks '$s'" >&2
        fail=1
    fi
done

if [ "$fail" -ne 0 ]; then
    exit 1
fi
echo "check_docs: ok"
