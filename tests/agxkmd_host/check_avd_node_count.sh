#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# AVD.md "B2 fix" (2026-11-26): dxgkrnl takes the node count of a physical adapter from QAI 15 (DXGK_PHYSICALADAPTERCAPS.NumExecutionNodes) and refuses a context with
# NodeOrdinal >= it (DxgkCreateContextVirtualInternal, 28000 WdLog line 0x11e) before DxgkDdiCreateContext; DRIVERCAPS.NbAsymetricProcessingNodes alone is not enough.
# Both counts must come from agx_wavd_node_count, and node 1's metadata must be VIDEO_DECODE with the adapter's GpuMmu flag (NodeSupportsGpuVa, line 0x132).
# --selftest: the agx-int-129 text (NumExecutionNodes = 1) must FAIL.
set -u
here=$(cd "$(dirname "$0")" && pwd)
src="$here/../../win/gpu/agxkmd/wddm"
check() { # $1 = agx_wddm.c, $2 = agx_wavd.c
    local f=$1 w=$2 fail=0
    grep -q 'NbAsymetricProcessingNodes = agx_wavd_node_count(a->avd)' "$f" || { echo "check_avd_node_count: FAIL (DRIVERCAPS node count not from agx_wavd_node_count)"; fail=1; }
    grep -q 'NumExecutionNodes = (WORD)agx_wavd_node_count(a->avd)' "$f" || { echo "check_avd_node_count: FAIL (QAI 15 NumExecutionNodes not from agx_wavd_node_count)"; fail=1; }
    if grep -E 'NumExecutionNodes = [0-9]' "$f" >/dev/null; then echo "check_avd_node_count: FAIL (a constant NumExecutionNodes)"; fail=1; fi
    grep -q 'md->EngineType = DXGK_ENGINE_TYPE_VIDEO_DECODE' "$w" || { echo "check_avd_node_count: FAIL (node 1 is not VIDEO_DECODE)"; fail=1; }
    grep -q 'md->GpuMmuSupported = gpummu' "$w" || { echo "check_avd_node_count: FAIL (node 1 GpuMmuSupported not the adapter's)"; fail=1; }
    grep -q 'unsigned agx_wavd_node_count(const struct agx_wavd \*w) { return w ? 2u : 1u; }' "$w" || { echo "check_avd_node_count: FAIL (agx_wavd_node_count changed: review both counts)"; fail=1; }
    return $fail
}
if [ "${1:-}" = --selftest ]; then
    t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
    sed 's/NumExecutionNodes = (WORD)agx_wavd_node_count(a->avd);/NumExecutionNodes = 1;/' "$src/agx_wddm.c" > "$t/w.c"
    if check "$t/w.c" "$src/agx_wavd.c" >/dev/null; then echo "check_avd_node_count --selftest: FAIL (the 129 text passed)"; exit 1; fi
    echo "check_avd_node_count --selftest: ok"; exit 0
fi
check "$src/agx_wddm.c" "$src/agx_wavd.c" && echo "check_avd_node_count: ok"
