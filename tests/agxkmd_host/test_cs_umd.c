// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The UMD's compute launch builder (win/gpu/agxumd/agxumd_cs.c) against the KMD's proven kernel-job encoders (core/agx_chan.c): same CDM stream, same state block, same constant-program line. */
#include <string.h>
#include "agx_test.h"
#include "agx_vendor_data.h"
#include "agx_chan.h"
#include "../../win/gpu/agxumd/agxumd_cs.h"

#define CSVA 0x10020000000ull

static void fill_code(uint8_t *c, size_t n) { for (size_t i = 0; i < n; i++) c[i] = (uint8_t)(i * 7 + 3); }

static void one(unsigned nslots, uint32_t tgmem, uint32_t frame, const uint32_t groups[3], const uint32_t local[3])
{
    static uint8_t img[AGX_CS_BYTES], ref[AGX_CS_BYTES];
    uint8_t code[76];
    agx_cs_desc d;
    struct agx_ktab_cfg cfg;
    size_t blen = 0;
    uint32_t thr[3];
    unsigned nb = nslots < 2 ? 2 : nslots;

    fill_code(code, sizeof code);
    memset(&d, 0, sizeof d);
    d.cs_va = CSVA; d.code = code; d.code_size = sizeof code; d.nslots = nslots; d.tgmem_bytes = tgmem; d.frame_words = frame;
    memcpy(d.groups, groups, 12); memcpy(d.local, local, 12);
    for (unsigned k = 0; k < nslots; k++) d.slot[k] = 0x7000000000ull + 0x10000ull * k;
    CHECK_EQ(agx_cs_build(&d, img, NULL), AGX_CS_OK);

    memset(ref, 0, sizeof ref);
    memset(&cfg, 0, sizeof cfg);
    cfg.nbuf = (uint16_t)nb; cfg.tgmem = tgmem; cfg.tgslot = tgmem != 0; cfg.frame = (uint16_t)frame;
    CHECK_EQ(agx_cdm_build_launch_at(ref, CSVA, code, sizeof code, AGX_CSB_USC, AGX_CSB_CODE), AGX_OK);
    for (unsigned i = 0; i < 3; i++) thr[i] = groups[i] * local[i];
    CHECK_EQ(agx_cdm_set_dims_ex(ref, thr, local, 0), AGX_OK);
    CHECK_EQ(agx_esl_tab_block_ex(ref + AGX_CSB_USC, 0x600, &blen, CSVA + AGX_CSB_CODE, sizeof code, CSVA + AGX_CSB_TABLE, &cfg, 0, 0), AGX_OK);
    CHECK_MEM(img, ref, 48);                                   /* the CDM stream */
    CHECK_MEM(img + AGX_CSB_USC, ref + AGX_CSB_USC, blen);     /* the state block */
    CHECK_EQ(img[AGX_CSB_USC + blen], 0);                      /* nothing past its end */
    CHECK_MEM(img + AGX_CSB_CODE, ref + AGX_CSB_CODE, sizeof code);
    for (unsigned i = 0; i < nb; i++) {                        /* the pointer table */
        uint64_t v;
        memcpy(&v, img + AGX_CSB_TABLE + 8 * i, 8);
        CHECK_EQ(v, i < nslots ? d.slot[i] : 0);
    }
}

#if AGX_VENDOR_DATA /* needs the vendor kernels and state blocks, not in the public tree */
TEST(cs_umd_matches_the_kernel_job_encoders)
{
    const uint32_t g1[3] = {1, 1, 1}, g4[3] = {4, 1, 1}, l64[3] = {64, 1, 1}, l1[3] = {1, 1, 1}, l256[3] = {256, 1, 1};

    one(2, 0, 0, g1, l64);
    one(2, 0, 0, g4, l64);
    one(1, 0, 0, g4, l64);          /* a one-slot kernel gets the two-qword form */
    one(3, 0, 0, g4, l256);         /* an odd count of qwords: the last load takes 2 dwords */
    one(4, 0, 0, g1, l1);
    one(5, 2048, 0, g4, l64);       /* threadgroup memory: the extra zero qword and the SPECLM word */
    one(8, 33 * 64, 0x44, g4, l64); /* eight slots + tg slot, a stack frame, the SPECLM carry */
}
#endif

