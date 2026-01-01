#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Self-test of check_no_fw_payload.sh: a synthetic tree with a payload-CRC gate must FAIL, the real
# tree must PASS, a missing root must FAIL.
set -u
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d /tmp/kernel-fwpayload.XXXXXX)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/bad/core" "$tmp/good/core"
printf 'static const uint32_t fw_image_crc = 0;\n' > "$tmp/bad/core/agx_x.c"
printf '/* no payload gate here */\nstatic int x;\n' > "$tmp/good/core/agx_x.h"

mkdir -p "$tmp/ok/core" "$tmp/bad2/core"
printf 'uint32_t agx_fbv_crc32(uint32_t crc, const void *p, size_t n);\n' > "$tmp/ok/core/agx_fbc_view.h"
printf 'if (len < n || memcmp(text, lb->keep_prefix, n) != 0)\n' > "$tmp/ok/core/agx_logbuf.c"
# the same words in another file, or a real image compare, must still fail
printf 'if (memcmp(text, lb->keep_prefix, n) != 0)\n' > "$tmp/bad2/core/agx_other.c"
printf 'if (agx_fbv_crc32(0, p, n) != fw_image_crc)\n' > "$tmp/bad2/core/agx_fbc_view.c"
if ! CHECK_NO_FW_PAYLOAD_ROOT="$tmp/ok" bash "$here/check_no_fw_payload.sh" >/dev/null 2>&1; then
    echo "check_no_fw_payload selftest: FAIL (allowlisted pixel crc / log prefix refused)"
    exit 1
fi
if CHECK_NO_FW_PAYLOAD_ROOT="$tmp/bad2" bash "$here/check_no_fw_payload.sh" >/dev/null 2>&1; then
    echo "check_no_fw_payload selftest: FAIL (non-allowlisted memcmp / fw_image_crc passed)"
    exit 1
fi
if CHECK_NO_FW_PAYLOAD_ROOT="$tmp/bad" bash "$here/check_no_fw_payload.sh" >/dev/null 2>&1; then
    echo "check_no_fw_payload selftest: FAIL (a payload-CRC gate passed)"
    exit 1
fi
if ! CHECK_NO_FW_PAYLOAD_ROOT="$tmp/good" bash "$here/check_no_fw_payload.sh" >/dev/null 2>&1; then
    echo "check_no_fw_payload selftest: FAIL (a clean tree was refused)"
    exit 1
fi
if CHECK_NO_FW_PAYLOAD_ROOT="$tmp/missing" bash "$here/check_no_fw_payload.sh" >/dev/null 2>&1; then
    echo "check_no_fw_payload selftest: FAIL (a missing root passed)"
    exit 1
fi
echo "check_no_fw_payload selftest: ok"
