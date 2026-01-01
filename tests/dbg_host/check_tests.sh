#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The runner must fail a test that executes no CHECK, so an empty or comment-only body cannot pass.
set -u
here=$(cd "$(dirname "$0")" && pwd)
make -s --no-print-directory -C "$here" build/fixture_empty || exit 1
out=$("$here/build/fixture_empty" 2>&1)
rc=$?
if [ "$rc" -eq 0 ] || ! grep -q 'no CHECK executed' <<<"$out"; then
    echo "check_tests: empty test body was not rejected (exit $rc)" >&2
    echo "$out" >&2
    exit 1
fi
echo "check_tests: empty test body rejected"
