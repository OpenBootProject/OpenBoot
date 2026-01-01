#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# sh <kit>/obinstall/install.sh  -- installs the boot object of this kit (1TR terminal).
# The md5 comes from MD5SUMS beside this script (md5 -q is the only checksum tool in 1TR). OB_DRYRUN=1: check and print only.
here=$(cd "$(dirname "$0")" && pwd)
o=openboot-nobx-kc.macho
sum=$(grep "[ *]$o\$" "$here/MD5SUMS" | cut -d' ' -f1)
[ -n "$sum" ] || { echo "REFUSED: no md5 for $o in MD5SUMS"; exit 3; }
exec sh "$here/install-kc.sh" "$here/$o" "$sum"
