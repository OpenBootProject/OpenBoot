#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# include/vans_regs.h: each of VANS_U8/U32/U64 is independent. An includer defining only U32 and U64 (the EDK2 shape) must compile
# with -Werror, with no macro redefinition. Usage: check_vans_regs_include.sh [header]
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
hdr=${1:-$here/../../include/vans_regs.h}
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
cat > "$tmp/t.c" <<C
typedef unsigned int MY32; typedef unsigned long long MY64;
#define VANS_U32 MY32
#define VANS_U64 MY64
#include "$hdr"
_Static_assert(sizeof(struct vans_info) == 96, "vans_info");
_Static_assert(sizeof(VANS_U32) == 4, "u32 is the includer's");
C
cc -std=c99 -Wall -Werror -fsyntax-only "$tmp/t.c" || { echo "check_vans_regs_include: FAIL"; exit 1; }
echo "check_vans_regs_include: PASS"
