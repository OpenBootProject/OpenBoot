// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* m1b memory-model choice: the pure parts (core/agx_mmmodel.c: the three models, the root size, the paging-buffer log, the software table of the system paging process), their wiring to agx_ptxlat, and text guards of
 * the WDDM glue (wddm/agx_wddm.c, agx_wddm_aux.c, agx_os_wdm.c), which has no host build. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_mmmodel.h"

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

#define W "../../win/gpu/agxkmd/wddm/"

TEST(model_0_is_physical_with_no_caps_1_is_the_uat_shaped_three_levels_2_is_two_levels_with_a_resizable_root_and_others_are_refused) {
    struct agx_mm_model m;

    CHECK(agx_mm_model_get(0, &m));
    CHECK(!m.gpummu && m.levels == 0 && m.va_bits == 0);
    CHECK(agx_mm_model_get(1, &m));
    CHECK(m.gpummu && m.levels == 3 && m.va_bits == 42 && m.leaf64_bytes == 4096 && !m.root_resizable);
    /* 12 + 13 + 11 + 6 = 42: the UAT's bank-0 VA (VA[41:36] root, VA[35:25] PDE, one leaf = 32 MiB) */
    CHECK_EQ(12 + m.lv[0].index_bits + m.lv[1].index_bits + m.lv[2].index_bits, m.va_bits);
    CHECK(m.lv[0].index_bits == 13 && m.lv[1].index_bits == 11 && m.lv[2].index_bits == 6);
    CHECK(m.lv[0].size_bytes == 8192 * 8 && m.lv[1].size_bytes == 2048 * 8 && m.lv[2].size_bytes == 4096);
    CHECK(m.lv[0].segment_id == 1 && m.lv[0].paging_segment_id == 1); /* PagingProcessPageTableSegmentId = 1 */
    CHECK(agx_mm_model_get(2, &m));
    CHECK(m.gpummu && m.levels == 2 && m.root_resizable && m.va_bits == 42 && 12 + m.lv[0].index_bits + m.lv[1].index_bits == 42);
    CHECK(!agx_mm_model_get(3, &m) && m.model == 0 && !m.gpummu);
    /* a 64 KB-entry leaf table covers the same 32 MiB with 512 entries of 8 bytes = leaf64_bytes */
    agx_mm_model_get(1, &m);
    CHECK_EQ((1u << m.lv[0].index_bits) * 4096ull / 65536ull * 8, m.leaf64_bytes);
}

TEST(root_size_is_fixed_for_three_levels_and_follows_the_request_for_two) {
    struct agx_mm_model m;
    unsigned n = 0;

    agx_mm_model_get(1, &m);
    CHECK_EQ(agx_mm_root_size(&m, 123, &n), 4096u);
    CHECK_EQ(n, 64u);
    agx_mm_model_get(2, &m);
    CHECK_EQ(agx_mm_root_size(&m, 100, &n), 4096u); /* 800 bytes -> one CPU page */
    CHECK_EQ(n, 100u);
    CHECK_EQ(agx_mm_root_size(&m, 0, &n), (1u << 17) * 8);
    CHECK_EQ(n, 1u << 17);
    CHECK_EQ(agx_mm_root_size(&m, 1u << 20, &n), (1u << 17) * 8); /* clamped to what the VA bits can index */
    agx_mm_model_get(0, &m);
    CHECK_EQ(agx_mm_root_size(&m, 5, &n), 0u);
}

static fake_os f;

static struct agx_pb_rec upd_rec(unsigned n)
{
    return (struct agx_pb_rec){.op = 11, .level = 0, .num = n, .flags = 0x9, .use64k = 1, .initial = 1, .first_pte_va = 0x2000000, .pte_flags0 = 0x1, .pte_addr0 = 0x100200, .pte_flags_n = 0x1, .pte_addr_n = 0x100300};
}

