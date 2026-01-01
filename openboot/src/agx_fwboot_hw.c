/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See agx_fwboot_hw.h. */
#include "agx_fwboot_hw.h"
#include "agx_fwboot.h"
#include "agx_adt_power.h"
#include "agx_regs.h"
#include "agx_rplfile.h"
#include "openboot_uefi_storage.h"
#include "openboot_usb_handover.h"
#include "agx_dvfs.h"
#include "adt.h"
#include "exception.h"
#include "malloc.h"
#include "pmgr.h"
#include "memory.h"
#include "string.h"
#include "utils.h"
#include "vsprintf.h"

#ifndef AGX_POOL_EXTRA_MB
#define AGX_POOL_EXTRA_MB 0u /* batch 3, gate 21: AGX_POOL_EXTRA_MB=<n> adds n MiB to the EL2 GPU pool for a bigger tiler heap (knob PM_BLOCKS, 512 KiB per block) */
#endif
#define AGXFW_UMA_BIG_BYTES ((AGX_KSM_UMA_BLOCKS > 8u || (AGX_UMA_RING)) ? AGX_KSM_UMAL_LIST_BYTES + 0x100000u : 0u) /* the analysis notes (not published): the longer page list of a big / ring pool and the UAT tables of its mappings */
#define AGXFW_POOL_BYTES (0x1000000u + (AGX_KSM_UMA_BLOCKS - 1u) * AGX_KSM_UMA_BLOCK_BYTES + AGX_KSM_BIG_BYTES + (AGX_POOL_EXTRA_MB) * 0x100000u + AGXFW_UMA_BIG_BYTES) /* AGX_UMA_BLOCKS > 1 adds its extra blocks. Base: 16 MiB: the 4 MiB UMA block plus twice AGX_FWBOOT_POOL_MIN: the init buffers, the UAT tables and the RTKit buffers of one boot */
/* AGX_FW_SNAPSHOT=1 (Task E, the task notes C10, Q2): the DRAM extents of the two firmware images, from the build (openboot/Makefile AGX_FW0_SNAP_PA / _BYTES, AGX_FW1_SNAP_PA / _BYTES).
 * Default 0 = no snapshot, and the second boot says so. The copy buffers come from the heap once and are never freed (they must outlive every stop). */
#ifndef AGX_FW_SNAPSHOT
#define AGX_FW_SNAPSHOT 0
#endif
#ifndef AGX_FW0_SNAP_PA
#define AGX_FW0_SNAP_PA 0ull
#endif
#ifndef AGX_FW0_SNAP_BYTES
#define AGX_FW0_SNAP_BYTES 0ull
#endif
#ifndef AGX_FW1_SNAP_PA
#define AGX_FW1_SNAP_PA 0ull
#endif
#ifndef AGX_FW1_SNAP_BYTES
#define AGX_FW1_SNAP_BYTES 0ull
#endif
#define AGXFW_LOG_BYTES  0x10000u
#define AGXFW_BUDGET_US  5000000u  /* the ladder's waits end after 5 s; a firmware that answers does so within milliseconds */

/* `agxfw render 11`: the files of the carrier stick, through the FAT32 volume the OpenBoot USB host stack mounted (the same read path the RAM media loader uses,
 * el2_obmedia.c). Nothing of the stack is a build flag: it runs in every image (main.c openboot_usb_start); the volume is there once the stick is up. */
int agx_rplfile_size(const char *path, uint64_t *size)
{
    struct openboot_uefi_volume *vol = usb_raw_boot_volume();
    int dir = 0;

    if (vol == NULL)
        return -2;
    return openboot_uefi_volume_stat(vol, path, size, &dir) == 0 && !dir ? 0 : -1;
}

int agx_rplfile_read(const char *path, uint64_t off, void *dst, uint32_t n)
{
    struct openboot_uefi_volume *vol = usb_raw_boot_volume();

    return vol == NULL ? -1 : openboot_uefi_volume_read_file(vol, path, off, dst, n);
}

