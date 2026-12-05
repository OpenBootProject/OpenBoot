/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* K3: see agx_gpuva.h. */
#include "agx_gpuva.h"
#include "agx_chan.h"

#define BANK_BITS 42
#define VA_LIMIT (1ull << BANK_BITS)
#define RESERVED_SPAN 0x80000000ull /* the first 2 GiB of range 6 */
#define ALIAS_SHIFT 0x1000000000ull /* AGX_RND_PG_ALIAS: 2^36 */

const char *agx_gpuva_why_str(enum agx_gpuva_why why)
{
    switch (why) {
    case AGX_GPUVA_OK: return "ok";
    case AGX_GPUVA_E_ARG: return "bad argument";
    case AGX_GPUVA_E_BANK1: return "range reaches bank 1 (the kernel half)";
    case AGX_GPUVA_E_RESERVED: return "range overlaps a driver-owned window";
    case AGX_GPUVA_E_VA_ALIGN: return "GPU VA not 16 KiB aligned";
    case AGX_GPUVA_E_LEN: return "pages are not a multiple of 4 (16 KiB)";
    case AGX_GPUVA_E_RUN: return "empty or wrapping run";
    case AGX_GPUVA_E_PFN_ALIGN: return "leaf not 16 KiB aligned in physical memory";
    case AGX_GPUVA_E_PFN_SPLIT: return "leaf pages not physically consecutive";
    case AGX_GPUVA_E_PA_RANGE: return "physical address at or above 2^42";
    case AGX_GPUVA_E_MAPPED: return "leaf already mapped";
    }
    return "?";
}

static void fail(struct agx_gpuva_res *res, enum agx_gpuva_why why, uint64_t leaf, uint64_t va)
{
    if (res != NULL) {
        res->why = why;
        res->leaf = leaf;
        res->bad_va = va;
    }
}

static _Bool overlaps(uint64_t va, uint64_t end, uint64_t lo)
{
    return va < lo + RESERVED_SPAN && end > lo;
}

_Bool agx_gpuva_range_ok(uint64_t va, uint64_t bytes, enum agx_gpuva_why *why)
{
    uint64_t end;
    const uint64_t r6 = AGX_KSM_GPU_R6_BASE;

    if (bytes == 0 || bytes > VA_LIMIT || va > VA_LIMIT - bytes) {
        if (why != NULL)
            *why = (bytes == 0) ? AGX_GPUVA_E_ARG : AGX_GPUVA_E_BANK1;
        return 0;
    }
    end = va + bytes;
    if (overlaps(va, end, r6) || overlaps(va, end, r6 - ALIAS_SHIFT) || overlaps(va, end, r6 + ALIAS_SHIFT) ||
        (va < AGX_KSM_VAWIN_BASE + AGX_KSM_VAWIN_BYTES && end > AGX_KSM_VAWIN_BASE)) { /* SECFIX1 F7: the KSM user window */
        if (why != NULL)
            *why = AGX_GPUVA_E_RESERVED;
        return 0;
    }
    return 1;
}

static _Bool leaf_valid(const struct agx_uat *u, uint64_t va)
{
    const unsigned top = (unsigned)(va >> 36 & 63), pd = (unsigned)(va >> 25 & 2047), pt = (unsigned)(va >> 14 & 2047);

    return u->leaf[0][top] != NULL && u->leaf[0][top][pd] != NULL && (u->leaf[0][top][pd][pt] & 1) != 0;
}

