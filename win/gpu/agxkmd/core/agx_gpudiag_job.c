/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* DWMHANG.md Q4: the hung job and the GPU MMU fault behind a firmware type-4 restart of kind 3, as GPUDIAG lines. See agx_gpudiag_job.h. */
#include "agx_gpudiag_job.h"
#include "agx_fwring.h"
#include "agx_regs.h"
#include "../../agxumd/agx_submit_abi.h"

/* F:0x48c0c of armfw_g17x 3514.60.8 (DWMHANG.md Q2): per BIF requestor (status bits 16:9) the pipe flags F:0x6780 hands to F:0x9938: 1 = try pipes 0, 1, 2 in turn, 2 = pipe 0, 4 = pipe 1,
 * 8 = pipe 2 (pipe names INFERRED: fence 6's 3D-queue blame suggests 1 = 3D). One hex digit per requestor. */
static const char fw_req_pipes[257] =
    "1141122122444441114112212244444111411220224444411141122022444441"
    "1141122022444441114112202244444111411220224444411141122022444441"
    "1141022022444440114102202244444011888442222001100000000010220000"
    "1111111100000000888888441111000012222212000000001222221200000000";

unsigned agx_diag_req_pipes(uint32_t requestor)
{
    const char c = fw_req_pipes[requestor & 0xffu];

    return (unsigned)(c >= 'a' ? c - 'a' + 10 : c - '0');
}

static void fault_line(struct agx_dsink *s, const char *who, uint64_t sel, uint64_t st, uint64_t aw)
{
    struct agx_mmu_fault f;

    agx_diag_pre(s, who);
    agx_diag_kv(s, "d800", sel, 0);
    agx_diag_kv(s, "status", st, 16);
    agx_diag_kv(s, "addr_word", aw, 16);
    if (agx_mmu_fault_decode(st, aw, &f)) {
        agx_dsink_str(s, " fault ");
        agx_dsink_str(s, f.reason_str);
        agx_dsink_str(s, f.is_read ? " read" : " write");
        agx_diag_kv(s, "va", f.addr, 0);
        agx_diag_kd(s, "requestor", f.requestor);
        agx_diag_kv(s, "fw_pipes", agx_diag_req_pipes(f.requestor), 0);
        agx_diag_kd(s, "ctx", f.f22_17);
        agx_diag_kd(s, "level", f.level);
    } else {
        agx_dsink_str(s, " (no fault latched)");
    }
    agx_diag_nl(s);
}

int agx_diag_job_find(const struct agx_jobsnap *j, uint64_t va, unsigned *k)
{
    const unsigned n = j->next != 0 ? j->next : j->nseg;

    for (unsigned i = 0; i < n && i < AGX_JOBSNAP_EXT; i++)
        if (va >= j->ext_va[i] && va - j->ext_va[i] < j->ext_bytes[i]) {
            *k = i;
            return 1;
        }
    return 0;
}

static void range_kv(struct agx_dsink *s, const char *k, const agx_va_range *r)
{
    agx_dsink_str(s, " ");
    agx_dsink_str(s, k);
    agx_dsink_str(s, " ");
    agx_dsink_hex(s, r->va, 0);
    agx_dsink_str(s, "+");
    agx_dsink_hex(s, r->size, 0);
}

/* where a VA lies in the snapshot's extents: "in extent k (va+bytes) at +off", or the neighbours below and above */
static void where(struct agx_dsink *s, const struct agx_jobsnap *j, uint64_t va)
{
    const unsigned n = j->next != 0 ? j->next : j->nseg;
    unsigned k, lo = ~0u, hi = ~0u;

    if (agx_diag_job_find(j, va, &k)) {
        agx_diag_kd(s, "in_extent", k);
        agx_diag_kv(s, "ext_va", j->ext_va[k], 0);
        agx_diag_kv(s, "ext_bytes", j->ext_bytes[k], 0);
        agx_diag_kv(s, "off", va - j->ext_va[k], 0);
        return;
    }
    for (unsigned i = 0; i < n && i < AGX_JOBSNAP_EXT; i++) {
        if (j->ext_va[i] <= va && (lo == ~0u || j->ext_va[i] > j->ext_va[lo]))
            lo = i;
        if (j->ext_va[i] > va && (hi == ~0u || j->ext_va[i] < j->ext_va[hi]))
            hi = i;
    }
    agx_dsink_str(s, " NOT_MAPPED");
    if (lo != ~0u) {
        agx_diag_kv(s, "below", j->ext_va[lo], 0);
        agx_diag_kv(s, "below_end", j->ext_va[lo] + j->ext_bytes[lo], 0);
    }
    if (hi != ~0u)
        agx_diag_kv(s, "above", j->ext_va[hi], 0);
    if (n > AGX_JOBSNAP_EXT)
        agx_dsink_str(s, " (extent list cut: the answer covers the first 64 only)");
}