/* The state, the log and the pool come from the heap on first use: the image's .bss span has no room for them (link check). */
static struct agx_fwboot *statep;
static char *agxfw_log;
static void *agxfw_pool;
#define state (*statep)

static bool hw_alloc(void)
{
    if (statep != NULL)
        return true;
    agxfw_pool = memalign(SZ_16K, AGXFW_POOL_BYTES);
    agxfw_log = malloc(AGXFW_LOG_BYTES);
    statep = malloc(sizeof *statep);
    if (agxfw_pool == NULL || agxfw_log == NULL || statep == NULL || !mmu_el2_readable((u64)agxfw_pool)) {
        statep = NULL; /* nothing is freed: a boot without heap is over anyway */
        return false;
    }
    memset(statep, 0, sizeof *statep);
    agxfw_log[0] = 0;
    return true;
}

/* One guarded access. A synchronous abort is a skipped instruction (GUARD_SKIP); an SError the access raised is taken here, inside the
 * guard, on one of the two nops of the unmask window (the tso_h2a.c / cpuscan.c idiom), not later at a DAIF restore with the guard
 * off, where it would reset the machine. Either one shows as a change of exc_count: 1 = fault or SError. */
static int hw_access(uint64_t pa, uint32_t width, uint64_t *val, bool wr)
{
    enum exc_guard_t saved = exc_guard;
    int before;

    exc_guard = GUARD_SKIP | GUARD_SILENT;
    before = exc_count;
    if (!wr)
        *val = width == 8 ? read64(pa) : read32(pa);
    else if (width == 8)
        write64(pa, *val);
    else
        write32(pa, (u32)*val);
    sysop("dsb sy");
    asm volatile("msr daifclr, #4\n\tisb\n\tnop\n\tnop\n\tmsr daifset, #4" : : : "memory");
    exc_guard = saved;
    return exc_count != before ? 1 : 0;
}

static int hw_rd(void *ctx, uint64_t pa, uint32_t width, uint64_t *val)
{
    UNUSED(ctx);
    return hw_access(pa, width, val, false);
}

static int hw_wr(void *ctx, uint64_t pa, uint32_t width, uint64_t val)
{
    UNUSED(ctx);
    return hw_access(pa, width, &val, true);
}

static uint64_t hw_now(void *ctx)
{
    UNUSED(ctx);
    return get_ticks() / (mrs(CNTFRQ_EL0) / 1000000);
}

/* EL2 runs on an identity map: a PA is its own pointer once every 4 KiB page of the span translates (the carve-outs are kept in the
 * map only under AGX_EXT=1, tz_map.c) */
static void *hw_map(void *ctx, uint64_t pa, size_t bytes)
{
    UNUSED(ctx);
    if (pa == 0 || bytes == 0)
        return NULL;
    for (u64 a = pa & ~0xfffULL; a < pa + bytes; a += 0x1000)
        if (!mmu_el2_readable(a))
            return NULL;
    return (void *)pa;
}

static void hw_line(void *ctx, const char *text)
{
    UNUSED(ctx);
    printf("%s", text); /* the console is the run's EL2 log */
}

static const struct agx_el2_io hw_io = {NULL, hw_rd, hw_wr, hw_now, hw_map, vsnprintf, hw_line};

static bool sgx_u64(int node, const char *name, u64 *v)
{
    u32 len = 0;
    const void *p = adt_getprop(adt, node, name, &len);

    if (p == NULL || len != sizeof *v)
        return false;
    memcpy(v, p, sizeof *v);
    return true;
}


/* gate 9c: `agxfw pwrsrc`, read only. The run-time sources the kext's power block reads that are not constants: the leakage fuse words
 * (AcceleratorX::populateChipLeakageData kext: physical page 0x2388374000 words +0x198 and +0x19c for chip 0x18, table
 * ids_vdd_gpu_info kext entries 0..3) and the /arm-io/sgx tunables the populate* / setupConfig functions look up (absent =
 * the kext default, which power-block-fields.tsv uses). Nothing is written; a word that is not EL2-readable or faults is printed as such. */
