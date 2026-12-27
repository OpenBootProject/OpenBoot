#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The N1 firmware is checked after it is out of the guest's reach (installer plan 5.2, D3, review finding 7). Static rule on openboot/src/wlan_boot.c, wlan_boot_fw():
#   1. the guest's blob is copied into the EL2-held block (fw_copy_in) before anything is hashed, and the hash (fw_policy -> fwpin_check) comes before the module is sent anything;
#   2. the buffer that is hashed (cpa) is the very one boot() maps into the chip's DART stream: boot() is never called with the guest's `pa`;
#   3. fw_copy_in copies with memcpy from the guest's pages and returns an address in the held block, never `pa`;
#   4. fw_policy hashes the copy it is given through fwpin_check, and both the profile fallbacks and the refusal go through `say`;
#   5. the copy is zeroed (fw_copy_out) after boot() has returned.
# Self-test: planted sources (hash before copy, boot(pa), no fwpin_check, copy not zeroed) must each fail.
# Usage: check_wlan_toctou.sh [wlan_boot.c]
set -u
here=$(cd "$(dirname "$0")" && pwd)
src=${1:-$here/../../openboot/src/wlan_boot.c}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

body() { # file start-pattern: from the line containing the pattern to the next line that is exactly "}"
    awk -v pat="$2" 'index($0, pat) && !/;/ { on = 1 } on { print } on && $0 == "}" { exit }' "$1"
}
lineno() { # text pattern: the first line number holding the fixed string, or empty
    grep -nF -- "$2" <<<"$1" | head -1 | cut -d: -f1
}

check() { # file: prints one problem per line, returns 1 when any
    local f=$1 fw copy pol i_copy i_pol i_boot i_out bad=0
    fw=$(body "$f" 's64 wlan_boot_fw(u64 pa, u64 len, u64 frame)')
    copy=$(body "$f" 'static u64 fw_copy_in(u64 pa, u64 len)')
    pol=$(body "$f" 'static bool fw_policy(u64 cpa, u64 len, const char **why)')
    [ -n "$fw" ] && [ -n "$copy" ] && [ -n "$pol" ] || { echo "wlan_boot_fw, fw_copy_in or fw_policy not found"; return 1; }
    i_copy=$(lineno "$fw" 'fw_copy_in(pa, len)')
    i_pol=$(lineno "$fw" 'fw_policy(cpa, len, &why)')
    i_boot=$(lineno "$fw" 'boot(cpa, len)')
    i_out=$(lineno "$fw" 'fw_copy_out();')
    for v in "$i_copy" "$i_pol" "$i_boot" "$i_out"; do
        [ -n "$v" ] || { echo "wlan_boot_fw lacks fw_copy_in(pa, len), fw_policy(cpa, len, &why), boot(cpa, len) or fw_copy_out()"; return 1; }
    done
    [ "$i_copy" -lt "$i_pol" ] || { echo "the hash (fw_policy) does not come after the copy (fw_copy_in)"; bad=1; }
    [ "$i_pol" -lt "$i_boot" ] || { echo "the module is sent before the hash (fw_policy)"; bad=1; }
    [ "$i_boot" -lt "$i_out" ] || { echo "the copy is zeroed before boot() returned"; bad=1; }
    if grep -qE 'boot\((pa|g_win_base)[,)]' <<<"$fw"; then echo "boot() is called with the guest's pa"; bad=1; fi
    grep -qF 'memcpy(dst, (const void *)(uintptr_t)pa, len);' <<<"$copy" || { echo "fw_copy_in does not memcpy the guest's blob into the held block"; bad=1; }
    grep -qF 'return HP(g_fw_off);' <<<"$copy" || { echo "fw_copy_in does not return the held copy's address"; bad=1; }
    if grep -qE 'return pa;' <<<"$copy"; then echo "fw_copy_in returns the guest's address"; bad=1; fi
    grep -qF 'fwpin_check(s, (const u8 *)(uintptr_t)cpa, len, why)' <<<"$pol" || { echo "fw_policy does not hash the copy through fwpin_check"; bad=1; }
    if grep -qE 'fwpin_check\([^)]*\bpa\b' <<<"$pol"; then echo "fw_policy hashes the guest's pa"; bad=1; fi
    return $bad
}

fail=0
out=$(check "$src") || { echo "check_wlan_toctou: FAIL: $out" >&2; fail=1; }

plant() { # name sed-expression
    sed "$2" "$src" >"$tmp/p.c"
    if check "$tmp/p.c" >/dev/null 2>&1; then
        echo "check_wlan_toctou: self-test: the plant '$1' passed" >&2
        fail=1
    fi
}
# hash before copy: swap the two statements' order by moving the policy call above the copy call
plant 'boot(pa) instead of the copy' 's/rc = boot(cpa, len);/rc = boot(pa, len);/'
plant 'no fwpin_check' 's/fwpin_check(s, (const u8 \*)(uintptr_t)cpa, len, why)/FWPIN_OK/'
plant 'policy hashes the guest pages' 's/fwpin_check(s, (const u8 \*)(uintptr_t)cpa, len, why)/fwpin_check(s, (const u8 *)(uintptr_t)0, len, why); if (cpa) fwpin_check(s, (const u8 *)(uintptr_t)pa, len, why)/'
plant 'copy not zeroed after the load' 's/^        fw_copy_out();$/        (void)0;/'
plant 'copy returns the guest address' 's/return HP(g_fw_off);/return pa;/'
plant 'no memcpy' 's/memcpy(dst, (const void \*)(uintptr_t)pa, len);/(void)dst;/'
# reorder: the module is sent (boot) in the branch before the policy
python3 -I - "$src" "$tmp/p.c" <<'PY'
import sys
s = open(sys.argv[1]).read()
a = "        } else if (!fw_policy(cpa, len, &why)) {\n            rc = WLAN_BOOT_E_PIN;\n        } else {\n            rc = boot(cpa, len);\n        }\n"
b = "        } else if ((rc = boot(cpa, len)) != 0 || !fw_policy(cpa, len, &why)) {\n            rc = WLAN_BOOT_E_PIN;\n        }\n"
if a not in s:
    sys.exit(2)
open(sys.argv[2], "w").write(s.replace(a, b))
PY
if [ $? -eq 0 ]; then
    check "$tmp/p.c" >/dev/null 2>&1 && { echo "check_wlan_toctou: self-test: boot() before fw_policy passed" >&2; fail=1; }
else
    echo "check_wlan_toctou: self-test: the reorder plant does not apply (the source changed)" >&2
    fail=1
fi
[ "$fail" -eq 0 ] && echo "check_wlan_toctou: the firmware is copied, hashed and then mapped from the same EL2-held buffer (7 plants refused)"
exit "$fail"