TEST(cs_umd_refusals)
{
    static uint8_t img[AGX_CS_BYTES];
    uint8_t code[8] = {0x0e, 0, 0, 0, 0, 0, 0, 0};
    agx_cs_desc d;

    memset(&d, 0, sizeof d);
    d.cs_va = CSVA; d.code = code; d.code_size = 8; d.nslots = 2;
    for (unsigned i = 0; i < 3; i++) d.groups[i] = d.local[i] = 1;
    CHECK_EQ(agx_cs_build(&d, img, NULL), AGX_CS_OK);
    d.cs_va = CSVA + 0x1000; CHECK_EQ(agx_cs_build(&d, img, NULL), AGX_CS_E_VA); d.cs_va = CSVA;
    d.cs_va = 0x4000000000ull >> 1; CHECK_EQ(agx_cs_build(&d, img, NULL), AGX_CS_E_VA); d.cs_va = CSVA;
    d.code_size = 6; CHECK_EQ(agx_cs_build(&d, img, NULL), AGX_CS_E_CODE); d.code_size = 8;
    d.local[0] = d.local[1] = 4; d.groups[1] = 2;                                             /* a 4 x 4 group, 2 groups in Y: word 0 bit 19, counts 4 x 8 (captured c_d2_* shape) */
    CHECK_EQ(agx_cs_build(&d, img, NULL), AGX_CS_OK);
    CHECK_EQ(img[0] | img[1] << 8 | img[2] << 16 | (uint32_t)img[3] << 24, 0x00080000u);
    CHECK_EQ(img[16] | img[17] << 8, 4u); CHECK_EQ(img[20] | img[21] << 8, 8u); CHECK_EQ(img[28], 4u); CHECK_EQ(img[32], 4u);
    d.local[0] = d.local[1] = 1; d.groups[1] = 1;
    d.local[0] = 2048; CHECK_EQ(agx_cs_build(&d, img, NULL), AGX_CS_E_DIMS); d.local[0] = 1;
    d.nslots = 9; CHECK_EQ(agx_cs_build(&d, img, NULL), AGX_CS_E_SLOTS); d.nslots = 2;
    d.tgmem_bytes = 40000; CHECK_EQ(agx_cs_build(&d, img, NULL), AGX_CS_E_SLOTS);
}

TEST(cs_umd_root_constants_and_record)
{
    static uint8_t img[AGX_CS_BYTES];
    uint8_t code[8] = {0x0e, 0, 0, 0, 0, 0, 0, 0};
    agx_cs_desc d;
    agx_cmd_compute rec;
    uint64_t v;
    uint32_t w;

    memset(&d, 0, sizeof d);
    d.cs_va = CSVA; d.code = code; d.code_size = 8; d.nslots = 2;
    for (unsigned i = 0; i < 3; i++) d.groups[i] = d.local[i] = 1;
    d.groups[0] = 3; d.local[0] = 64;
    d.slot[0] = 0x7000010000ull;
    d.cbv_words[1] = 2; d.cbv_data[1][0] = 0x11223344u; d.cbv_data[1][1] = 9;
    CHECK_EQ(agx_cs_build(&d, img, &rec), AGX_CS_OK);
    memcpy(&v, img + AGX_CSB_TABLE + 8, 8);
    CHECK_EQ(v, CSVA + AGX_CSB_CBV_POOL + AGX_CSB_CBV_BYTES);   /* slot 1 = the pool entry of slot 1 */
    memcpy(&w, img + AGX_CSB_CBV_POOL + AGX_CSB_CBV_BYTES, 4);
    CHECK_EQ(w, 0x11223344u);
    CHECK_EQ(rec.cs.va, CSVA); CHECK_EQ(rec.cs.size, AGX_CS_BYTES);
    CHECK_EQ(rec.groups[0], 3); CHECK_EQ(rec.local[0], 64); CHECK_EQ(rec.hdr.type, AGX_CMD_COMPUTE);
}
