#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# sh <kit>/obinstall/install.sh  -- installs the boot object of this kit (1TR terminal). md5 -q is the only checksum tool in 1TR.
# OB_DRYRUN=1: every check and the Enter prompt, no backup copy, no kmutil. Idempotent: a second run says "already installed".
# Steps: 1 own object (size, md5 of MD5SUMS, layout-3 package header@OB_SLOTCHK_TXT@)  2 find the installed object of the volume group
#   3 refuse unless it is one of the objects this kit knows (its rollback objects)  4 back it up next to the kit, verify the copy
#   5 install-kc.sh (kmutil configure-boot)  6 re-read the installed file and verify its payload.
# Nothing else is written: kmutil replaces the one custom boot object of this volume group. No bputil -n/-c, no reboot.
# Emergency knobs (your own decision): OB_SKIP_INSTALLED_CHECK=1 (do not look at, check or back up the installed object), OB_BACKUP_DIR=<dir>.
set -u
PATH=$PATH:/usr/bin:/bin:/usr/sbin:/sbin
export PATH
here=$(cd "$(dirname "$0")" && pwd)
VGID=${OB_VGID:-@OB_VGID@}
case "$VGID" in *@*) echo "REFUSED: kit not generated (VGID unset)"; exit 2 ;; esac
. "$here/ob-common.sh"
o=openboot-nobx-kc.macho
sum=$(grep "[ *]$o\$" "$here/MD5SUMS" | cut -d' ' -f1)
[ -n "$sum" ] || { echo "REFUSED: no md5 for $o in MD5SUMS"; exit 3; }
say "step 1/6: kit object $o"
[ -f "$here/$o" ] || { echo "REFUSED: $here/$o is missing"; exit 3; }
sz=$(wc -c < "$here/$o" | tr -d ' ')
[ "$sz" = $OB_PAYLOAD ] || { echo "REFUSED: object size $sz is not $OB_PAYLOAD (truncated copy?)"; exit 3; }
got=$(lc "$(md5 -q "$here/$o")")
[ "$got" = "$sum" ] && [ "$got" = "$OB_NEW_MD5" ] || { echo "REFUSED: object md5 $got, MD5SUMS says $sum"; exit 3; }
ob_magic_at "$here/$o" $OB_PKG_OFF OBFDPKG1 || { echo "REFUSED: no OBFDPKG1 package header (not a layout-3 object)"; exit 3; }
@OB_SLOTCHK@
say "object md5 $got, size $sz, package header ok"

say "step 2/6: installed object of volume group $VGID"
if [ -n "${OB_SKIP_INSTALLED_CHECK:-}" ]; then
    say "WARNING: OB_SKIP_INSTALLED_CHECK=1, the installed object is NOT checked and NOT backed up"
else
    ob_find_installed || { echo "REFUSED: cannot identify exactly one installed kernelcache.custom file for the coih of $VGID (mount Preboot; or OB_SKIP_INSTALLED_CHECK=1 on your own decision). Nothing was changed."; exit 5; }
    say "installed: $OB_CUR"
    cls=$(ob_classify "$OB_CUR")
    say "step 3/6: classification: $cls"
    case $cls in
        new) say "already installed (payload md5 $sum): nothing to do"; exit 0 ;;
        known:*) tag=${cls#known:} ;;
        *) echo "REFUSED: the installed object is not one this kit knows ($cls). Nothing was changed."; exit 5 ;;
    esac
    bk=${OB_BACKUP_DIR:-$here/../obinstall-backup}
    bkf=$bk/kernelcache.custom.$OB_CUR_SUFFIX.$tag.im4p
    want=$(lc "$(md5 -q "$OB_CUR")")
    say "step 4/6: backup to $bkf (md5 $want)"
    if [ -n "${OB_DRYRUN:-}" ]; then
        say "OB_DRYRUN=1: backup not written; probing that $bk is writable"
        mkdir -p "$bk" && : > "$bk/.probe" && rm -f "$bk/.probe" || { echo "REFUSED: $bk is not writable (carrier read-only?). Nothing was changed."; exit 6; }
    elif [ -f "$bkf" ] && [ "$(lc "$(md5 -q "$bkf")")" = "$want" ]; then
        say "backup already there and verified"
    else
        mkdir -p "$bk" && cp "$OB_CUR" "$bkf.part" && mv "$bkf.part" "$bkf" || { rm -f "$bkf.part"; echo "REFUSED: backup copy failed (carrier read-only or full?). Nothing was changed."; exit 6; }
        [ "$(lc "$(md5 -q "$bkf")")" = "$want" ] || { rm -f "$bkf"; echo "REFUSED: backup copy md5 differs. Nothing was changed."; exit 6; }
        sync
        say "backup verified"
    fi
fi

say "step 5/6: install-kc.sh"
sh "$here/install-kc.sh" "$here/$o" "$sum"
rc=$?
[ $rc = 0 ] || { echo "install-kc.sh failed (rc $rc). Run: sh $here/rollback.sh"; exit $rc; }
[ -z "${OB_DRYRUN:-}" ] || { say "OB_DRYRUN=1: dry run complete, nothing changed"; exit 0; }

say "step 6/6: verify the installed object"
if ob_find_installed; then
    nc=$(ob_classify "$OB_CUR")
    if [ "$nc" = new ]; then say "POST-CHECK OK: $OB_CUR carries the kit object (payload md5 $sum). Reboot."; exit 0; fi
    echo "POST-CHECK FAILED: $OB_CUR is $nc. Run: sh $here/rollback.sh"; exit 7
fi
echo "POST-CHECK: could not identify the installed file by coih; check by hand (bputil -d -v $VGID | grep coih). If unsure: sh $here/rollback.sh"
exit 7
