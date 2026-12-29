#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# FR3-LOWS-fix1 M-1: the L-4 note must cite the fwring header model, name the shared-line cases per header, and not claim every header shares a line.
set -u
d="$(cd "$(dirname "$0")/../../win/gpu/agxkmd" && pwd)"
h="$d/../../../shared/agx/agx_fwring.h"; r="$d/README.md"; rc=0
need() { grep -q -- "$2" "$1" || { echo "check_l4_note: $1 lacks: $2"; rc=1; }; }
bad()  { ! grep -q -- "$2" "$1" || { echo "check_l4_note: $1 still has: $2"; rc=1; }; }
need "$h" ''; need "$h" ''; need "$h" 'i = 0, 1, 2, 4, 5, 6'; bad "$h" 'i = 1, 2, 5, 6)'; bad "$h" '(i = 0, 3, 4, 7, 8'
need "$h" 'whole header area'; need "$h" 'INFERRED'
bad "$h" ''; bad "$h" 'own 64-byte-packed'
need "$r" '0, 1, 2, 4, 5, 6'; need "$r" 'seven checks'; bad "$r" 'six checks'; bad "$r" 'of a ring header lie in one 64-byte line'
[ $rc = 0 ] && echo "check_l4_note: ok"
exit $rc