static const char *const pwrsrc_props[] = {
    "gpu-num-perf-states", "perf-state-count", "gpu-perf-base-pstate", "gpu-power-sample-period", "gpu-pwr-sample-period-aic-clks",
    "gpu-pwr-perf-scale0", "gpu-pwr-perf-scale1", "gpu-pwr-perf-scale2", "gpu-pwr-perf-scale3", "gpu-pwr-perf-scale4", "gpu-pwr-calc-static",
    "gpu-pwr-calc-coeff4", "gpu-fast-die0-target", "gpu-fast-die0-sensor-mask", "gpu-fast-die0-sensor-mask64", "gpu-sochot-temp",
    "gpu-device-max-power", "gpu-pwr-filter-time-constant", "gpu-power-zone-target-0", "gpu-avg-power-target-filter-tc", "gpu-se-tgt",
    "gpu-se-filter-time-constant", "gpu-ppm-filter-time-constant-ms", "gpu-perf-tgt-utilization", "gpu-perf-filter-time-constant",
    "gpu-perf-boost-min-util", "gpu-fa-timer-0", "gpu-fa-step-0", "gpu-perf-mrc-period", "gpu-idle-off-delay-ms", "gpu-core-count",
    "active-mcc-bit-vector", "perf-states", "perf-states1", "perf-states-sram", "afr-perf-states", "cs-perf-states",
};

static int pwrsrc(char *text, size_t cap, u64 *log_addr, u64 *log_len)
{
    static char *out;
    enum { OUT_BYTES = 0x3800 };
    const u64 fuse = 0x2388374000ULL;
    int sgx = adt ? adt_path_offset(adt, "/arm-io/sgx") : -1;
    size_t n = 0;
    u32 w198 = 0, w19c = 0;
    bool ok198 = false, ok19c = false;
    unsigned present = 0;

    if (out == NULL)
        out = malloc(OUT_BYTES);
    if (out == NULL) {
        snprintf(text, cap, "agxfw pwrsrc: no heap, nothing read");
        return -1;
    }
    for (u32 i = 0; i < 2; i++) {
        u64 v = 0, pa = fuse + (i ? 0x19c : 0x198);
        int rc = mmu_el2_readable(pa & ~0xfffULL) ? hw_access(pa, 4, &v, false) : 2;

        n += snprintf(out + n, OUT_BYTES - n, "agxfw pwrsrc: fuse 0x%llx = ", (unsigned long long)pa);
        if (rc == 0) {
            n += snprintf(out + n, OUT_BYTES - n, "%08x\n", (u32)v);
            if (i) { w19c = (u32)v; ok19c = true; } else { w198 = (u32)v; ok198 = true; }
        } else {
            n += snprintf(out + n, OUT_BYTES - n, "%s\n", rc == 2 ? "not EL2-readable (unmapped)" : "access fault");
        }
    }
    if (ok198) { /* chip 0x18 rows of ids_vdd_gpu_info: rows 0 and 3 use +0x198 only, rows 1 and 2 add +0x19c; the kext stores ids*2 as float */
        u32 base = (w198 >> 8) & 0x3fff, ext = ok19c ? (((w19c & 0xf) << 10) | ((w198 >> 22) & 0x3ff)) : 0;

        n += snprintf(out + n, OUT_BYTES - n, "agxfw pwrsrc: leakage ids rows 0,3 = %u; rows 1,2 = %u%s; temp-ish (w19c>>4 & 0xfff)/2 = %u.%u\n", base, ext,
                      ok19c ? "" : " (needs +0x19c)", ok19c ? ((w19c >> 4) & 0xfff) / 2 : 0, ok19c ? (((w19c >> 4) & 0xfff) & 1) * 5 : 0);
    }
    for (unsigned i = 0; i < sizeof pwrsrc_props / sizeof pwrsrc_props[0]; i++) {
        u32 len = 0;
        const u32 *p = sgx >= 0 ? adt_getprop(adt, sgx, pwrsrc_props[i], &len) : NULL;

        if (p == NULL) {
            n += snprintf(out + n, OUT_BYTES - n, "agxfw pwrsrc: sgx %s: absent\n", pwrsrc_props[i]);
            continue;
        }
        present++;
        n += snprintf(out + n, OUT_BYTES - n, "agxfw pwrsrc: sgx %s: len %u%s", pwrsrc_props[i], len, len >= 4 ? " first" : "");
        bool full = !strcmp(pwrsrc_props[i], "afr-perf-states") || !strcmp(pwrsrc_props[i], "cs-perf-states") || !strcmp(pwrsrc_props[i], "perf-states");

        for (u32 w = 0; w < (full ? 64u : 4u) && 4 * (w + 1) <= len; w++) /* the three tables in full: Table D8 inputs */
            n += snprintf(out + n, OUT_BYTES - n, " %08x", p[w]);
        n += snprintf(out + n, OUT_BYTES - n, "\n");
    }
    *log_addr = (u64)out;
    *log_len = n;
    snprintf(text, cap, "agxfw pwrsrc: fuse words %s, %u of %u sgx props present (read only)", ok198 && ok19c ? "read" : "NOT read", present,
             (unsigned)(sizeof pwrsrc_props / sizeof pwrsrc_props[0]));
    return 0;
}