agx_status agx_gpuva_map(struct agx_uat *uat, uint64_t gpu_va, const struct agx_pfn_run *runs, unsigned nruns, enum agx_uat_class cls, struct agx_gpuva_res *res)
{
    uint64_t total = 0, leaves, prev = 0, j = 0;
    unsigned stretches = 0;
    enum agx_gpuva_why why = AGX_GPUVA_OK;

    if (res != NULL)
        *res = (struct agx_gpuva_res){0};
    if (uat == NULL || runs == NULL || nruns == 0 || (unsigned)cls >= AGX_UAT_CLASS_COUNT) {
        fail(res, AGX_GPUVA_E_ARG, 0, gpu_va);
        return AGX_EINVAL;
    }
    for (unsigned i = 0; i < nruns; i++) { /* every run on its own first: no wrap anywhere in the sums below */
        if (runs[i].pages == 0 || runs[i].pages > (1ull << 30) || runs[i].pfn > (1ull << 52) || total + runs[i].pages < total) {
            fail(res, AGX_GPUVA_E_RUN, 0, gpu_va);
            return AGX_EINVAL;
        }
        if (runs[i].pfn + runs[i].pages > (1ull << 30)) { /* physical address >= 2^42 */
            fail(res, AGX_GPUVA_E_PA_RANGE, 0, gpu_va);
            return AGX_EINVAL;
        }
        total += runs[i].pages;
        if (total > (1ull << 30))
            break;
    }
    if (gpu_va & (AGX_UAT_PAGE - 1)) {
        fail(res, AGX_GPUVA_E_VA_ALIGN, 0, gpu_va);
        return AGX_EINVAL;
    }
    if (total % AGX_GPUVA_LEAF_PAGES != 0) {
        fail(res, AGX_GPUVA_E_LEN, 0, gpu_va);
        return AGX_EINVAL;
    }
    if (total > (1ull << 30) || !agx_gpuva_range_ok(gpu_va, total * AGX_GPUVA_OS_PAGE, &why)) {
        fail(res, total > (1ull << 30) ? AGX_GPUVA_E_BANK1 : why, 0, gpu_va);
        return AGX_EINVAL;
    }
    leaves = total / AGX_GPUVA_LEAF_PAGES;
    /* the leaf walk: page j of the list is the page j of the range; leaf l = pages 4l .. 4l + 3 */
    for (unsigned i = 0; i < nruns; i++)
        for (uint64_t o = 0; o < runs[i].pages; o++, j++) {
            const uint64_t pfn = runs[i].pfn + o, l = j / AGX_GPUVA_LEAF_PAGES, lva = gpu_va + l * AGX_UAT_PAGE;

            if (j % AGX_GPUVA_LEAF_PAGES == 0) {
                if (pfn % AGX_GPUVA_LEAF_PAGES != 0) {
                    fail(res, AGX_GPUVA_E_PFN_ALIGN, l, lva);
                    return AGX_EINVAL;
                }
                if (leaf_valid(uat, lva)) {
                    fail(res, AGX_GPUVA_E_MAPPED, l, lva);
                    return AGX_EINVAL;
                }
            } else if (pfn != prev + 1) {
                fail(res, AGX_GPUVA_E_PFN_SPLIT, l, lva);
                return AGX_EINVAL;
            }
            prev = pfn;
        }
    /* the writes: the first page of every leaf gives its physical address (a leaf may span two runs that continue each other: the walk above proved it consecutive); leaves whose addresses
     * follow each other are mapped with one agx_uat_map call */
    {
        uint64_t l, start_l = 0, start_pa = 0, n = 0, o = 0;
        unsigned i = 0;

        for (l = 0; l <= leaves; l++) {
            uint64_t pa = 0;
            _Bool flush = l == leaves;

            if (!flush) {
                pa = (runs[i].pfn + o) * AGX_GPUVA_OS_PAGE;
                o += AGX_GPUVA_LEAF_PAGES;
                while (i < nruns && o >= runs[i].pages) {
                    o -= runs[i].pages;
                    i++;
                }
                if (n != 0 && pa == start_pa + n * AGX_UAT_PAGE) {
                    n++;
                    continue;
                }
                flush = n != 0;
            }
            if (flush && n != 0) {
                agx_status st = agx_uat_map(uat, gpu_va + start_l * AGX_UAT_PAGE, start_pa, n * AGX_UAT_PAGE, cls);

                if (st != AGX_OK) {
                    if (start_l != 0)
                        (void)agx_uat_unmap(uat, gpu_va, start_l * AGX_UAT_PAGE);
                    if (res != NULL) {
                        res->leaves = 0;
                        res->stretches = 0;
                    }
                    return st;
                }
                stretches++;
            }
            if (l < leaves) {
                start_l = l;
                start_pa = pa;
                n = 1;
            }
        }
    }
    if (res != NULL) {
        res->why = AGX_GPUVA_OK;
        res->leaves = leaves;
        res->stretches = stretches;
    }
    return AGX_OK;
}

agx_status agx_gpuva_unmap(struct agx_uat *uat, uint64_t gpu_va, uint64_t pages4k, struct agx_gpuva_res *res)
{
    enum agx_gpuva_why why = AGX_GPUVA_OK;
    agx_status st;

    if (res != NULL)
        *res = (struct agx_gpuva_res){0};
    if (uat == NULL || pages4k == 0) {
        fail(res, AGX_GPUVA_E_ARG, 0, gpu_va);
        return AGX_EINVAL;
    }
    if (gpu_va & (AGX_UAT_PAGE - 1)) {
        fail(res, AGX_GPUVA_E_VA_ALIGN, 0, gpu_va);
        return AGX_EINVAL;
    }
    if (pages4k % AGX_GPUVA_LEAF_PAGES != 0) {
        fail(res, AGX_GPUVA_E_LEN, 0, gpu_va);
        return AGX_EINVAL;
    }
    if (pages4k > (1ull << 30) || !agx_gpuva_range_ok(gpu_va, pages4k * AGX_GPUVA_OS_PAGE, &why)) {
        fail(res, pages4k > (1ull << 30) ? AGX_GPUVA_E_BANK1 : why, 0, gpu_va);
        return AGX_EINVAL;
    }
    st = agx_uat_unmap(uat, gpu_va, pages4k * AGX_GPUVA_OS_PAGE);
    if (st == AGX_OK && res != NULL)
        res->leaves = pages4k / AGX_GPUVA_LEAF_PAGES;
    return st;
}