TEST(paging_buffer_log_line_carries_every_field_of_the_hardware_run_spec_and_goes_to_the_plog_for_the_first_three) {
    struct agx_pblog l;
    struct agx_pb_rec r = upd_rec(16);

    fake_os_init(&f);
    agx_pblog_init(&l);
    CHECK(agx_pblog_emit(&f.os, &l, &r));
    CHECK(strncmp(f.last_log, "agxkmd: PB 11 UPDATE_PAGE_TABLE #1 ", 35) == 0);
    CHECK(strstr(f.last_log, "lvl=0 proc=usr mode=0 start=0 num=16 flags=0x9 (64k=1 rep=0 init=1 evict=0) va=0x2000000 tbl=0x0:0x0 e0=1:100200 eN=1:100300 p64=0") != NULL);
    struct agx_pb_rec t = {.op = 8, .seg_src = 1, .seg_dst = 2, .addr_src = 0x400000, .addr_dst = 0x800000, .size = 0x10000, .xflags = 3};
    CHECK(agx_pblog_emit(&f.os, &l, &t));
    CHECK(strstr(f.last_log, "agxkmd: PB 8 VIRTUAL_TRANSFER #1 mp=0 seg 1->2 src=0x400000 dst=0x800000 size=0x10000 off=0x0 fill=0x0 xf=0x3") != NULL);
}

TEST(paging_buffer_display_lines_are_never_capped_and_name_the_allocation) {
    struct agx_pblog l;
    struct agx_pb_rec r = upd_rec(1);
    unsigned n = 0;

    fake_os_init(&f);
    agx_pblog_init(&l);
    for (unsigned i = 0; i < 100; i++)
        (void)agx_pblog_emit(&f.os, &l, &r);   /* the cap of the type is used up */
    r.h = (void *)(uintptr_t)0x1234;
    for (unsigned i = 0; i < 10; i++) {
        agx_pblog_emit_disp(&f.os, &l, &r);
        n += strncmp(f.last_log, "agxkmd: PB-disp 11 UPDATE_PAGE_TABLE #", 38) == 0;
    }
    CHECK_EQ(n, 10u);
    CHECK(strstr(f.last_log, "#110 h=") != NULL);
    CHECK(strstr(f.last_log, "1234 mp=0 lvl=0 proc=usr") != NULL);
    struct agx_pb_rec t = {.op = 0, .seg_src = 1, .seg_dst = 0, .addr_src = 0x130000, .size = 0x1d80000, .h = (void *)(uintptr_t)0x55};
    agx_pblog_emit_disp(&f.os, &l, &t);
    CHECK(strstr(f.last_log, "PB-disp 0 TRANSFER #1 h=") != NULL);
    CHECK(strstr(f.last_log, "seg 1->0 src=0x130000 dst=0x0 size=0x1d80000") != NULL);
}

TEST(paging_buffer_log_is_rate_limited_first_64_per_type_then_counters_and_only_the_first_few_use_the_plog_prefix) {
    struct agx_pblog l;
    struct agx_pb_rec r = upd_rec(1), o = {.op = 12};
    unsigned logged = 0, plog = 0;

    fake_os_init(&f);
    agx_pblog_init(&l);
    for (unsigned i = 0; i < 100; i++) {
        if (agx_pblog_emit(&f.os, &l, &r)) {
            logged++;
            plog += strncmp(f.last_log, "agxkmd: PB", 10) == 0;
            if (i >= AGX_PBLOG_PLOG)
                CHECK(strncmp(f.last_log, "agxkmd-pb: PB", 13) == 0);
        }
    }
    CHECK_EQ(logged, AGX_PBLOG_FIRST);
    CHECK_EQ(plog, AGX_PBLOG_PLOG);
    CHECK_EQ(l.count[11], 100u);
    CHECK(agx_pblog_emit(&f.os, &l, &o)); /* another type has its own budget */
    CHECK_EQ(l.count[12], 1u);
    struct agx_pb_rec big = {.op = 99};
    CHECK(!agx_pblog_emit(&f.os, &l, &big)); /* an operation value beyond the table is counted, never logged */
    CHECK_EQ(l.other, 1u);
    agx_pblog_summary(&f.os, &l);
    CHECK(strstr(f.last_log, "operations >= 32 x1") != NULL);
    CHECK_STR(agx_pb_op_name(11), "UPDATE_PAGE_TABLE");
    CHECK_STR(agx_pb_op_name(25), "DISCARD_CONTENT2");
    CHECK_STR(agx_pb_op_name(26), "UNKNOWN");
}