void agx_diag_hung_job(struct agx_dsink *s, struct agx_gpu *g)
{
    const struct agx_jobsnap *j;
    agx_cmd_render h;
    uint64_t fault_va = 0;
    _Bool have_fault = 0;

    if (s == NULL || g == NULL)
        return;
    j = &g->jsnap;
    /* 1. the MMU fault of a kind-3 restart, read the way the firmware (F:0x6780) and the kext (drain case 4, getFirstMMUFaultStatus) read it: d800 = the select of the packet's source word.
     * The plain read of agx_gpudiag.c sees whatever bank d800 last named (the firmware also writes d800 = 0x100 in its job setup, F:0x12439 area), which is why report #1 of 112 showed 0.
     * Written only when the device is latched by a hang (no job runs: the firmware writes d800 itself before each of its reads) and the packet says MMU fault; d800 is put back. */
    if (g->fw.res[AGX_FWRES_T2].va != NULL && agx_gpu_regs_ok(g)) {
        const uint32_t kind = agx_gpu_rec_u32(g, AGX_E730_RCV_KIND);
        const uint64_t src = (uint64_t)agx_gpu_rec_u32(g, AGX_E730_RCV_SELECT) | (uint64_t)agx_gpu_rec_u32(g, AGX_E730_RCV_SELECT + 4) << 32;

        if (kind == 3 && g->latch_hung) {
            agx_os *os = g->dev.os;
            const uint64_t base = g->dev.gfx_base, d800_was = agx_rd64(os, base + AGX_GFX_OFF_MMU_FAULT_SEL);
            uint64_t st, aw;
            struct agx_mmu_fault f;
            unsigned shown = 0;

            (void)agx_mmu_fault_read(&g->dev, src, &st, &aw);
            fault_line(s, "mmu fault (kind 3, select written):", agx_fwr_fault_select(src), st, aw);
            if (agx_mmu_fault_decode(st, aw, &f)) {
                fault_va = f.addr;
                have_fault = 1;
            }
            for (uint64_t bank = 0; bank < 16; bank++)       /* every bank: d800 = bank | sub << 18 (the select rule of agx_fwr_fault_select) */
                for (uint64_t sub = 0; sub < 4; sub++) {
                    const uint64_t sel = bank | sub << 18;

                    if (sel == agx_fwr_fault_select(src))
                        continue;
                    agx_wr64(os, base + AGX_GFX_OFF_MMU_FAULT_SEL, sel);
                    st = agx_rd64(os, base + AGX_GFX_OFF_MMU_FAULT_STAT);
                    aw = agx_rd64(os, base + AGX_GFX_OFF_MMU_FAULT_ADDR);
                    if ((st & 1u) == 0 || shown >= 8)
                        continue;
                    fault_line(s, "mmu fault bank scan:", sel, st, aw);
                    if (!have_fault && agx_mmu_fault_decode(st, aw, &f)) {
                        fault_va = f.addr;
                        have_fault = 1;
                    }
                    shown++;
                }
            agx_wr64(os, base + AGX_GFX_OFF_MMU_FAULT_SEL, d800_was);
            agx_diag_pre(s, "mmu fault bank scan:");
            agx_diag_kd(s, "other_banks_with_a_fault", shown);
            agx_diag_kv(s, "d800_restored", d800_was, 0);
            agx_diag_nl(s);
        }
    }
    /* 1b. F6V3.md Q1: the record agx_gpu_recover read at the firmware's stop, before its ack (the firmware's reset after the ack clears the live record, so 1. reads 0 once the
     * recovery ran). Read-only here. */
    if (g->fsnap.taken != 0) {
        const struct agx_faultsnap *f = &g->fsnap;
        struct agx_mmu_fault m;

        agx_diag_pre(s, "mmu fault snapshot (firmware stop, before the ack):");
        agx_diag_kd(s, "valid", f->valid);
        agx_diag_kd(s, "taken", f->taken);
        agx_diag_kd(s, "rec_cnt", f->rec_cnt);
        agx_diag_kd(s, "rec_cnt_now", g->fw.res[AGX_FWRES_T2].va != NULL ? (uint32_t)agx_gpu_rec_cnt(g) : 0u);
        agx_diag_kd(s, "job_n", f->job_n);
        agx_diag_kd(s, "ctx", f->ctx);
        agx_diag_kv(s, "src", f->src, 0);
        agx_diag_nl(s);
        if (f->valid) {
            fault_line(s, "mmu fault snapshot:", f->sel, f->st, f->aw);
            if (!have_fault && agx_mmu_fault_decode(f->st, f->aw, &m)) {
                fault_va = m.addr;
                have_fault = 1;
            }
            for (unsigned i = 0; i < f->nbank && i < AGX_FAULTSNAP_BANKS; i++) {
                fault_line(s, "mmu fault snapshot bank:", f->bsel[i], f->bst[i], f->baw[i]);
                if (!have_fault && agx_mmu_fault_decode(f->bst[i], f->baw[i], &m)) {
                    fault_va = m.addr;
                    have_fault = 1;
                }
            }
            if (f->blk_ok) {
                agx_diag_pre(s, "mmu fault snapshot fw block (t1[5]):");
                for (unsigned i = 0; i < AGX_FAULTSNAP_BLK_WORDS; i++) {
                    agx_dsink_str(s, " ");
                    agx_dsink_hex(s, f->blk[i], 8);
                }
                agx_diag_nl(s);
            }
        }
    }
    /* 2. the pass kicked last */
    agx_diag_pre(s, "job (last kicked pass):");
    if (!j->valid) {
        agx_dsink_str(s, " none since boot\n");
        return;
    }
    agx_abi_copy(&h, j->head, sizeof h);
    agx_diag_kd(s, "job_n", j->job_n);
    agx_diag_kd(s, "pass", j->pass);
    agx_diag_kd(s, "of", j->pass_count);
    range_kv(s, "stream", &h.vdm_stream);
    range_kv(s, "state", &h.state);
    range_kv(s, "shaders", &h.shaders);
    agx_diag_kd(s, "load", h.load_action);
    agx_diag_nl(s);
    agx_diag_pre(s, "job target:");
    agx_diag_kv(s, "va", h.color.va, 0);
    agx_diag_kv(s, "size", h.color.size_bytes, 0);
    agx_diag_kd(s, "w", h.color.width);
    agx_diag_kd(s, "h", h.color.height);
    agx_diag_kd(s, "pitch", h.color.pitch_bytes);
    agx_diag_kd(s, "fmt", h.color.format);
    agx_diag_kd(s, "layout", h.color.layout);
    agx_diag_kv(s, "flags", h.flags, 0);
    agx_diag_nl(s);
    {
        unsigned on_line = 0;

        agx_diag_pre(s, "job user addr:");
        for (unsigned i = 0; i < AGX_JOBSNAP_ADDR_WORDS; i++) {
            if (j->addr[i] == 0)
                continue;
            if (on_line == 6) {
                agx_diag_nl(s);
                agx_diag_pre(s, "job user addr:");
                on_line = 0;
            }
            agx_dsink_str(s, " +");
            agx_dsink_hex(s, j->addr_off[i], 0);
            agx_dsink_str(s, "=");
            agx_dsink_hex(s, j->addr[i], 0);
            on_line++;
        }
        agx_diag_nl(s);
    }
    {
        const unsigned n = j->next != 0 ? j->next : j->nseg;

        agx_diag_pre(s, j->next != 0 ? "job extents (process):" : "job extents (staged segments):");
        agx_diag_kd(s, "n", n);
        for (unsigned i = 0; i < n && i < AGX_JOBSNAP_EXT; i++) {
            if (i % 4 == 0 && i != 0) {
                agx_diag_nl(s);
                agx_diag_pre(s, "job extents:");
            }
            agx_dsink_str(s, " ");
            agx_dsink_hex(s, j->ext_va[i], 0);
            agx_dsink_str(s, "+");
            agx_dsink_hex(s, j->ext_bytes[i], 0);
        }
        agx_diag_nl(s);
    }
    if (have_fault) {
        agx_diag_pre(s, "job fault va:");
        agx_diag_kv(s, "va", fault_va, 0);
        where(s, j, fault_va);
        if (fault_va >= h.color.va && fault_va - h.color.va < h.color.size_bytes + 0x10000u)
            agx_dsink_str(s, " (the colour target or right behind it)");
        agx_diag_nl(s);
    }
}
