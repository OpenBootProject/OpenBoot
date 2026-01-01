#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Runs on the M1 inside ~/agxoracle: every gapkit case under the oracle shim; out/<case>/pipelines.metallib = the G17X compile of the case's pipelines.
# Needs gapcase (built from tools/agxcap/gapkit/gapcase.m) and oracle_interpose.dylib in this directory. Nothing is dispatched (the shim exits on the first commit).
cd "$(dirname "$0")" || exit 1
mkdir -p out
for c in $(./gapcase list); do
  rm -rf out/$c; mkdir -p out/$c
  MTL_SHADER_CACHE_SIZE=0 OBCAP_DIR=$PWD/out/$c AGXORACLE_EXIT=1 DYLD_INSERT_LIBRARIES=$PWD/oracle_interpose.dylib ./gapcase $c > out/$c/stdout.txt 2>&1 &
  pid=$!
  ( sleep 60; kill -9 $pid 2>/dev/null ) & wd=$!
  wait $pid; rc=$?
  kill $wd 2>/dev/null; wait $wd 2>/dev/null
  echo "$c rc=$rc $([ -f out/$c/pipelines.metallib ] && echo metallib || echo none)"
done