/* the inputs from the live ADT (never constants for the DRAM regions); the GPU window is /arm-io/sgx reg[0] as agx_regs.h has it */
static const char *inputs(struct agx_gpu_in *in)
{
    int sgx = adt ? adt_path_offset(adt, "/arm-io/sgx") : -1;

    memset(in, 0, sizeof *in);
    if (sgx < 0)
        return "/arm-io/sgx not in the ADT";
    if (!sgx_u64(sgx, "gfx-handoff-base", &in->handoff_pa) || !sgx_u64(sgx, "gfx-handoff-size", &in->handoff_size))
        return "gfx-handoff base/size not in the ADT";
    if (!sgx_u64(sgx, "gfx-shared-l2-region-base", &in->shl2_pa) || !sgx_u64(sgx, "gfx-shared-l2-region-size", &in->shl2_size))
        return "gfx-shared-l2-region base/size not in the ADT";
    (void)sgx_u64(sgx, "gfx-shared-region-base", &in->fwroot_pa); /* read-back only */
    in->gfx_base = AGX_GFX_WIN_BASE;
    in->gfx_len = AGX_GFX_WIN_LEN;
    in->asc_base = AGX_GFX_WIN_BASE + AGX_OFF_ASC_GFX;
    in->regwin_fwva = AGX_MM_REGWIN_BASE; /* bring-up input: first fit of gart record 10 (INFERRED) */
    in->rtkit_buf_flags = 0x3;            /* bring-up input: kext flags 0x3 for an RTKit endpoint buffer (expected, HWQ-A18) */
    in->shl2_write_ok = 1;                /* bring-up input: H1B-MEM2 read the page all zero */
    in->pio_regions = 1;                  /* run gpu-real-m1h: the resident image dereferences region 0x1f's fwva */
    in->init_magic = AGX_INIT_MAGIC_3514_60; /* the resident image is RTKit 3514.60.8 (crashlog Cver, run gpu-real-m1d) */
    in->budget_us = AGXFW_BUDGET_US;
#if AGX_FW_SNAPSHOT
    {
        static void *snap_buf[2];
        const u64 pa[2] = {AGX_FW0_SNAP_PA, AGX_FW1_SNAP_PA}, n[2] = {AGX_FW0_SNAP_BYTES, AGX_FW1_SNAP_BYTES};

        for (unsigned i = 0; i < 2; i++) {
            if (n[i] == 0 || pa[i] == 0)
                continue;
            if (snap_buf[i] == NULL)
                snap_buf[i] = memalign(64, n[i]);
            in->fw_snap_pa[i] = pa[i];
            in->fw_snap_bytes[i] = snap_buf[i] ? n[i] : 0; /* no heap: no snapshot, and the boot says so */
            in->fw_snap_buf[i] = snap_buf[i];
        }
    }
#endif
    return NULL;
}

