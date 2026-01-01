#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# check_no_gadget_selftest: the check fails on an object that defines a gadget symbol and passes on one that does not.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

printf 'int dwc3_init(void) { return 0; }\n' >"$tmp/bad.c"
printf 'int dwc3_pollster(void) { return 0; }\nextern int kis_poll(void);\nint use(void) { return kis_poll(); }\n' >"$tmp/ok.c"
clang -c -o "$tmp/bad.o" "$tmp/bad.c"
clang -c -o "$tmp/ok.o" "$tmp/ok.c"

if NO_GADGET_ELF="$tmp/bad.o" bash "$here/check_no_gadget.sh" >"$tmp/bad.out" 2>&1; then
    echo "check_no_gadget_selftest: a defined dwc3_init passed" >&2
    exit 1
fi
grep -q 'dwc3_init is defined' "$tmp/bad.out" || { echo "check_no_gadget_selftest: the failure does not name dwc3_init" >&2; exit 1; }
# a similar name and a reference (undefined) are not a definition
NO_GADGET_ELF="$tmp/ok.o" bash "$here/check_no_gadget.sh" >"$tmp/ok.out"
grep -q '^check_no_gadget: PASS (9 symbols absent)$' "$tmp/ok.out" || { echo "check_no_gadget_selftest: no PASS line" >&2; cat "$tmp/ok.out" >&2; exit 1; }
echo "check_no_gadget_selftest: PASS"
