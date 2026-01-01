// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* rtc_probe: pushes DXIL (a container from dxilconv Convert, a bare program from ConvertInDriver, or DXC output) through the UMD's own runtime-compile module
 * (agxumd_rtc.c: key derivation from the signature + agx3c_compile = dxil-spirv -> NIR -> agx3c -> agx3enc), the way a pipeline creation does.
 *   rtc_probe vs|ps FILE...   (pixel target: B8G8R8A8_UNORM, the DWM format)
 * prints one line per file: OK with program properties, or the first failure.  Build: tools/dxbcfe/build-host.sh */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agxumd_rtc.h"

static uint8_t *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    long sz;

    if (!f) return NULL;
    fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET);
    b = malloc((size_t)sz);
    if (fread(b, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(b); return NULL; }
    fclose(f);
    *n = (size_t)sz;
    return b;
}

int main(int argc, char **argv)
{
    int i, bad = 0, vs;
    uint8_t mask[16] = { 0 };        /* RTC_MASKS=15,3: component masks of VS output registers 1,2 (what the DDI signature says); unset = unknown */
    const char *ms = getenv("RTC_MASKS");
    int use_mask = 0;
    agx_rtc *r = agx_rtc_create(NULL, NULL);

    if (argc < 3 || !r) { fprintf(stderr, "usage: rtc_probe vs|ps FILE...\n"); return 2; }
    vs = strcmp(argv[1], "vs") == 0;
    if (ms) { unsigned a = 0, c = 0; if (sscanf(ms, "%u,%u", &a, &c) >= 1) { mask[1] = (uint8_t)a; mask[2] = (uint8_t)c; use_mask = 1; } }
    printf("compiler linked: %d\n", agx_rtc_available());
    for (i = 2; i < argc; i++) {
        size_t n = 0;
        uint8_t *b = slurp(argv[i], &n);
        agx_rtc_key key;
        agx_rtc_pso pso;
        const agx_rtc_prog *prog = NULL;
        char why[400] = "";
        int rc;

        if (!b) { printf("%s: cannot read\n", argv[i]); bad++; continue; }
        memset(&pso, 0, sizeof pso);
        pso.num_rt = 1;
        pso.rtv_format[0] = 87;                           /* DXGI_FORMAT_B8G8R8A8_UNORM */
        rc = vs ? agx_rtc_vs_key_ex(b, n, NULL, 0, use_mask ? mask : NULL, &key, why, sizeof why) : agx_rtc_ps_key(&pso, &key, why, sizeof why);
        if (rc == 0)
            rc = agx_rtc_get(r, b, n, 0x1234 + (uint64_t)i, &key, &prog, why, sizeof why);
        if (rc == 0 && prog) {
            printf("%s: OK %s, %zu bytes of code, %u instructions, %u gprs\n", argv[i], vs ? "vs" : "ps", prog->code_size, prog->ninstr, prog->num_gprs);
        if (rc == 0 && prog && !vs) { unsigned k; for (k = 0; k < prog->nvarying; k++) printf("    varying slot %u location %u component %u\n", prog->varying[k].slot, prog->varying[k].location, prog->varying[k].component); }
        } else { printf("%s: FAIL %s\n", argv[i], why); bad++; }
        free(b);
    }
    agx_rtc_destroy(r);
    return bad ? 1 : 0;
}
