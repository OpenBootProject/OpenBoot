#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The removed debug transports (USB proxy, CDC gadget, m1n1 debugusb path, HV, proxy host tools) must not return,
# and the kept USB1 host stack and the UI debug tile must survive in main.c. Usage: check_removed.sh [elf]
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
elf=${1:-$root/openboot/build/openboot-raw.elf}
src=$root/openboot/src
fail=0

# The host package, the proxy clients and the tools that only spoke to the proxy are gone for good.
gone='host/openboot openboot/tests/python/test_proxyclient
tools/host/fbgrab.py tools/host/fulllog.py tools/host/raw_payload.py
tools/raw_payload.py tools/el2_diag.py tools/el2_watch.py tools/m5wait.py tools/raw_el2_core1_test.py
tools/ui_ctl.py tools/ui_e1.py tools/ui_kbl.py tools/ui_smc_probe.py
tools/ui_mtp.py tools/ui_mtp_boot.py tools/ui_mtp_bridge.py tools/ui_mtp_dc.py tools/ui_mtp_events.py
tools/ui_mtp_hid.py tools/ui_mtp_stage_a.py tools/ui_mtp_touch.py tools/ui_mtp_touch_boot.py
tests/ui_host/test_e1.py tests/ui_host/test_kbl.py tests/ui_host/test_mtp_boot.py tests/ui_host/test_mtp_bridge.py
tests/ui_host/test_mtp_probe.py tests/ui_host/test_mtp_stage_a.py tests/ui_host/test_mtp_touch.py
tests/ui_host/test_mtp_touch_boot.py'
for p in $gone; do
    if [ -e "$root/$p" ]; then
        echo "check_removed: $p still exists" >&2
        fail=1
    fi
done
refs=$(cd "$root" && grep -rlE --exclude=check_removed.sh --exclude-dir=__pycache__ 'openboot\.proxy|OpenBootProxy|ui_ctl' tools tests openboot/tests docs/chainload.md README.md)
if [ -n "$refs" ]; then
    echo "check_removed: the proxy client is still named in:" >&2
    echo "$refs" >&2
    fail=1
fi

if [ ! -f "$elf" ]; then
    echo "SKIP check_removed: no firmware ELF"
    exit "$fail"
fi

# The hold module (src/dbg_hold.c, OB_HOLD in build/dbg_cfg.h, default 1) restores the proxy and the CDC gadget for usb-drd0 only. Their sources are
# in the tree for every build; what OB_HOLD decides is what the image links. OB_HOLD=1: uartproxy_run, proxy_process, usb_dwc3_init and usb_iodev_init
# are allowed in the ELF. OB_HOLD=0 (and a build tree with no dbg_cfg.h): the old list applies to the ELF unchanged, so a sealed image has none of them.
hold=0
grep -qx '#define OB_HOLD 1' "$root/openboot/build/dbg_cfg.h" 2>/dev/null && hold=1
banned='uartproxy_run proxy_process usb_dwc3_init usb_iodev_init usb_enable_debugusb tps6598x_enter_kis tps6598x_enable_debugusb hv_init ui_proto_event'
if [ "$hold" = 1 ]; then
    banned='usb_enable_debugusb tps6598x_enter_kis tps6598x_enable_debugusb hv_init ui_proto_event'
fi
syms=$(llvm-nm "$elf" | awk '{print $NF}')
for s in $banned; do
    if grep -qx "$s" <<<"$syms"; then
        echo "check_removed: symbol $s is still in $(basename "$elf")" >&2
        fail=1
    fi
done

for f in dbg6_kis.c dbg6_kis.h; do
    if [ -e "$src/$f" ]; then
        echo "check_removed: openboot/src/$f still exists" >&2
        fail=1
    fi
done
for p in tests/kis_host tools/dbg6_kis.py; do
    if [ -e "$root/$p" ]; then
        echo "check_removed: $p still exists" >&2
        fail=1
    fi
done

# src/hv stays on disk but is out of the build, and still names the removed proxy API. The restored proxy, gadget and ring buffer are used by the hold
# module and by each other, and by nothing else.
hold_users='proxy.c uartproxy.c usb_dwc3.c ringbuffer.c dbg_hold.c usb.c'
inc=$(cd "$src" && grep -rlE --exclude-dir=hv '"(proxy|uartproxy|ringbuffer|usb_dwc3)\.h"' . | sed 's#^\./##' | grep -vxF -f <(tr ' ' '\n' <<<"$hold_users"))
if [ -n "$inc" ]; then
    echo "check_removed: includes of the hold module's headers outside it in:" >&2
    echo "$inc" >&2
    fail=1
fi

refs=$(cd "$src" && grep -rnE --exclude-dir=hv 'uartproxy_run|USB_IODEV_COUNT|usb_iodev_bringup' . | grep -vE '^\./(dbg_hold\.c|uartproxy\.[ch]|iodev\.h|usb\.c):')
if [ -n "$refs" ]; then
    echo "check_removed: references to removed names:" >&2
    echo "$refs" >&2
    fail=1
fi

for kept in 'usb_init();' 'ui_debug_ready(' 'openboot_usb_start();' 'main_loop();'; do
    if ! grep -qF "$kept" "$src/main.c"; then
        echo "check_removed: main.c lost '$kept'" >&2
        fail=1
    fi
done

if [ "$fail" -ne 0 ]; then
    exit 1
fi
echo "check_removed: ok"