static const struct agx_xl_seg seg1[1] = {{AGX_MM_SEG_GPU_BASE, 0x900000000ull, 0x10000000ull}};

/* M2-PREP 45: dxgkrnl hands the PageAddress of a segment entry as the offset inside the segment (0x70 = 0x70000); the software table must add the base like the user-process translation does */
TEST(software_table_accepts_a_segment_page_address_given_as_an_offset_inside_the_segment) {
    struct agx_swpt t;
    struct agx_xl_pte e = {.valid = 1, .segment = 1, .page_addr = 0x70};
    struct agx_xl_upd u = {.level = 0, .use64k = 1, .first_pte_va = 0x8000000, .num = 1, .e = &e};
    uint64_t pa;

    fake_os_init(&f);
    CHECK_EQ(agx_swpt_init(&t, &f.os, 1ull << 30, seg1, 1, 1), AGX_OK);
    CHECK_EQ(agx_swpt_update(&t, &u), AGX_OK);
    CHECK(agx_swpt_lookup(&t, 0x8000000, &pa) && pa == 0x900070000ull);
    CHECK(agx_swpt_lookup(&t, 0x800ffff, &pa) && pa == 0x90007ffffull);
}

TEST(software_table_takes_64kb_and_4kb_entries_resolves_the_segment_and_invalidates) {
    struct agx_swpt t;
    struct agx_xl_pte e[2] = {{.valid = 1, .segment = 1, .page_addr = (AGX_MM_SEG_GPU_BASE + 0x20000) >> 12}, {.valid = 1, .segment = 0, .page_addr = 0x5}};
    struct agx_xl_upd u = {.level = 0, .use64k = 1, .first_pte_va = 0x10000, .num = 1, .e = e};
    uint64_t pa;

    fake_os_init(&f);
    CHECK_EQ(agx_swpt_init(&t, &f.os, 1ull << 30, seg1, 1, 1), AGX_OK);
    CHECK_EQ(agx_swpt_update(&t, &u), AGX_OK);
    CHECK(agx_swpt_lookup(&t, 0x10000, &pa) && pa == 0x900020000ull);
    CHECK(agx_swpt_lookup(&t, 0x1ffff, &pa) && pa == 0x90002ffffull); /* 16 consecutive 4 KB entries */
    CHECK(!agx_swpt_lookup(&t, 0x20000, &pa));
    u = (struct agx_xl_upd){.level = 0, .use64k = 0, .first_pte_va = 0x30000, .num = 1, .e = &e[1]}; /* system memory, 4 KB */
    CHECK_EQ(agx_swpt_update(&t, &u), AGX_OK);
    CHECK(agx_swpt_lookup(&t, 0x30010, &pa) && pa == 0x5010);
    /* invalidate */
    struct agx_xl_pte inv = {0};
    u = (struct agx_xl_upd){.level = 0, .use64k = 1, .first_pte_va = 0x10000, .num = 1, .e = &inv};
    CHECK_EQ(agx_swpt_update(&t, &u), AGX_OK);
    CHECK(!agx_swpt_lookup(&t, 0x10000, &pa));
    /* refusals: no VA, a VA outside the 1 GiB, an address outside the segment; upper levels are only counted */
    u.first_pte_va = 0;
    CHECK_EQ(agx_swpt_update(&t, &u), AGX_EINVAL);
    u.first_pte_va = 1ull << 30;
    CHECK_EQ(agx_swpt_update(&t, &u), AGX_EINVAL);
    struct agx_xl_pte bad = {.valid = 1, .segment = 1, .page_addr = (AGX_MM_SEG_GPU_BASE + 0x20000000ull) >> 12};
    u = (struct agx_xl_upd){.level = 0, .use64k = 1, .first_pte_va = 0x10000, .num = 1, .e = &bad};
    CHECK_EQ(agx_swpt_update(&t, &u), AGX_EINVAL);
    u.level = 1;
    CHECK_EQ(agx_swpt_update(&t, &u), AGX_OK);
    CHECK(t.n_refused == 3);
    agx_swpt_free(&t);
    CHECK(t.pa == NULL);
}

