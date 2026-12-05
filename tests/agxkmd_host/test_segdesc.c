// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* m1e: the QAI 11 segment of the WDDM glue against the checks of dxgmms2 26100.9444 (core/agx_segdesc.c) and text guards of the m1e fixes in wddm/agx_wddm.c (no host build of the glue). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_segdesc.h"

#define GLUE "../../win/gpu/agxkmd/wddm/agx_wddm.c"

static char *slurp(const char *path)
{
    FILE *fp = fopen(path, "rb");
    char *buf;
    long n;

    if (!fp)
        return NULL;
    fseek(fp, 0, SEEK_END);
    n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    buf = malloc((size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, fp) == (size_t)n)
        buf[n] = 0;
    else {
        free(buf);
        buf = NULL;
    }
    fclose(fp);
    return buf;
}

TEST(the_backed_segment_passes_every_check_of_the_dxgmms2_validator_and_has_the_documented_flags) {
    struct agx_segdesc d;

    agx_segdesc_make(&d, 1, 0x1000000000ull, 256ull << 20, 0x900000000ull);
    CHECK_EQ(d.flags, 0x80804u); /* CpuVisible | Use64KBPages | LocalBudgetGroup */
    CHECK_EQ(d.cpu_pa, 0x900000000ull);
    CHECK_EQ(agx_segdesc_validate(&d, 1, 0), 0);
    CHECK_EQ(agx_segdesc_validate(&d, 1, 1), 0);
    CHECK((d.flags & AGX_SEGF_APERTURE) == 0);
}

TEST(an_unbacked_segment_is_not_cpu_visible_and_carries_no_cpu_address) {
    struct agx_segdesc d;

    agx_segdesc_make(&d, 0, 0x1000000000ull, 256ull << 20, 0x900000000ull);
    CHECK_EQ(d.flags, 0x80800u);
    CHECK_EQ(d.cpu_pa, 0);
    CHECK_EQ(agx_segdesc_validate(&d, 1, 0), 0);
}

TEST(the_validator_mirror_rejects_what_dxgmms2_rejects) {
    struct agx_segdesc d;

    agx_segdesc_make(&d, 1, 0x1000000000ull, 256ull << 20, 0x900000000ull);
    CHECK_EQ(agx_segdesc_validate(&d, 0, 0), AGX_SEGCHK_COUNT_ZERO);
    CHECK_EQ(agx_segdesc_validate(&d, 0x21, 0), AGX_SEGCHK_COUNT_MAX);
    d.size += 0x800;
    CHECK_EQ(agx_segdesc_validate(&d, 1, 0), AGX_SEGCHK_SIZE_ALIGN);
    agx_segdesc_make(&d, 1, 0x1000000000ull, 256ull << 20, 0);
    d.flags |= AGX_SEGF_AGP;
    CHECK_EQ(agx_segdesc_validate(&d, 1, 0), AGX_SEGCHK_FLAGS);
    agx_segdesc_make(&d, 1, 0x1000000000ull, 256ull << 20, 0);
    d.flags |= 0x400000u;
    CHECK_EQ(agx_segdesc_validate(&d, 1, 0), AGX_SEGCHK_FLAGS);
    agx_segdesc_make(&d, 1, 0x1000000000ull, 256ull << 20, 0);
    d.flags |= AGX_SEGF_PRESERVED_HIBERNATE; /* bit 8 without bit 7 */
    CHECK_EQ(agx_segdesc_validate(&d, 1, 0), AGX_SEGCHK_FLAGS);
    agx_segdesc_make(&d, 1, 0x1000000000ull, 256ull << 20, 0);
    d.flags |= AGX_SEGF_CPUHOSTAPERTURE; /* with CpuVisible */
    CHECK_EQ(agx_segdesc_validate(&d, 1, 0), AGX_SEGCHK_HOSTAPERTURE);
    agx_segdesc_make(&d, 1, 0x1000000000ull, 256ull << 20, 0);
    d.num_uefi = 2;
    CHECK_EQ(agx_segdesc_validate(&d, 1, 0), AGX_SEGCHK_UEFI_RANGES);
    agx_segdesc_make(&d, 1, 0x1000000000ull, 256ull << 20, 0);
    CHECK_EQ(agx_segdesc_validate(&d, 1, 2), AGX_SEGCHK_PAGING_ID); /* count 1 < PagingBufferSegmentId 2 */
}