/* Task E READOUT, group D: what the ADT PMGR device table says about the GFX devices and every parent up the chain, and each PS word it names, read guarded (pmgr_dev_describe is read only; a faulting
 * read prints `fault` and ends the group). Printed after the plain stat and after a failed restart. The PMGR registers are always powered, so this group does not depend on the GFX domain. */
static void pmgr_forensics(void)
{
    static const u16 ids[] = {362, 360, 359, 614, 615, 616, 657};
    u16 seen[24];
    unsigned nseen = 0;

    for (unsigned i = 0; i < sizeof ids / sizeof ids[0]; i++) {
        u16 todo[8];
        unsigned nt = 0;

        todo[nt++] = ids[i];
        while (nt) {
            struct pmgr_desc d;
            u16 id = todo[--nt];
            bool dup = false;
            int rc;
            char raw[2 * 48 + 1];

            for (unsigned k = 0; k < nseen; k++)
                dup |= seen[k] == id;
            if (id == 0 || dup || nseen >= 24)
                continue;
            seen[nseen++] = id;
            rc = pmgr_dev_describe(id, &d);
            if (rc != 0) {
                agx_log(&state.os.os, "agxfw stat ext pmgr dev %u: %s\n", id, rc == -2 ? "pmgr table not initialised" : "not in the ADT device table");
                continue;
            }
            for (unsigned k = 0; k < d.raw_len; k++) {
                static const char hex[] = "0123456789abcdef";

                raw[2 * k] = hex[d.raw[k] >> 4];
                raw[2 * k + 1] = hex[d.raw[k] & 15];
            }
            raw[2 * d.raw_len] = 0;
            agx_log(&state.os.os, "agxfw stat ext pmgr dev %u %s: flags 0x%x%s parents %u %u ps_addr 0x%lx record %s\n", id, d.name, d.flags, (d.flags & 0x10) ? " (virtual, no PS word)" : "", d.parent[0],
                    d.parent[1], (unsigned long)d.ps_addr, raw);
            if (d.ps_addr) {
                u64 v = 0;

                if (hw_access(d.ps_addr, 4, &v, false)) {
                    agx_log(&state.os.os, "agxfw stat ext pmgr dev %u %s 0x%lx fault\n", id, d.name, (unsigned long)d.ps_addr);
                    return;
                }
                agx_log(&state.os.os, "agxfw stat ext pmgr dev %u %s PS 0x%lx = 0x%08x\n", id, d.name, (unsigned long)d.ps_addr, (u32)v);
            }
            for (int k = 1; k >= 0; k--)
                if (nt < 8 && d.parent[k])
                    todo[nt++] = d.parent[k];
        }
    }
}

bool agx_fwboot_attempted(void)
{
    return statep != NULL && state.attempted;
}

