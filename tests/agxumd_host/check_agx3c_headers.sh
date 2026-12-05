#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# win/gpu/agxumd/third_party/agx3c/*.h are verbatim copies of the compiler repository's headers at the commit SOURCE.txt names (SKIP when the repository is not on this host).
set -u
cd "$(dirname "$0")/../../win/gpu/agxumd/third_party/agx3c" || exit 2
intree=../../../../tools/agx3c
if [ -f "$intree/native/agx3c.h" ] && [ -f "$intree/be/agx3_binding.h" ]; then      # the compiler tree is part of this repository (a development stream merged): the in-tree files are the source
    fail=0
    cmp -s "$intree/native/agx3c.h" agx3c.h || { echo "check_agx3c_headers: FAIL agx3c.h differs from tools/agx3c/native"; fail=1; }
    cmp -s "$intree/be/agx3_binding.h" agx3_binding.h || { echo "check_agx3c_headers: FAIL agx3_binding.h differs from tools/agx3c/be"; fail=1; }
    [ $fail = 0 ] && echo "PASS check_agx3c_headers (in-tree)"
    exit $fail
fi
repo=${AGX3C_REPO:-~/the generator tree}
commit=$(awk '/^Commit/ {print $2}' SOURCE.txt)
if ! git -C "$repo" cat-file -e "$commit" 2>/dev/null; then echo "SKIP check_agx3c_headers: $commit not in $repo"; exit 0; fi
fail=0
git -C "$repo" show "$commit:tools/agx3c/native/agx3c.h" | cmp -s - agx3c.h || { echo "check_agx3c_headers: FAIL agx3c.h differs from $commit"; fail=1; }
git -C "$repo" show "$commit:tools/agx3c/be/agx3_binding.h" | cmp -s - agx3_binding.h || { echo "check_agx3c_headers: FAIL agx3_binding.h differs from $commit"; fail=1; }
[ $fail = 0 ] && echo "PASS check_agx3c_headers ($commit)"
exit $fail
