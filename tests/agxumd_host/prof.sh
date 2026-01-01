#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# prof.sh <exe built with -DBENCH_SAMPLE -g -no-pie> <pcs file> [top N]: per function (leaf) and, for samples in libc (memset / memcpy), the caller, from the SIGPROF samples of bench_sampler.h (addr2line)
exe=$1; pcs=$2; n=${3:-25}
awk '{print "0x"$1}' $pcs | addr2line -f -e $exe 2>/dev/null | paste - - | awk '{print $1}' > $pcs.fn
awk '{print "0x"$2}' $pcs | addr2line -f -e $exe 2>/dev/null | paste - - | awk '{print $1}' > $pcs.c1
awk '{print "0x"$3}' $pcs | addr2line -f -e $exe 2>/dev/null | paste - - | awk '{print $1}' > $pcs.c2
paste $pcs.fn $pcs.c1 $pcs.c2 | awk '{k=$1; if ($1=="??") k="libc<-"$2"<-"$3; c[k]++; t++} END {for (f in c) printf "%6.1f%% %6d %s\n", 100*c[f]/t, c[f], f}' | sort -rn | head -$n
