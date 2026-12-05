#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# AVD-WDDM.md B2: the UMD's copy of the node-1 job ABI (win/gpu/agxumd/agx_avd_abi.h; the UMD build ships only win/gpu/agxumd) must equal the KMD's
# (win/gpu/agxkmd/avd/agx_avd_abi.h) byte for byte.
cd "$(dirname "$0")/../.." || exit 2
k=win/gpu/agxkmd/avd/agx_avd_abi.h; u=win/gpu/agxumd/agx_avd_abi.h
[ -f "$k" ] || { echo "check_avd_abi_copy: SKIP ($k absent on this line)"; exit 0; }
cmp -s "$k" "$u" && { echo "PASS check_avd_abi_copy ($u == $k)"; exit 0; }
echo "check_avd_abi_copy: FAIL $u differs from $k"; diff "$k" "$u" | head -20; exit 1
