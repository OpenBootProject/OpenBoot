#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# On the M5 in macOS (needs the Xcode command line tools: clang + Metal framework headers). No metal shader compiler step: the MSL is compiled at run time
# by newLibraryWithSource (same as every earlier obcap scene). Builds into the directory of this script: obcap_interpose.dylib, gapcase.
set -e
cd "$(dirname "$0")"
clang -arch arm64 -dynamiclib -O1 -o obcap_interpose.dylib obcap_interpose.c -framework IOKit
clang -arch arm64 -fobjc-arc -O1 -Wall -Wno-unused-variable -Wno-unused-function -o gapcase gapcase.m -framework Metal -framework Foundation 2>build.log || { echo "BUILD FAILED, see build.log"; grep error build.log | head -20; exit 1; }
echo "built: $(./gapcase list | wc -l | tr -d ' ') cases; warnings: $(grep -c warning build.log || true)"
./gapcase list | sort > .have; grep -v '^#' cases.list | grep . | sort > .want
if ! diff -q .have .want >/dev/null; then echo "cases.list and gapcase list differ:"; diff .have .want || true; fi
rm -f .have .want
