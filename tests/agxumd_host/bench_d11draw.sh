#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# PERFCPU.md: bench_d11draw.sh <out exe> [cc flags]: builds bench_d11draw.c (-O2) against this tree (SRC_d11 + agx_test_main)
here=$(cd "$(dirname "$0")" && pwd); out=${1:-$here/build/bench_d11draw}; shift
srcs=$(make -s -C "$here" -f Makefile -f <(printf 'pv:\n\t@echo $(SRC_d11)\n') pv)
list=""; for s in $srcs; do list="$list $here/$s"; done
(cd "$here" && cc -pthread -std=gnu11 -O2 -w "$@" -I../../win/gpu/agxumd -I../../win/gpu/agxumd/third_party/agx3c -I../../win/gpu/agxumd/gen -I../../win/gpu/agxkmd/core -I. -o "$out" bench_d11draw.c agx_test_main.c $list -lm)
