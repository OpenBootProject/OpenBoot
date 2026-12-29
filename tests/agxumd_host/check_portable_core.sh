#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The portable core must stay portable: no Windows/WDK headers, compiles pedantic C11, and the files shared with
# the kernel driver (agx_submit_abi.[ch]) need no libc symbol at all.
set -u
cd "$(dirname "$0")/../../win/gpu/agxumd" || exit 2
fail=0
s=../../../shared/agx
portable="$s/agx_submit_abi.h $s/agx_user_block.h $s/agx_user_seen.h $s/agx_submit_abi.c agxumd_cmd.h agxumd_cmd.c agxumd_shader.h agxumd_shader.c agxumd_kmt.h agxumd_kmt_fake.h agxumd_kmt_fake.c agxumd_gen.h agxumd_gen.c agxumd_front.h agxumd_dxbc.h agxumd_front.c agxumd_cs.c agxumd_cs.h agxumd_cfront.c agxumd_cfront.h agxumd_cdisp.c agxumd_cdisp.h agxumd_d3d11.h agxumd_d3d11.c agxumd_d3d11dev.h agxumd_d3d11dev.c agxumd_video.h agxumd_video.c agxumd_avd_h264.h agxumd_avd_h264.c agxumd_avd_hevc.h agxumd_avd_hevc.c agxumd_vdec.h agxumd_vdec.c agxumd_vdec11.h agxumd_vdec11.c agxumd_dxva.h agxumd_avd_job.h agxumd_fmt.h agxumd_fmt.c agxumd_layout.h agxumd_layout.c agxumd_fmt_hw.h agxumd_fmt_hw.c agxumd_texdesc.h agxumd_texdesc.c agxumd_rtview.h agxumd_smpdesc.h agxumd_smpdesc.c agxumd_gg.h agxumd_gg.c agxumd_skip.h agxumd_skip.c agxumd_msaa.h agxumd_msaa.c agxumd_scene.h agxumd_scene.c agxumd_bind.h agxumd_bind.c agxumd_rtc.h agxumd_d11res.h agxumd_d11res.c agxumd_d11ctx.h agxumd_d11ctx.c agxumd_d11dxgi.c agxumd_d11dxgi.h agxumd_d11state.h agxumd_d11state.c agxumd_prerast.h agxumd_prerast.c"
for f in $portable; do
    if grep -nE '#[[:space:]]*include[[:space:]]*[<"](windows|winnt|wdm|ntddk|d3d[0-9a-z_]*|dxgi[0-9a-z_]*|agxumd_win|agxumd_ddi|agxumd_kmt_win)\.h[>"]' "$f"; then
        echo "check_portable_core: FAIL $f includes a Windows header"; fail=1
    fi
done
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for f in $s/agx_submit_abi.c agxumd_cmd.c agxumd_shader.c agxumd_kmt_fake.c agxumd_gen.c agxumd_front.c agxumd_cdisp.c agxumd_cfront.c agxumd_cs.c agxumd_dxbc.c agxumd_d3d11.c agxumd_d3d11dev.c agxumd_video.c agxumd_avd_h264.c agxumd_avd_hevc.c agxumd_vdec.c agxumd_vdec11.c agxumd_fmt.c agxumd_layout.c agxumd_fmt_hw.c agxumd_texdesc.c agxumd_smpdesc.c agxumd_gg.c agxumd_skip.c agxumd_msaa.c agxumd_scene.c agxumd_bind.c agxumd_rtc.c agxumd_d11res.c agxumd_d11ctx.c agxumd_d11dxgi.c agxumd_d11state.c agxumd_prerast.c agxumd_genhdr_check.c; do
    if ! cc -std=c11 -pedantic -Wall -Wextra -Werror -c -I. -Ithird_party/agx3c -I../agxkmd/core -I$s "$f" -o "$tmp/$(basename "$f").o" 2> "$tmp/err"; then
        echo "check_portable_core: FAIL $f does not compile as pedantic C11"; cat "$tmp/err"; fail=1
    fi
done
# kernel-shareable: no undefined symbols in agx_submit_abi.o
cc -std=c11 -ffreestanding -fno-builtin -fno-stack-protector -O2 -c $s/agx_submit_abi.c -o "$tmp/abi_fs.o" 2> "$tmp/err" || { echo "check_portable_core: FAIL freestanding compile"; cat "$tmp/err"; fail=1; }
und=$(nm -u "$tmp/abi_fs.o" 2>/dev/null | grep -v '^$')
if [ -n "$und" ]; then
    echo "check_portable_core: FAIL agx_submit_abi.c needs libc symbols:"; echo "$und"; fail=1
fi
[ $fail = 0 ] && echo "PASS check_portable_core (no Windows headers, pedantic C11, abi object has 0 undefined symbols)"
exit $fail
