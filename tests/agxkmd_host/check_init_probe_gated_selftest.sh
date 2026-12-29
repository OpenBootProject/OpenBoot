#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Self-test of check_init_probe_gated.sh: an ungated caller must FAIL, a registry read inside the block must FAIL,
# the real tree must PASS, a missing tree must FAIL.
set -u
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d /tmp/kernel-initprobe.XXXXXX)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/bad1/wddm" "$tmp/bad1/core" "$tmp/bad2/wddm" "$tmp/bad2/core" "$tmp/good/wddm" "$tmp/good/core"

# bad1: the init-probe call sits outside the ifdef
cat > "$tmp/bad1/wddm/agx_wddm.c" <<'EOF'
static NTSTATUS start(void)
{
    st = agx_bringup_init_probe(&a->bu);
    return STATUS_SUCCESS;
}
EOF
cat > "$tmp/bad1/core/agx_bringup.c" <<'EOF'
agx_status agx_bringup_init_probe(struct agx_bringup *b)
{
    return AGX_OK;
}
EOF

# bad2: the block reads a registry value
cat > "$tmp/bad2/wddm/agx_wddm.c" <<'EOF'
#ifdef AGX_INIT_PROBE
static NTSTATUS start(void)
{
    st = agx_os_wdm_read_dword(a->pdo, L"AgxArmed", &v);
    st = agx_bringup_init_probe(&a->bu);
    return STATUS_SUCCESS;
}
#endif
EOF
cp "$tmp/bad1/core/agx_bringup.c" "$tmp/bad2/core/agx_bringup.c"

# good: gated, no registry read in the block; the core only defines the entry point
cat > "$tmp/good/wddm/agx_wddm.c" <<'EOF'
static NTSTATUS start(void)
{
#ifdef AGX_INIT_PROBE
    return agx_wddm_init_probe_start(a, s, c);
#endif
    return STATUS_SUCCESS;
}
#ifdef AGX_INIT_PROBE
static NTSTATUS agx_wddm_init_probe_start(AGX_ADAPTER *a, PULONG s, PULONG c)
{
    st = agx_bringup_init_probe(&a->bu);
    return STATUS_SUCCESS;
}
#endif /* AGX_INIT_PROBE */
EOF
cp "$tmp/bad1/core/agx_bringup.c" "$tmp/good/core/agx_bringup.c"

for bad in bad1 bad2; do
    if AGXKMD_ROOT="$tmp/$bad" AGXKMD_SHARED="$tmp/$bad/core" bash "$here/check_init_probe_gated.sh" >/dev/null 2>&1; then
        echo "check_init_probe_gated selftest: FAIL ($bad passed)"
        exit 1
    fi
done
if ! AGXKMD_ROOT="$tmp/good" AGXKMD_SHARED="$tmp/good/core" bash "$here/check_init_probe_gated.sh" >/dev/null 2>&1; then
    echo "check_init_probe_gated selftest: FAIL (a clean tree was refused)"
    exit 1
fi
if AGXKMD_ROOT="$tmp/missing" AGXKMD_SHARED="$tmp/missing/core" bash "$here/check_init_probe_gated.sh" >/dev/null 2>&1; then
    echo "check_init_probe_gated selftest: FAIL (a missing tree passed)"
    exit 1
fi
# the real tree must pass too
if ! bash "$here/check_init_probe_gated.sh" >/dev/null 2>&1; then
    echo "check_init_probe_gated selftest: FAIL (the real tree was refused)"
    exit 1
fi
echo "check_init_probe_gated selftest: ok"