TEST(ptxlat_wiring_a_user_process_update_with_the_models_segment_reaches_the_uat_as_four_leaves_per_64kb_entry) {
    /* the glue's conversion (DXGK_PTE -> agx_xl_pte, PageAddress as a PFN, segment 1 = the backing) followed by agx_xl_apply, with the descriptor numbers of model 1 */
    static struct agx_uat base, cu;
    static struct agx_xl_ctx xc;
    struct agx_xl_pte e[2] = {{.valid = 1, .segment = 1, .page_addr = (AGX_MM_SEG_GPU_BASE + 0x40000) >> 12}, {.valid = 1, .segment = 1, .page_addr = (AGX_MM_SEG_GPU_BASE + 0x50000) >> 12}};
    struct agx_xl_upd u = {.level = 0, .use64k = 1, .first_pte_va = 0x2000000, .num = 2, .e = e};
    struct agx_xl_res res;

    fake_os_init(&f);
    CHECK_EQ(agx_uat_init(&base, &f.os), AGX_OK);
    CHECK_EQ(agx_uat_ctx_init(&cu, &base, &f.os), AGX_OK);
    agx_xl_init(&xc, &cu, seg1, 1, 1);
    CHECK_EQ(agx_xl_apply(&xc, &u, &res), AGX_OK);
    CHECK_EQ(xc.n_ent64, 2u);
    CHECK_EQ(xc.n_map, 1u);
    CHECK_EQ(res.gpuva.leaves, 8u); /* 2 x 64 KB = 8 UAT leaves of 16 KiB */
    u.num = 2;
    e[0].valid = e[1].valid = 0;
    CHECK_EQ(agx_xl_apply(&xc, &u, &res), AGX_OK);
    CHECK(res.inv_bytes == 0x20000 && res.inv_va == 0x2000000); /* unmapping reports the span the glue turns into a TLBI */
}

/* ---- text guards of the glue ---------------------------------------------------------------------------------------------------- */
TEST(glue_registers_the_gpummu_ddis_unless_gpummuddis_is_0_and_answers_the_caps_per_model) {
    char *g = slurp(W "agx_wddm.c");

    CHECK(g != NULL);
    if (!g)
        return;
    const char *reg = strstr(g, "if (g_mm_registered) {"); /* 005: GpuMmuDdis (default 1) registers them for every MemModel */
    CHECK(strstr(g, "g_mm_registered = (prm.mem_model != 0 || prm.gpummu_ddis)") != NULL);
    CHECK(reg != NULL);
    CHECK(reg && strstr(reg, "init.DxgkDdiCreateProcess = AgxCk_CreateProcess;") != NULL && strstr(reg, "init.DxgkDdiGetRootPageTableSize") != NULL && strstr(reg, "init.DxgkDdiSetRootPageTable") != NULL);
    CHECK(strstr(g, "case DXGKQAITYPE_GPUMMUCAPS:") != NULL && strstr(g, "case DXGKQAITYPE_PAGETABLELEVELDESC:") != NULL && strstr(g, "case DXGKQAITYPE_PHYSICAL_MEMORY_CAPS:") != NULL && strstr(g, "case DXGKQAITYPE_PAGINGPROCESSGPUVASIZE:") != NULL);
    CHECK(strstr(g, "if (agx_wddm_gpummu_flag(a)) { /* m1b MemModel 1 / 2: GPU virtual addressing") != NULL && strstr(g, "VirtualAddressingSupported = 1") != NULL && strstr(g, "GpuMmuSupported = 1") != NULL);
    /* model 0 answers none of the GpuMmu types */
    CHECK(strstr(g, "if (!a->mm.gpummu) {\n            st = STATUS_NOT_SUPPORTED;") != NULL);
    CHECK(strstr(g, "agx_segdesc_make(&sd, backed, AGX_MM_SEG_GPU_BASE") != NULL && strstr(g, "seg.Flags.Value = sd.flags;") != NULL); /* m1e: the flags are built (and host-tested) in core/agx_segdesc.c: CpuVisible + Use64KBPages + LocalBudgetGroup */
    CHECK(strstr(g, "agx_wddm_seg_alloc(a)") != NULL && strstr(g, "MmAllocateContiguousMemorySpecifyCache") != NULL);
    CHECK(strstr(g, "ai->SupportedWriteSegmentSet = AGX_MM_SEG_SET") != NULL && strstr(g, "ai->Alignment = AGX_MM_PAGE64") != NULL);
    free(g);
}

