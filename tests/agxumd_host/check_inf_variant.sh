#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# agxkmd.inf (M1, no UMD) must stay free of user-mode registration; agxkmd-umd.inf (M2) must carry it.
set -euo pipefail
d=$(cd "$(dirname "$0")/../../win/gpu/agxkmd" && pwd)
if grep -qiE '^[^;]*(UserModeDriverName|InstalledDisplayDrivers|agxumd)' "$d/agxkmd.inf"; then echo "agxkmd.inf has UMD registration"; exit 1; fi
grep -qxF 'HKR,,UserModeDriverName,%REG_MULTI_SZ%,"<>",%13%\agxumd.dll,"<>",%13%\agxumd.dll' "$d/agxkmd-umd.inf"   # D3D11-PATH DWM: DX10 = the FL 10_1 probe adapter, DX11 "<>" = D3D11On12
grep -qE '^HKR,,InstalledDisplayDrivers,%REG_MULTI_SZ%,agxumd' "$d/agxkmd-umd.inf"
grep -qE '^agxumd.dll = 1' "$d/agxkmd-umd.inf"
grep -qE '^CatalogFile = agxkmd.cat' "$d/agxkmd-umd.inf"
grep -qxF 'HKR,,UserModeDriverName,%REG_MULTI_SZ%,"<>",%13%\agxumd.dll,"<>",%13%\agxumd.dll' "$d/agxkmd-umd-11on12.inf"
grep -qxF 'HKR,,UserModeDriverName,%REG_MULTI_SZ%,%13%\agxumd.dll,%13%\agxumd.dll,%13%\agxumd.dll,%13%\agxumd.dll' "$d/agxkmd-umd-4slot.inf"
grep -qxF 'HKR,,UserModeDriverName,%REG_MULTI_SZ%,"<>",%13%\agxumd.dll,%13%\agxumd.dll,%13%\agxumd.dll' "$d/agxkmd-umd-d3d11.inf"   # D3D11-UMD.md section 5: DX11 slot = agxumd (native D3D11); the slot back to "<>" is the rollback
grep -qE '^HKR,,InstalledDisplayDrivers,%REG_MULTI_SZ%,agxumd' "$d/agxkmd-umd-d3d11.inf"
grep -qE '^CatalogFile = agxkmd.cat' "$d/agxkmd-umd-d3d11.inf"
grep -q 'ROLLBACK' "$d/agxkmd-umd-d3d11.inf"
echo "check_inf_variant: ok"