TEST(the_dma_pool_check_refuses_a_non_aperture_segment_set_and_accepts_system_memory_and_an_aperture) {
    struct agx_segdesc d[2];

    agx_segdesc_make(&d[0], 1, 0x1000000000ull, 256ull << 20, 0x900000000ull);
    CHECK_EQ(agx_segdesc_dmaset_check(d, 1, 0), 0);                    /* PagingBufferSegmentId 0: contiguous system memory */
    CHECK_EQ(agx_segdesc_dmaset_check(d, 1, 1), AGX_SEGCHK_DMAPOOL);   /* the old default: segment 1 is a memory segment, VidMmInitDmaPool line 0x838 */
    CHECK_EQ(agx_segdesc_dmaset_check(d, 1, 2), AGX_SEGCHK_DMAPOOL);   /* outside the mask */
    d[1] = d[0];
    d[1].flags = AGX_SEGF_APERTURE | AGX_SEGF_USE64KBPAGES;
    CHECK_EQ(agx_segdesc_dmaset_check(d, 2, 2), 0);                    /* an aperture segment would pass */
}

TEST(glue_text_qai15_answers_the_fdo_handle_node_record_is_74_bytes_and_the_gpummu_flag_has_one_source) {
    char *src = slurp(GLUE);
    const char *q15, *node;

    CHECK(src != NULL);
    if (!src)
        return;
    q15 = strstr(src, "case DXGKQAITYPE_PHYSICALADAPTERCAPS:");
    CHECK(q15 != NULL);
    CHECK(q15 && strstr(q15, "pc.DxgkPhysicalAdapterHandle = (HANDLE)a->dxgk.DeviceHandle;") != NULL);
    CHECK(q15 && strstr(q15, "pc.Flags.GpuMmuSupported = agx_wddm_gpummu_flag(a);") != NULL);
    CHECK(strstr(src, "C_ASSERT(AGX_NODEMETADATA_DXGKRNL_BYTES == 0x4a);") != NULL);
    node = strstr(src, "static NTSTATUS AgxDdiGetNodeMetadata");
    CHECK(node != NULL);
    CHECK(node && strstr(node, "RtlCopyMemory(pGetNodeMetadata, &md, AGX_NODEMETADATA_DXGKRNL_BYTES);") != NULL);
    CHECK(node && strstr(node, "RtlZeroMemory(pGetNodeMetadata") == NULL);
    CHECK(strstr(src, "MemoryManagementCaps.GpuMmuSupported = 1;") != NULL);
    CHECK(strstr(src, "if (agx_wddm_gpummu_flag(a)) {") != NULL);
    free(src);
}

TEST(registry_defaults_answer_type_15_and_keep_the_paging_buffer_out_of_the_memory_segment) {
    char *aux = slurp("../../win/gpu/agxkmd/wddm/agx_wddm_aux.c");
    char *inf = slurp("../../win/gpu/agxkmd/agxkmd.inf");

    CHECK(aux != NULL && inf != NULL);
    if (aux && inf) {
        CHECK(strstr(aux, "p->qai_mode = 1;") != NULL);
        CHECK(strstr(aux, "p->paging_seg_id = 0;") != NULL);
        CHECK(strstr(inf, "HKR,Parameters,QaiMode,0x00010003,1") != NULL);
        CHECK(strstr(inf, "HKR,Parameters,PagingSegmentId,0x00010003,0") != NULL);
    }
    free(aux);
    free(inf);
}
