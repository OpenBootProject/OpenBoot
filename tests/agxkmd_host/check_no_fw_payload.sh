#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# No firmware-payload gate (S1-C item 5): the KMD drives the preloaded live GPU firmware/RVBAR/UAT as
# iBoot left them — nothing is compared against a firmware payload file or image (no CRC/sha equality
# gate, no memcmp against an expected image, no emulated firmware substitute). This guard is a floor,
# not the rule: the S1 plan section S1-C item 5 is the rule. A grep that cannot run (missing root,
# unreadable file) is a failure, never a pass. CHECK_NO_FW_PAYLOAD_ROOT overrides the root for the
# self-test.
set -u
here=$(cd "$(dirname "$0")" && pwd)
root="${CHECK_NO_FW_PAYLOAD_ROOT:-$here/../../win/gpu/agxkmd}"
# the part of the core that the firmware compiles too; the self-test sets only the root above
shared=()
[ -n "${CHECK_NO_FW_PAYLOAD_ROOT:-}" ] || shared=("$here/../../shared/agx")
pat='crc32|crc_32|image_crc|fw_crc|payload_crc|firmware_crc|sha256|memcmp'
if [ ! -d "$root" ]; then
    echo "check_no_fw_payload: FAIL (root is not a directory: $root)"
    exit 1
fi
# Allowlist (exact, per file): hits that are not a firmware-payload gate.
#  agx_fbc_view.[ch]: agx_fbv_crc32 is the checksum of the AGXRGB01 *pixel* file the viewer writes/reads.
#  agx_logbuf.c: memcmp against lb->keep_prefix (and the trim's record prefix) compares log text, not a firmware image.
#  agx_rndjob.[ch] (task H, run C3): the integrity check of the bridge container and of its sidecar files (the crc32 of the .rpl against its .crc, the crc32 inside the .exp, the AGXEXP02 magic) is the render JOB's input
#  check, a user-mode container the driver reads from a file; it is not a gate on the GPU firmware, which stays the live preloaded one.
allow='(agx_fbc_view\.[ch]:[0-9]+:.*(agx_fbv_crc32|crc32 \(zlib\) of the pixels))|(agx_logbuf\.c:[0-9]+:.*memcmp\((text, lb->keep_prefix|r \+ 8, prefix), n\))|(agx_rndjob\.[ch]:[0-9]+:.*(crc32|crc|memcmp\(b, "AGXEXP02"))'
# AVD-WDDM.md B1 (decision D7): the AVD M3 firmware is NOT a GPU firmware: agxkmd loads it into the decoder itself and must check it (size, vector table,
# sha256 allowlist of the blob the fp contract was reverse-engineered for). avd/ and its glue wddm/agx_wavd.c are therefore outside this GPU-firmware guard.
out=$(grep -rniE --binary-files=without-match --include='*.c' --include='*.h' \
      --exclude-dir=out --exclude-dir=obj --exclude-dir=avd --exclude=agx_wavd.c -e "$pat" "$root" "${shared[@]}" 2>&1)
rc=$?
if [ $rc -eq 0 ]; then
    out=$(printf '%s\n' "$out" | grep -vE -e "$allow")
    [ -z "$out" ] && rc=1
fi
if [ $rc -eq 0 ]; then
    echo "check_no_fw_payload: FAIL (the KMD must not gate on a firmware payload file/image; the live preloaded firmware is authoritative)"
    echo "$out"
    exit 1
elif [ $rc -ne 1 ]; then
    echo "check_no_fw_payload: FAIL (grep rc=$rc)"
    printf '%s\n' "$out"
    exit 1
fi
echo "check_no_fw_payload: ok"
