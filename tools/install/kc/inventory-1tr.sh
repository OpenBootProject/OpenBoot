#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Read-only 1TR tool inventory. Never fails the run on a missing tool.
for c in md5 shasum openssl ssh-keygen python3 perl kmutil bputil diskutil bless nvram csrutil hdiutil dd plutil sw_vers; do
    p=$(command -v "$c" 2>/dev/null) || p=""
    if [ -n "$p" ]; then echo "$c: $p"; else echo "$c: MISSING"; fi
done
if command -v sw_vers >/dev/null 2>&1; then sw_vers 2>&1 || true; fi
exit 0