TEST(glue_update_page_table_goes_through_ptxlat_for_users_and_the_software_table_for_the_system_process_and_logs_every_operation) {
    char *g = slurp(W "agx_wddm.c");

    CHECK(g != NULL);
    if (!g)
        return;
    CHECK(strstr(g, "agx_xl_apply(&p->xl, &xu, &res)") != NULL && strstr(g, "agx_swpt_update(&p->swpt, &xu)") != NULL);
    CHECK(strstr(g, "p->system ? (p->swpt_ok") != NULL);
    CHECK(strstr(g, "(void)agx_pblog_emit(&a->os.os, &a->pblog, &r);") != NULL);
    /* the log is written BEFORE the model-0 refusal and before the execution */
    const char *emit = strstr(g, "(void)agx_pblog_emit(");
    const char *ex = strstr(g, "agx_wddm_pb_update(a, (AGX_PROCESS *)pb->UpdatePageTable.hProcess");
    CHECK(emit && ex && emit < ex);
    CHECK(strstr(g, "agx_wddm_gpu_tlbi(a, p->bound_ctx, \"unmap / replace\")") != NULL);
    CHECK(strstr(g, "pb->Operation") != NULL && strstr(g, "case DXGK_OPERATION_VIRTUAL_TRANSFER:") != NULL && strstr(g, "case DXGK_OPERATION_FLUSH_TLB:") != NULL);
    CHECK(strstr(g, "SystemContext") != NULL && strstr(g, "no render instance") != NULL);
    CHECK(strstr(g, "agx_gpu_rctx_pool_set_limit(&a->rpool") != NULL && strstr(g, "agx_os_wdm_set_tlbi_mode(&a->os") != NULL);
    free(g);
}

TEST(tlbi_hook_uses_the_arm64_sys_intrinsic_with_aside1os_encoding_and_barriers_and_is_on_by_default_in_the_registry_defaults) {
    char *o = slurp(W "agx_os_wdm.c");
    char *a = slurp(W "agx_wddm_aux.c");
    char *i = slurp("../../win/gpu/agxkmd/agxkmd.inf");

    CHECK(o && a && i);
    if (o && a && i) {
        CHECK(strstr(o, "#define AGX_ARM64_TLBI_ASIDE1OS 0x40a") != NULL); /* op1 0, CRn 8, CRm 1, op2 2 */
        CHECK_EQ((0u << 11) | (8u << 7) | (1u << 3) | 2u, 0x40au);
        CHECK(strstr(o, "__sys(AGX_ARM64_TLBI_ASIDE1OS, (__int64)operand)") != NULL);
        CHECK(strstr(o, "__dsb(_ARM64_BARRIER_OSH);\n    __isb(_ARM64_BARRIER_SY);") != NULL); /* TLB.md: OS-scope completion of the OS-scope TLBI */
        CHECK(strstr(o, "w->os.tlbi_asid = NULL;") != NULL); /* the init default is off */
        CHECK(strstr(a, "p->tlbi_mode = 2;") != NULL && strstr(a, "p->max_render_ctx = AGX_WDDM_MAX_RENDER_CTX_DEFAULT;") != NULL && strstr(a, "p->mem_model = 0;") != NULL && strstr(a, "p->mem_seg_mib = 256;") != NULL);
        CHECK(strstr(i, "Parameters,MemModel,0x00010003,0") != NULL && strstr(i, "Parameters,TlbiMode,0x00010003,0") != NULL && strstr(i, "Parameters,MaxRenderCtx,0x00010003,31") != NULL && strstr(i, "Parameters,MemSegMiB,0x00010003,256") != NULL);
    }
    free(o);
    free(a);
    free(i);
}

