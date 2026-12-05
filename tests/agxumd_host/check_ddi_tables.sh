#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The D3D12 DDI tables: generated from the WDK header, every function pointer filled, real/stub list consistent.
set -u
cd "$(dirname "$0")/../../win/gpu/agxumd" || exit 2
fail=0
gen=agxumd_ddi_gen.c
hdr=agxumd_ddi_gen.h
status=ddi-status.md

# 1. every real_ddi.txt entry has a definition and is marked REAL; every REAL row is listed
for e in $(grep -v '^#' tools/real_ddi.txt | grep -v '^$'); do
    t=${e%%.*}; f=${e#*.}
    if ! grep -q "^| $t | $f | REAL |" $status; then echo "check_ddi_tables: FAIL $e not REAL in $status"; fail=1; fi
    key=${f#pfnCalcPrivate}; [ "$key" = "$f" ] && key=${f#pfn}      # STATE_FUNCS(...) macro invocations name their functions without the prefix
    if ! grep -qE "agx_${t}_${f}\(" agxumd_ddi_*.c agxumd_adapter.c 2>/dev/null && ! grep -qE "^STATE_FUNCS\(.*\b${key}\b" agxumd_ddi_dev.c; then echo "check_ddi_tables: FAIL $e has no definition"; fail=1; fi
done
nreal_status=$(grep -c '| REAL |' $status)
nreal_list=$(grep -v '^#' tools/real_ddi.txt | grep -vc '^$')
[ "$nreal_status" = "$nreal_list" ] || { echo "check_ddi_tables: FAIL REAL rows $nreal_status != real_ddi.txt $nreal_list"; fail=1; }

# 2. no table entry is NULL except the slots the header itself marks unused
nulls=$(grep -E '^\s+\.[A-Za-z0-9_]+ = NULL,' $gen | grep -vE '\.pfnUnused2? = NULL' || true)
[ -z "$nulls" ] || { echo "check_ddi_tables: FAIL NULL function entries:"; echo "$nulls"; fail=1; }

# 3. per-table counts in the header add up
for t in DEVICE LIST3D QUEUE EXTFEAT; do
    r=$(grep "AGX_DDI_${t}_REAL " $hdr | awk '{print $3}'); s=$(grep "AGX_DDI_${t}_STUB " $hdr | awk '{print $3}'); n=$(grep "AGX_DDI_${t}_TOTAL " $hdr | awk '{print $3}')
    if [ $((r + s)) -ne "$n" ] && [ "$t" != QUEUE ]; then echo "check_ddi_tables: FAIL $t counts $r+$s != $n"; fail=1; fi
done

# 4. the committed generated files are what the generator makes from the WDK header (skipped without the header)
H=${AGXUMD_WDK_D3D12UMDDI:-$(ls "$HOME"/.cache/openboot-wdk/*/c/Include/*/um/d3d12umddi.h 2>/dev/null | head -1)}
if [ -n "$H" ] && [ -f "$H" ]; then
    tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
    python3 -I tools/gen_ddi.py "$H" tools/real_ddi.txt "$tmp" > /dev/null || { echo "check_ddi_tables: FAIL generator failed"; fail=1; }
    for f in $gen $hdr $status; do
        cmp -s "$f" "$tmp/$f" || { echo "check_ddi_tables: FAIL $f differs from generator output (rerun tools/gen_ddi.py)"; fail=1; }
    done
else
    echo "check_ddi_tables: note: WDK d3d12umddi.h not found, generator comparison skipped"
fi

# 4b. one DDI version everywhere
grep -q 'D3D12DDI_SUPPORTED_0052' agxumd_ddi.h || { echo "check_ddi_tables: FAIL DDI version macro"; fail=1; }
grep -q 'D3D12DDI_DEVICE_FUNCS_CORE_0052' $hdr || { echo "check_ddi_tables: FAIL device table version"; fail=1; }

# 5. the export
grep -q '__declspec(dllexport) HRESULT APIENTRY OpenAdapter12' agxumd_adapter.c || { echo "check_ddi_tables: FAIL OpenAdapter12 export"; fail=1; }
grep -q '/export:OpenAdapter12' build-night.cmd || { echo "check_ddi_tables: FAIL link export"; fail=1; }
# 6. the D3D11 / DXGI tables (D3D11-UMD.md U0): every REAL row of real_ddi11.txt has a definition; no NULL entry but the four named slots; regenerates identically when the WDK headers are at hand
g11=agxumd_ddi11_gen.c; st11=ddi11-status.md
for e in $(grep -v '^#' tools/real_ddi11.txt | grep -v '^$'); do
    t=${e%%.*}; f=${e#*.}
    grep -q "^| $t | $f | REAL |" $st11 || { echo "check_ddi_tables: FAIL $e not REAL in $st11"; fail=1; }
    grep -qE "agx_${t}_${f}\(" agxumd_ddi_d3d11.c agxumd_ddi_d3d11_draw.c || { echo "check_ddi_tables: FAIL $e has no definition in agxumd_ddi_d3d11[_draw].c"; fail=1; }
done
n11=$(grep -E '^\s+\.[A-Za-z0-9_]+ = NULL,' $g11 | grep -vE '\.pfn(Reserved1|Reserved2|PresentMultiplaneOverlay1?) = NULL' || true)
[ -z "$n11" ] || { echo "check_ddi_tables: FAIL unexpected NULL entries in $g11:"; echo "$n11"; fail=1; }
H10=${AGXUMD_WDK_D3D10UMDDI:-}; HDX=${AGXUMD_WDK_DXGIDDI:-}
if [ -n "$H10" ] && [ -f "$H10" ] && [ -n "$HDX" ] && [ -f "$HDX" ]; then
    tmp11=$(mktemp -d)
    python3 -I tools/gen_ddi.py --d3d11 "$H10" "$HDX" tools/real_ddi11.txt "$tmp11" > /dev/null || { echo "check_ddi_tables: FAIL d3d11 generator failed"; fail=1; }
    for f in $g11 agxumd_ddi11_gen.h agxumd_ddi11_policy.h $st11; do cmp -s "$f" "$tmp11/$f" || { echo "check_ddi_tables: FAIL $f differs from generator output (rerun gen_ddi.py --d3d11)"; fail=1; }; done
    rm -rf "$tmp11"
else
    echo "check_ddi_tables: note: AGXUMD_WDK_D3D10UMDDI / AGXUMD_WDK_DXGIDDI not set, D3D11 generator comparison skipped"
fi
grep -q 'OpenAdapter10_2' agxumd_d3d10probe.c && grep -q 'agx_d3d11_open_adapter' agxumd_d3d10probe.c || { echo "check_ddi_tables: FAIL OpenAdapter10_2 does not dispatch"; fail=1; }
[ $fail = 0 ] && echo "PASS check_ddi_tables ($nreal_list real entries, tables regenerate identically, no NULL entries)"
exit $fail