int agx_fwboot_cmd(u32 sub, u64 arg, u64 arg2, char *text, size_t cap, u64 *log_addr, u64 *log_len)
{
    struct agx_gpu_in in;
    const char *why;
    size_t from;
    int rc = 0;
    bool restart = false;
    char restart_note[240];

    restart_note[0] = 0;
    *log_addr = 0;
    *log_len = 0;
    if (!hw_alloc()) {
        snprintf(text, cap, "agxfw: refused: no heap for the %u MiB pool, nothing read or written", AGXFW_POOL_BYTES >> 20);
        return -1;
    }
    from = state.os.log_len;
    *log_addr = (u64)agxfw_log;
    if (sub == AGXFW_DUMP) {
        /* read-only words of EL2-readable memory, into a text of its own behind the log buffer's end (never mixed into the log) */
        static char *dump; /* heap, like the state: no new .bss in this image */
        enum { DUMP_BYTES = 0x3800 };
        const u32 *p = (arg & 3) || arg2 < 1 || arg2 > 0x1000 ? NULL : hw_map(NULL, arg, arg2);
        size_t n = 0;

        if (dump == NULL)
            dump = malloc(DUMP_BYTES);
        if (p == NULL || dump == NULL) {
            snprintf(text, cap, "agxfw dump: 0x%lx+0x%lx refused (unaligned, over 0x1000 bytes or not EL2-readable), nothing read", arg, arg2);
            return -1;
        }
        for (u64 o = 0; o < arg2 && n + 96 < DUMP_BYTES; o += 32) {
            n += snprintf(dump + n, DUMP_BYTES - n, "agxfw dump 0x%lx:", arg + o);
            for (u64 w = o; w < o + 32 && w < arg2; w += 4)
                n += snprintf(dump + n, DUMP_BYTES - n, " %08x", p[w / 4]);
            n += snprintf(dump + n, DUMP_BYTES - n, "\n");
        }
        *log_addr = (u64)dump;
        *log_len = n;
        snprintf(text, cap, "agxfw dump: 0x%lx+0x%lx", arg, arg2);
        return 0;
    }
    if (sub == AGXFW_PWRSRC)
        return pwrsrc(text, cap, log_addr, log_len);
    if (sub == AGXFW_LOG) {
        *log_len = state.os.log == agxfw_log ? state.os.log_len : 0;
        snprintf(text, cap, "agxfw log: %lu bytes, %u lines, %u dropped", (unsigned long)*log_len, state.os.log_lines,
                 state.os.log_dropped);
        return 0;
    }
    if (sub == AGXFW_POLL) {
        if (arg < 1 || arg > 10000) {
            snprintf(text, cap, "agxfw poll: <ms> is 1..10000, nothing touched");
            return -1;
        }
        if (agx_fwboot_poll(&state, (u32)arg) != 0) {
            snprintf(text, cap, "agxfw poll: no firmware is ready (run `agxfw boot` first), nothing touched");
            return -1;
        }
        goto out;
    }
    if (sub == AGXFW_DVFS) {
        /* `agxfw dvfs 0`: read-out; `agxfw dvfs 1 <p>`: state p through the power block (agx_fwboot_dvfs) */
        int drc = agx_fwboot_dvfs(&state, (u32)arg, (u32)arg2);

        *log_addr = (u64)agxfw_log + from;
        *log_len = state.os.log_len - from;
        snprintf(text, cap, "agxfw dvfs: %s", drc == 0 ? (arg == 1 ? "cap written" : arg == 9 ? "force armed" : "read out") : drc < 0 ? "no firmware ready" : "refused");
        return drc == 0 ? 0 : -1;
    }
    if (sub == AGXFW_GPUON) {
        int grc = agx_fwboot_gpuon(&state, (u32)arg);

        *log_addr = (u64)agxfw_log + from;
        *log_len = state.os.log_len - from;
        snprintf(text, cap, "agxfw gpuon: %s", grc == 0 ? "perf state reached" : grc < 0 ? "no firmware ready" : "NOT reached");
        return grc == 0 ? 0 : -1;
    }
    if (sub == AGXFW_KICK) {
        int krc = agx_fwboot_kick(&state, (u32)arg, (u32)arg2, 1000);

        *log_addr = (u64)agxfw_log + from;
        *log_len = state.os.log_len - from;
        snprintf(text, cap, "agxfw kick: %s", krc == 0 ? "COMPLETED" : krc < 0 ? "no firmware ready" : "NOT completed");
        return krc == 0 ? 0 : -1;
    }
    if (sub == AGXFW_RECOVER) {
        /* `agxfw recover [level]`: GPU recovery without a reboot, see agx_fwboot_recover */
        int rrc = agx_fwboot_recover(&state, (u32)arg, arg2 ? (u32)arg2 : 3000);

        *log_addr = (u64)agxfw_log + from;
        *log_len = state.os.log_len - from;
        snprintf(text, cap, "agxfw recover: %s", rrc == 0 ? "handshake COMPLETE" : rrc < 0 ? "no firmware ready" : "NOT completed");
        return rrc == 0 ? 0 : -1;
    }
    if (sub == AGXFW_RENDER) {
        /* `agxfw render <ctl> <arg>` (gate 10, agx_fwboot_render): each action waits up to 3 s */
        int rrc = agx_fwboot_render(&state, (u32)arg, arg2, 3000);

        if (rrc < 0) {
            snprintf(text, cap, "agxfw render: no firmware is ready (run `agxfw boot 78` and `agxfw dmring` first), nothing touched");
            return -1;
        }
        *log_addr = (u64)agxfw_log + from;
        *log_len = state.os.log_len - from;
        snprintf(text, cap, "agxfw render 0x%lx: %s", arg, rrc == 0 ? "OK" : "NOT completed");
        return rrc == 0 ? 0 : -1;
    }
    if (sub == AGXFW_KERN) {
        /* M3C-23: the op-semantics batch, `agxfw kern <first> [<count>]`; each job waits up to 3 s (the whole command needs the monitor's -t above the table size times that) */
        int krc = agx_fwboot_kern(&state, (u32)arg, (u32)arg2, arg >= 170 ? 4500 : 1500); /* 170.. = gate 9 clock meters: long jobs */

        if (krc < 0) {
            snprintf(text, cap, "agxfw kern: no firmware is ready (run `agxfw boot 78` and `agxfw dmring` first), nothing touched");
            return -1;
        }
        *log_addr = (u64)agxfw_log + from;
        *log_len = state.os.log_len - from;
        snprintf(text, cap, "agxfw kern %lu %lu: %s", arg, arg2, krc == 0 ? "chain COMPLETE" : "chain STOPPED");
        return krc == 0 ? 0 : -1;
    }
    if (sub == AGXFW_DEVCTL || sub == AGXFW_DMRING || sub == AGXFW_NOP) {
        /* the work-submission stages (WORK-SUBMISSION-RE.md 6): dmring = Stage A, nop = Stage B (after a completed dmring) */
        const char *name = sub == AGXFW_DEVCTL ? "devctl" : sub == AGXFW_DMRING ? "dmring" : "nop";
        int drc = sub == AGXFW_DEVCTL ? agx_fwboot_devctl(&state, (u32)arg, 3000) :
                  sub == AGXFW_DMRING ? agx_fwboot_dmring(&state, 3000, (u32)arg) : agx_fwboot_nop(&state, 3000, (u32)arg);

        if (drc < 0) {
            snprintf(text, cap, "agxfw %s: no firmware is ready (run `agxfw boot` first; dmring/nop need the 3514.60 image), nothing touched",
                     name);
            return -1;
        }
        *log_addr = (u64)agxfw_log + from;
        *log_len = state.os.log_len - from;
        snprintf(text, cap, "agxfw %s 0x%lx: %s", name, arg, drc == 0 ? "COMPLETED" : "NOT completed");
        return drc == 0 ? 0 : -1;
    }
    if (sub == AGXFW_STOP || sub == AGXFW_RESTART) {
        /* `agxfw stop [mode] [force]` / `agxfw restart <word> [mode]` (Task E, agx_fwboot_stop): the steps print one verdict line each into the log; a restart goes on to the
         * boot below only after a clean stop, and keeps the log so that the stop's lines stay in front of the boot's */
        char sum[240];
        u32 mode = sub == AGXFW_STOP ? (u32)arg : (u32)arg2;
        int src;

        sum[0] = 0;
        src = agx_fwboot_stop(&state, mode, sub == AGXFW_STOP && arg2 != 0, sum, sizeof sum);
        if (src != 0 || sub == AGXFW_STOP) {
            *log_addr = (u64)agxfw_log + (from > state.os.log_len ? 0 : from);
            *log_len = state.os.log_len - (from > state.os.log_len ? 0 : from);
            if (sum[0] == 0)
                snprintf(sum, sizeof sum, "agxfw stop: nothing to stop (no boot attempt in this boot), nothing touched");
            snprintf(text, cap, "%s%s", sub == AGXFW_RESTART ? "agxfw restart: NOT restarted: " : "", sum);
            return src == 0 ? 0 : -1;
        }
        snprintf(restart_note, sizeof restart_note, "%s", sum + sizeof "agxfw stop: " - 1);
        state.rk.keep_log = 1;
        restart = true;
        sub = AGXFW_BOOT;
        arg2 = 0;
    }
    if (sub != AGXFW_BOOT && sub != AGXFW_STAT) {
        snprintf(text, cap, "agxfw: unknown sub-command, nothing touched");
        return -1;
    }
    if ((why = inputs(&in)) != NULL) {
        snprintf(text, cap, "agxfw: refused: %s, nothing read or written", why);
        return -1;
    }
    if (sub == AGXFW_STAT) {
        if (agx_fwboot_stat_only(&state, &hw_io, &in, agxfw_pool, (u64)agxfw_pool, AGXFW_POOL_BYTES, agxfw_log, AGXFW_LOG_BYTES) != 0 ||
            agx_fwboot_stat(&state) != 0) {
            snprintf(text, cap, "agxfw stat: refused by the EL2 host, nothing read");
            return -1;
        }
        (void)agx_fwboot_stat_ext(&state); /* additive lines `agxfw stat ext ...` after the plain ones */
        pmgr_forensics();
        from = state.attempted ? from : 0; /* a stat before any boot starts a fresh log */
        goto out;
    }
    if (state.attempted) {
        snprintf(text, cap, "agxfw boot: refused: one attempt per boot (the firmware may be live); reset first");
        return -1;
    }
    /* The boot word's bits are decoded by the core's agx_gpu_in_from_word (agx_gpu.c, shared with the Windows driver; the bit comments and the gates cited there). The monitor's part is
     * the live ADT reads: a property counts as valid only with the sizes the old inline decode checked. Nothing of the word is decoded here any more. */
    {
        struct agx_gpu_adt_power ap;

        agx_adt_power_read(adt, &ap); /* agx_adt_power.c: the same reads this block did inline, moved so that a host test can call them */
        agx_gpu_in_from_word(&in, arg, &ap);
    }
    rc = agx_fwboot_boot(&state, &hw_io, &in, agxfw_pool, (u64)agxfw_pool, AGXFW_POOL_BYTES, agxfw_log, AGXFW_LOG_BYTES);
    if (!restart)
        from = 0; /* a plain boot starts a fresh log; a restart kept the stop's lines in front */
    if (rc < 0) {
        snprintf(text, cap, "agxfw boot: refused by the EL2 host (pool or inputs), nothing read or written");
        return -1;
    }
    (void)agx_fwboot_stat(&state); /* the state block belongs to the boot's answer, ready or not */
    if (!state.g.ready && state.g.bu.stop != NULL && (strcmp(state.g.bu.stop, "agx_power_on") == 0 || strstr(state.g.bu.stop, "agx_rtkit_boot") != NULL))
        pmgr_forensics(); /* a failed restart: the ADT device table of the GFX devices and their parents once (the ASC / PMGR words come from the boot itself) */
out:
    if (from > state.os.log_len)
        from = 0;
    *log_addr = (u64)agxfw_log + from;
    *log_len = state.os.log_len - from;
    if (sub == AGXFW_BOOT && restart)
        snprintf(text, cap, "agxfw restart: %s; boot %s (stop %s, status %d, reached %d)%s; %u log lines, %u dropped", restart_note, state.g.ready ? "READY" : "STOP",
                 state.g.bu.stop ? state.g.bu.stop : "-", (int)state.st, (int)state.g.bu.reached, state.os.fault ? ", access fault" : "", state.os.log_lines, state.os.log_dropped);
    else if (sub == AGXFW_BOOT)
        snprintf(text, cap, "agxfw boot: %s (stop %s, status %d, reached %d)%s; %u log lines, %u dropped", state.g.ready ? "READY" : "STOP",
                 state.g.bu.stop ? state.g.bu.stop : "-", (int)state.st, (int)state.g.bu.reached, state.os.fault ? ", access fault" : "",
                 state.os.log_lines, state.os.log_dropped);
    else
        snprintf(text, cap, "agxfw %s: done; ready %u, %u log lines, %u dropped", sub == AGXFW_POLL ? "poll" : "stat",
                 (unsigned)state.g.ready, state.os.log_lines, state.os.log_dropped);
    return sub == AGXFW_BOOT && !state.g.ready ? -1 : 0;
}