TEST(logs_the_extended_buffer_keeps_pb_lines_out_of_the_80_record_page) {
    char *o = slurp(W "agx_os_wdm.c");
    char *h = slurp("../../win/gpu/agxkmd/sys/agxsys_ioctl.h");

    CHECK(o && h);
    if (o && h) {
        CHECK(strstr(o, "agx_xlog_append(text, len);") != NULL && strstr(o, "RtlCompareMemory(text, \"agxkmd-pb:\", 10)") != NULL);
        CHECK(strstr(h, "IOCTL_AGXSYS_GET_XLOG") != NULL && strstr(h, "0x802") != NULL);
    }
    free(o);
    free(h);
}

/* ---- agx-p1: hundreds of allocations per process (M2-PREP 61) ---- */
static unsigned vm_allocs, vm_frees;
static void *vm_alloc(void *ctx, size_t bytes) { (void)ctx; vm_allocs++; return malloc(bytes); }
static void vm_free(void *ctx, void *p, size_t bytes) { (void)ctx; (void)bytes; vm_frees++; free(p); }

TEST(a_process_with_four_hundred_allocations_keeps_every_extent_and_unbind_keeps_the_record_for_the_next_context) {
    static struct agx_uat base, cu;
    static struct agx_xl_ctx xc;
    static struct agx_vmap vm, snap;
    static const struct agx_vmap_alloc al = {vm_alloc, vm_free, NULL};
    const unsigned n = 400;

    fake_os_init(&f);
    CHECK_EQ(agx_uat_init(&base, &f.os), AGX_OK);
    CHECK_EQ(agx_uat_ctx_init(&cu, &base, &f.os), AGX_OK);
    agx_xl_init(&xc, &cu, seg1, 1, 1);
    agx_vmap_init_grow(&vm, &al);
    agx_vmap_init_grow(&snap, &al);
    xc.vm = &vm;
    for (unsigned i = 0; i < n; i++) { /* 64 KB each, next to each other in VA (the UMD's layout), every other 64 KB page of the segment in PA: no two merge */
        struct agx_xl_pte e = {.valid = 1, .segment = 1, .page_addr = (AGX_MM_SEG_GPU_BASE + 0x20000ull * i) >> 12};
        struct agx_xl_upd u = {.level = 0, .use64k = 1, .first_pte_va = 0x2000000 + 0x10000ull * i, .num = 1, .e = &e};
        struct agx_xl_res res;

        CHECK_EQ(agx_xl_apply(&xc, &u, &res), AGX_OK);
    }
    CHECK_EQ(vm.n, n);           /* the 128-entry table refused everything past 128 before */
    CHECK(vm.cap >= n && vm.cap <= AGX_VMAP_LIMIT);
    CHECK_EQ(vm.n_overflow, 0u);
    CHECK(agx_vmap_covers(&vm, 0x2000000, 0x10000ull * n));
    CHECK(vm_allocs <= 3);       /* doubling: 256, 512 */
    /* the submission thread's snapshot: n entries copied, its own array */
    CHECK_EQ(agx_vmap_copy(&snap, &vm), AGX_OK);
    CHECK(snap.n == n && snap.e != vm.e && memcmp(snap.e, vm.e, n * sizeof vm.e[0]) == 0);
    /* the slot is parked: the tables are cleared, the record stays for the process's next context */
    CHECK_EQ(agx_xl_unbind(&xc), 0u);
    CHECK_EQ(vm.n, n);
    CHECK_EQ(agx_vmap_replay(&vm, &cu, xc.cls, &(struct agx_gpuva_res){0}), AGX_OK); /* the leaves were really gone: mapping them again does not collide */
    /* a table without an allocator keeps the old fixed size */
    {
        static struct agx_vmap fx;

        agx_vmap_init(&fx);
        for (unsigned i = 0; i < AGX_VMAP_MAX; i++)
            CHECK_EQ(agx_vmap_add(&fx, 0x20000ull * i, 0x100000000ull + 0x30000ull * i, 0x10000), AGX_OK);
        CHECK_EQ(agx_vmap_add(&fx, 0x20000ull * AGX_VMAP_MAX, 0x1000, 0x1000), AGX_ENOMEM);
        CHECK_EQ(agx_vmap_copy(&fx, &vm), AGX_ENOMEM);
        CHECK_EQ(fx.n, 0u);
    }
    agx_vmap_fini(&vm);
    agx_vmap_fini(&snap);
    CHECK_EQ(vm_allocs, vm_frees);
}
