#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# on the Mac: sh run.sh [empty|store|args|iota|copy]; everything stays under ~/obcap
set -e
cd ~/obcap
[ -f obcap_interpose.dylib ] || clang -arch arm64 -dynamiclib -O1 -o obcap_interpose.dylib obcap_interpose.c -framework IOKit
[ -f obcap_test ] || clang -arch arm64 -fobjc-arc -O1 -o obcap_test obcap_test.m -framework Metal -framework Foundation
M=${1:-store}
rm -rf cap-$M; mkdir cap-$M
OBCAP_DIR=$PWD/cap-$M DYLD_INSERT_LIBRARIES=$PWD/obcap_interpose.dylib ./obcap_test $M 2>&1 | tee cap-$M/stdout.txt
echo done; du -sh cap-$M
