// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* produce_aic and edk2_handoff_aic_base on the sanitized M5 Pro fixture (tests/dbg_host/fixtures/t6050_adt_min.bin): the derived vector and cluster
 * count equal the old 18 / 3 constants, and the producer's AIC lookup equals dl_aic_base (the uefi_launch.c fallback answers what the primary does).
 * Includes edk2_handoff.c to reach the static producer. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "edk2_handoff.c"

int boot_cpu_idx;
UINT32 read32(UINT64 a) { (void)a; return 0x800; }
UINT64 smp_get_mpidr(int i) { (void)i; return 0; }
UINT64 smp_get_release_addr(int i) { (void)i; return 0; }
UINT32 MmioRead32(UINTN a) { (void)a; return 0; }
UINT32 MmioWrite32(UINTN a, UINT32 v) { (void)a; return v; }
UINTN MicroSecondDelay(UINTN a) { return a; }

int main(int argc, char **argv)
{
    static UINT8 buf[1 << 20], out[4096];
    FILE *f;
    size_t n;
    ADT_NODE root;
    OPENBOOT_UEFI_HANDOFF core;
    OPENBOOT_AIC_EXTENSION *e = (void *)out;
    UINTN off = 0;
    UINT64 base = 0, size = 0;

    assert(argc == 2);
    f = fopen(argv[1], "rb");
    assert(f);
    n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    root = (ADT_NODE){buf, n, 0, 0};
    memset(&core, 0, sizeof core);
    assert(produce_aic(&root, &core, out, sizeof out, &off));
    assert(e->VectorCount == 18 && e->ClusterCount == 3);
    assert(edk2_handoff_aic_base(buf, n, &base, &size));
    assert(base == core.AicBase && size == core.AicSize);
    assert(!edk2_handoff_aic_base(NULL, 0, &base, NULL));
    assert(!edk2_handoff_aic_base(buf, 16, &base, NULL));
    printf("test_aic_producer: PASS (18 vectors, 3 clusters, base 0x%llx)\n", (unsigned long long)base);
    return 0;
}
