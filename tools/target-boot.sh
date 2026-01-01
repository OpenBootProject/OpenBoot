#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Select M5's startup volume, then reboot through macvdmtool.
# Run on the M5 via ssh. Startup selection is persistent until changed again.
# 1TR/recoveryOS still requires a physical power-button hold.
set -e
MACVDMTOOL="${MACVDMTOOL:-$HOME/macvdmtool/macvdmtool}"

usage() {
    echo "usage: $0 {macos|m1n1boot|serial|status}" >&2
    echo "  macos      select the current macOS volume (/), then reboot" >&2
    echo "  m1n1boot   select /Volumes/m1n1boot, then reboot" >&2
    echo "  serial     reboot the currently selected volume into serial mode" >&2
    echo "  status     show the selected startup volume" >&2
}

case "${1:-}" in
    macos)
        sudo -n systemsetup -setstartupdisk /
        sudo -n "$MACVDMTOOL" reboot
        ;;
    m1n1boot)
        sudo -n systemsetup -setstartupdisk /Volumes/m1n1boot
        sudo -n "$MACVDMTOOL" reboot
        ;;
    serial)
        sudo -n "$MACVDMTOOL" reboot serial
        ;;
    status)
        systemsetup -getstartupdisk
        ;;
    *)
        usage
        exit 2
        ;;
esac
