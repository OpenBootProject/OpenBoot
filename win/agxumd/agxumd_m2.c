// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_m2.c - see agxumd_m2.h */
#include "agxumd_m2.h"

/* 0.8 = 0x3f4ccccd, 0.5 = 0x3f000000, 1.0 = 0x3f800000: the words of the proven vertex buffer (tests/agxumd_host/data/s3_scenes.h s2_r6_both_own_vb) with the colours replaced by (0, 0.5, 1, 1) */
const uint32_t agx_m2_vb_words[36] = {
    0xbf4ccccd, 0xbf4ccccd, 0x3f000000, 0x3f800000,  0x00000000, 0x3f000000, 0x3f800000, 0x3f800000,  0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x3f4ccccd, 0xbf4ccccd, 0x3f000000, 0x3f800000,  0x00000000, 0x3f000000, 0x3f800000, 0x3f800000,  0x3f800000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x3f4ccccd, 0x3f000000, 0x3f800000,  0x00000000, 0x3f000000, 0x3f800000, 0x3f800000,  0x3f000000, 0x3f800000, 0x00000000, 0x00000000,
};

#include <string.h>

static uint32_t m2_rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

const unsigned char *agx_m2_restore_container(const void *prog, size_t *len)
{
    const unsigned char *pr = (const unsigned char *)prog;
    size_t k;
    uint32_t psize;

    if (!pr || !len || m2_rd32(pr + 8) != 0x4C495844u)    /* "DXIL" at +8 of a bare DxilProgramHeader */
        return NULL;
    psize = m2_rd32(pr + 4) * 4;
    for (k = 0; k < agx_m2_known_container_count; k++) {
        const unsigned char *c = agx_m2_known_containers[k];
        size_t cl = agx_m2_known_container_lens[k];
        uint32_t parts, i;

        if (cl < 32 || memcmp(c, "DXBC", 4) != 0)
            continue;
        parts = m2_rd32(c + 28);
        for (i = 0; i < parts && 32 + 4 * (size_t)i + 4 <= cl; i++) {
            uint32_t off = m2_rd32(c + 32 + 4 * i);

            if (off + 8ull <= cl && memcmp(c + off, "DXIL", 4) == 0 && m2_rd32(c + off + 4) == psize && off + 8ull + psize <= cl && memcmp(c + off + 8, pr, psize) == 0) {
                *len = cl;
                return c;
            }
        }
    }
    return NULL;
}
