/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* S1 bring-up of the internal disk (design 4, S0 -> S1). Before the launch only: nothing here runs on the guest path and EL2 prints
 * nothing after the jump. The probe reads registers, nvme_init is the unchanged proven sequence, Identify NS (CNS 0) and READ are the
 * only commands sent after it. The Identify NS page stays in EL2 memory for the mediator. */

#include "adt.h"
#include "cpuperf_hooks.h"
#include "dbg/dbg_main.h"
#include "exception.h"
#include "lifeline.h"
#include "malloc.h"
#include "memory.h"
#include "nvme.h"
#include "nvme_derive.h"
#include "nvme_gpt.h"
#include "nvme_s1.h"
#include "nvme_med_guard.h"
#include "nvme_window_cfg.h"
#include "sart.h"
#include "string.h"
#include "utils.h"
#include <stdarg.h>
#include <vsprintf.h>

extern u8 _vectors_start[];

#define NVME_S1_BOOT_STATUS    0x1300
#define NVME_S1_BOOT_STATUS_OK NVME_S1_BOOT_STATUS_OK_VALUE
#define NVME_S1_NSID           1

static struct nvme_status st;
static u8 *idns_page;
static u32 s1_nn; /* active namespaces by Identify Controller NN and an NSID 2 probe (nvme_s1_nn, nvme_nn_decide); 0 = not read or not read */
static bool bringup_done;
static u64 s1_bak_first, s1_bak_last; /* the backup array and header LBAs of the GPT S1 read; 0 when it read no good backup */
static struct gpt_view *s1_view; /* kept for the mediator's window check (nvme_s1_gpt_window) */
static struct gpt_raw *s1_raw;   /* the 11 raw GPT blocks; kept for `monitor nvme gpt-hex` and the write classifier */

/* EL2 writes, the debug core reads: seq is odd while a record changes (nvme_s1.h). */
static void st_begin(void)
{
    __atomic_store_n(&st.seq, st.seq + 1, __ATOMIC_RELAXED);
    /* a release store does not order the later field stores after it: the fence does (as el2_vcpu_regs_write) */
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static void st_end(void)
{
    __atomic_store_n(&st.seq, st.seq + 1, __ATOMIC_RELEASE);
}

bool nvme_probe_read(struct nvme_probe *p)
{
    int path[8];
    u64 r0, r3, r9;

    memset(p, 0, sizeof(*p));
    int node = adt_path_offset_trace(adt, "/arm-io/ans", path);
    if (node < 0 || adt_get_reg(adt, path, "reg", 0, &r0, NULL) < 0 || adt_get_reg(adt, path, "reg", 3, &r3, NULL) < 0 ||
        adt_get_reg(adt, path, "reg", 9, &r9, NULL) < 0)
        return false;

    p->boot9 = read32(r9 + NVME_S1_BOOT_STATUS);
    p->boot3 = read32(r3 + NVME_S1_BOOT_STATUS);
    p->cpuctl = read32(r0 + 0x44);
    p->cc = read32(r9 + 0x14);
    p->csts = read32(r9 + 0x1c);
    p->lsq = read32(r9 + 0x24908);
    p->r13c8 = read32(r9 + 0x13c8);

    /* sart_init only reads; sart_free would write the unprotected entries, so the device is released with free */
    sart_dev_t *sart = sart_init("/arm-io/sart-ans");
    if (!sart)
        return true;
    for (int i = 0; i < 16; i++) {
        u8 flags;
        void *paddr;
        size_t size;

        sart_read_entry(sart, i, &flags, &paddr, &size);
        if (!flags)
            continue;
        p->sart[i][0] = (u32)((u64)paddr >> 12);
        p->sart[i][1] = (u32)(size >> 12);
    }
    free(sart);
    return true;
}

static void print_probe(const struct nvme_probe *p)
{
    printf(NVME_S1_PROBE_FMT, p->boot9, p->boot3, p->cpuctl, p->cc, p->csts, p->lsq, p->r13c8);
    for (u32 i = 0; i < 16; i++)
        printf(NVME_S1_SART_FMT, i, p->sart[i][0], p->sart[i][1]);
}

#if defined(NVME_S1_HALT) || defined(NVME_MED) || defined(ANS_NATIVE)
static void dead(u32 why)
{
    st_begin();
    st.state = NVME_S1_DEAD;
    st.dead = why;
    st_end();
    printf(NVME_S1_DEAD_FMT, nvme_s1_dead_name(why));
}

struct s1_reader {
    u32 block;
    u8 *bounce; /* 4 KiB, 4 KiB aligned: nvme_read reads one LBA into it */
};

static int s1_read(void *context, u64 offset, void *buffer, size_t size)
{
    struct s1_reader *r = context;
    u8 *out = buffer;

    while (size) {
        u64 off = offset % r->block;
        u64 chunk = r->block - off;

        if (chunk > size)
            chunk = size;
        if (offset / r->block >= st.nsze || !nvme_read(NVME_S1_NSID, offset / r->block, r->bounce))
            return -1;
        memcpy(out, r->bounce + off, chunk);
        out += chunk;
        offset += chunk;
        size -= chunk;
    }
    return 0;
}

static u32 ld32(const u8 *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24;
}

static u64 ld64(const u8 *p)
{
    return (u64)ld32(p) | (u64)ld32(p + 4) << 32;
}

/* Identify NS (NVMe 1.4 figure 245): NSZE 0, NCAP 8, NLBAF 25, FLBAS 26, NOIOB 46, NGUID 104, EUI64 120, LBAF 128 (LBADS bits 23:16). */
static bool idns_parse(const u8 *pg)
{
    u32 fmt = pg[26] & 0xf, lbads = (ld32(pg + 128 + 4 * fmt) >> 16) & 0xff;

    if (lbads != 9 && lbads != 12)
        return false;
    st_begin();
    st.idns_ok = 1;
    st.nsze = ld64(pg);
    st.ncap = ld64(pg + 8);
    st.nlbaf = pg[25];
    st.flbas = pg[26];
    st.lbads = lbads;
    st.noiob = pg[46] | pg[47] << 8;
    memcpy(st.nguid, pg + 104, 16);
    memcpy(st.eui64, pg + 120, 8);
    st_end();
    return true;
}

static void print_idns(void)
{
    printf(NVME_S1_IDNS_FMT, st.nsze, st.ncap, st.lbads, st.nlbaf, st.flbas, nvme_s1_be64(st.nguid), nvme_s1_be64(st.nguid + 8),
           nvme_s1_be64(st.eui64), st.noiob);
}

/* Read-only: the GPT is read through the bounce buffer, the lines go to the console (all of them) and the record (the first lines). */
static void gpt_check(void)
{
    struct s1_reader rd = {.block = 1u << st.lbads};
    u32 scratch_len = GPT_MAX_ENTRIES * 128 + 4096; /* the 16 KiB array buffer and one LBA (nvme_gpt.h) */
    struct gpt_view *v = malloc(sizeof(*v));
    u8 *scratch = memalign(SZ_4K, scratch_len);
    char line[NVME_S1_GPT_LINE];

    rd.bounce = memalign(SZ_4K, SZ_4K);
    if (!v || !scratch || !rd.bounce || gpt_read(s1_read, &rd, rd.block, st.nsze, v, scratch, scratch_len)) {
        printf("nvme-s1: gpt read failed\n");
        goto out;
    }
    st_begin();
    st.gpt_lines = st.gpt_total = 0;
    bool summary = gpt_fmt_summary(v, st.gpt[0], NVME_S1_GPT_LINE) > 0;
    if (summary)
        st.gpt_lines = st.gpt_total = 1;
    for (u32 i = 0; i < GPT_MAX_ENTRIES; i++) {
        if (gpt_fmt_entry(v, i, line, sizeof(line)) < 0)
            continue;
        if (st.gpt_lines < NVME_S1_GPT_LINES)
            memcpy(st.gpt[st.gpt_lines++], line, sizeof(line));
        st.gpt_total++;
    }
    st.gpt_ok = summary;
    s1_bak_first = v->bak_hdr_ok ? v->bak.entries_lba : 0;
    s1_bak_last = v->bak_hdr_ok ? v->bak.my_lba : 0;
    st_end();
    if (summary)
        printf("%s\n", st.gpt[0]);
    for (u32 i = 0; i < GPT_MAX_ENTRIES; i++)
        if (gpt_fmt_entry(v, i, line, sizeof(line)) >= 0)
            printf("%s\n", line);
    /* the digest of the Apple set under the build's window (all zero: every used slot) is what the maintainer copies into nvme_window_cfg.h */
    u32 apple_count, digest = med_apple_digest(v, NVME_WINDOW_FIRST, NVME_WINDOW_LAST, &apple_count);
    char guid[40];
    if (gpt_fmt_guid(gpt_src_hdr(v)->disk_guid, guid, sizeof(guid)) >= 0)
        printf(NVME_S1_APPLE_FMT, digest, apple_count, guid);
    for (u32 i = 0; i < GPT_MAX_ENTRIES; i++)
        if (gpt_fmt_entry(v, i, line, sizeof(line)) >= 0 && gpt_fmt_guid(v->e[i].uniq, guid, sizeof(guid)) >= 0)
            printf(NVME_S1_UNIQ_FMT, i, guid);
    s1_raw = malloc(sizeof(*s1_raw));
    if (s1_raw && !gpt_raw_read(s1_read, &rd, v, s1_raw)) {
        st_begin();
        st.gpt_raw = (u64)(uintptr_t)s1_raw;
        st_end();
    } else {
        free(s1_raw);
        s1_raw = NULL;
        printf("nvme-s1: gpt raw blocks not read\n");
    }
out:
    if (v && st.gpt_ok) {
        s1_view = v;
        v = NULL;
    }
    free(v);
    free(scratch);
    free(rd.bounce);
}
/* The unchanged sequence after the probe: nvme_init (asc/sart/rtkit_boot inside), Identify NS, the read-only GPT check.
 * The caller decided whether the BOOT_STATUS precheck ran first (nvme_s1_bringup) or is deliberately bypassed
 * (`monitor nvme start`, NVME_S1_KC_START builds). True when S1 is up; on a failure the record is dead with the cause. */
static bool s1_start_tail(void)
{
    if (!nvme_init()) {
        dead(NVME_S1_DEAD_INIT);
        return false;
    }
    u8 *pg = memalign(SZ_4K, SZ_4K);
    if (!pg || !nvme_identify_ns(NVME_S1_NSID, pg) || !idns_parse(pg)) {
        free(pg); /* nvme_s1_idns_page() stays NULL for a dead S1 */
        dead(NVME_S1_DEAD_IDNS);
        return false;
    }
    idns_page = pg;
    print_idns();
    { /* admin Identify reads only, no I/O: Identify Controller for NN, then Identify Namespace per NSID up to NN (cap NVME_NS_TABLE_MAX): the namespace table the console
       * prints. The window is bound to NSID 1 (read above); the other namespaces are only listed. A failed read of a NSID is shown as unreadable, S1 stays up. */
        u8 *cp = memalign(SZ_4K, SZ_4K);
        u8 *np = memalign(SZ_4K, SZ_4K);
        struct nvme_ns_ent tab[NVME_NS_TABLE_MAX];
        u32 cnn = 0, nt = 0;
        char line[NVME_NS_TABLE_MAX * 120 + 32];

        if (cp && np && nvme_identify_ctrl(cp) && nvme_ctrl_nn(cp, &cnn)) {
            s1_nn = cnn;
            nvme_ns_ent_parse(&tab[nt++], NVME_BOUND_NSID, idns_page);
            for (u32 id = NVME_BOUND_NSID + 1; id <= cnn && nt < NVME_NS_TABLE_MAX; id++)
                nvme_ns_ent_parse(&tab[nt++], id, nvme_identify_ns(id, np) ? np : NULL);
            nvme_ns_table_format(line, sizeof line, tab, nt);
            printf("%s", line);
            if (cnn > NVME_NS_TABLE_MAX)
                printf("nvme: ns table: %u namespaces, the first %u listed\n", cnn, NVME_NS_TABLE_MAX);
        } else {
            printf(NVME_S1_NN_BAD_FMT);
        }
        free(cp);
        free(np);
    }
    gpt_check();
    st_begin();
    st.state = NVME_S1_UP;
    st_end();
    return true;
}
#endif

bool nvme_s1_bringup(void)
{
    struct nvme_probe p;
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    if (bringup_done)
        return st.state != NVME_S1_DEAD;
    bringup_done = true;
    if (mb)
        mb->nvme_status = (u64)(uintptr_t)&st; /* before any field: the debug core reads state off until then */

    if (!nvme_probe_read(&p)) {
        printf("nvme-probe: the ADT does not name the ANS registers, nothing read\n");
        return false;
    }
    st_begin();
    st.probe = p;
    st.probe_ok = 1;
    st.state = NVME_S1_PROBE;
    st_end();
    print_probe(&p);

#if defined(NVME_S1_HALT) || defined(NVME_MED) || defined(ANS_NATIVE)
#ifndef NVME_PROBE_ONLY
    /* the gate the KC start never touches: a halting/mediator boot still dies here when iBoot did not start ANS */
    if (p.boot9 != NVME_S1_BOOT_STATUS_OK) {
#ifdef NVME_KC_BOOT_START
        /* the daily KC: iBoot's kernel-collection path may leave ANS stopped; the one bypass, in a KC-layout image only (nvme_s1.h) */
        if (nvme_s1_kc_boot_start((u64)_vectors_start != (u64)_base, p.boot9)) {
            printf(NVME_S1_KC_BOOT_FMT, p.boot9, p.cpuctl);
            return s1_start_tail();
        }
#endif
        dead(NVME_S1_DEAD_BOOT_STATUS);
        return false;
    }
    return s1_start_tail();
#endif
#endif
    return true;
}

#ifdef NVME_S1_KC_START
static bool kc_tried; /* per boot, EL2 memory: set before the guarded probe so a probe fault also counts as the one try */

/* One 32-bit MMIO read under the silent skip guard (exc_guard), the cpuscan.c/tso_h2a.c pattern: the esb after the ldr
 * makes an external abort synchronous, so the skip lands on the faulting instruction. False on any fault. */
static bool kc_rd32_guarded(u64 addr, u32 *val)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;
    u32 v;

    exc_guard = GUARD_SKIP | GUARD_SILENT;
    v = read32(addr);
    sysop("isb");
    exc_guard = saved;
    if (exc_count != before)
        return false;
    *val = v;
    return true;
}

/* Takes a pending SError here, under the guard, so it is a skipped instruction and not a reset at the wfe the halt loop
 * returns to (the tso_h2a.c original, kept local like there: this file is the only other user). */
static void kc_serror_drain(void)
{
    enum exc_guard_t saved_guard = exc_guard;

    exc_guard = GUARD_SKIP | GUARD_SILENT;
    sysop("dsb sy");
    asm volatile("msr daifclr, #4\n\tisb\n\tnop\n\tnop\n\tmsr daifset, #4" : : : "memory");
    exc_guard = saved_guard;
}

/* The fresh pre-start probe, the same seven registers nvme_probe_read reads, each under the guard: a fault — a mapping
 * problem, not a liveness answer — stops the start before anything is written. True and *p filled when every read took;
 * false with *fault_addr naming the faulting address (0: the ADT names no ANS registers, nothing read). */
static bool kc_probe(struct nvme_probe *p, u64 *fault_addr)
{
    static const struct {
        u8 reg;
        u32 off;
        u32 fld;
    } reads[] = {
        {9, 0x1300, offsetof(struct nvme_probe, boot9)}, /* BOOT_STATUS, the secure bar nvme.c uses on T8132 */
        {3, 0x1300, offsetof(struct nvme_probe, boot3)},
        {0, 0x44, offsetof(struct nvme_probe, cpuctl)}, /* ASC CPU_CONTROL */
        {9, 0x14, offsetof(struct nvme_probe, cc)},
        {9, 0x1c, offsetof(struct nvme_probe, csts)},
        {9, 0x24908, offsetof(struct nvme_probe, lsq)}, /* LINEAR_SQ_CTRL */
        {9, 0x13c8, offsetof(struct nvme_probe, r13c8)},
    };
    u64 regs[10] = {0};
    int path[8];
    int node = adt_path_offset_trace(adt, "/arm-io/ans", path);

    memset(p, 0, sizeof *p);
    *fault_addr = 0;
    if (node < 0 || adt_get_reg(adt, path, "reg", 0, &regs[0], NULL) < 0 || adt_get_reg(adt, path, "reg", 3, &regs[3], NULL) < 0 ||
        adt_get_reg(adt, path, "reg", 9, &regs[9], NULL) < 0)
        return false;
    for (u32 i = 0; i < ARRAY_SIZE(reads); i++) {
        u32 v;
        u64 addr = regs[reads[i].reg] + reads[i].off;

        if (!kc_rd32_guarded(addr, &v)) {
            *fault_addr = addr;
            return false;
        }
        *(u32 *)((u8 *)p + reads[i].fld) = v;
    }
    return true;
}

static u32 kc_put(char *out, u32 max, u32 len, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (len >= max)
        return len;
    va_start(ap, fmt);
    n = vsnprintf(out + len, max - len, fmt, ap);
    va_end(ap);
    if (n < 0)
        return len;
    len += (u32)n;
    return len >= max ? max - 1 : len;
}

/* The KC/arex one-shot ANS start, served by the parked main core on the debug core's `nvme start` post. The KC/arex iBoot
 * leaves ANS stopped, so the bringup BOOT_STATUS gate dead-parked this boot; this is the one deliberate bypass: the fresh
 * guarded probe, then the unchanged nvme_init/Identify/GPT tail with no precheck. The one-try latch is set before the
 * probe, so any stop — guarded-read fault, ADT miss, HELLO/boot-status timeout, init failure — is final for the boot; a
 * HELLO/boot-status timeout means the ANS RTKit firmware is not resident (nothing loads it). No retry and no disk
 * write: nvme_init writes ANS/NVMMU registers and queue memory only, Identify and the GPT walk are READs. No launch
 * path of any kind is reached from here. */
int nvme_s1_kc_run(char *text, u32 max)
{
    struct nvme_probe p;
    u64 fault_addr = 0;
    u32 n = 0;

    text[0] = 0;
    if (kc_tried) {
        kc_put(text, max, 0, NVME_S1_KC_REFUSED_TRIED);
        return -1;
    }
    kc_tried = true;
    if (st.state == NVME_S1_UP) { /* a bringup that passed the gate: nothing to do */
        kc_put(text, max, 0, NVME_S1_KC_REFUSED_UP);
        return -1;
    }
    if (!kc_probe(&p, &fault_addr)) {
        kc_serror_drain(); /* a faulted access may have latched an SError: take it under the guard, not at the wfe */
        kc_put(text, max, 0, fault_addr ? NVME_S1_KC_FAULT_FMT : NVME_S1_KC_NOANS_FMT, fault_addr);
        return -1;
    }
    st_begin(); /* the record the plain `monitor nvme` reads holds the fresh before-values */
    st.probe = p;
    st.probe_ok = 1;
    if (st.state == NVME_S1_OFF)
        st.state = NVME_S1_PROBE;
    st_end();
    n = kc_put(text, max, n, NVME_S1_PROBE_FMT, p.boot9, p.boot3, p.cpuctl, p.cc, p.csts, p.lsq, p.r13c8);
    n = kc_put(text, max, n, NVME_S1_KC_START_FMT, p.boot9, p.cpuctl);
    if (!s1_start_tail()) {
        n = kc_put(text, max, n, st.dead == NVME_S1_DEAD_INIT ? NVME_S1_KC_INIT_FAIL_FMT : NVME_S1_KC_IDNS_FAIL_FMT);
        n = kc_put(text, max, n, NVME_S1_DEAD_FMT, nvme_s1_dead_name(st.dead));
        n = kc_put(text, max, n, NVME_S1_STATE_FMT, nvme_s1_state_name(st.state));
        return 0; /* the start ran and answered: the lines say dead */
    }
    n = kc_put(text, max, n, NVME_S1_KC_INIT_OK_FMT);
    n = kc_put(text, max, n, NVME_S1_IDNS_FMT, st.nsze, st.ncap, st.lbads, st.nlbaf, st.flbas, nvme_s1_be64(st.nguid),
               nvme_s1_be64(st.nguid + 8), nvme_s1_be64(st.eui64), st.noiob);
    /* the GPT summary and the first entries (the ESP among them); the full entry list is one `monitor nvme` away */
    if (st.gpt_ok) {
        u32 lines = st.gpt_lines < NVME_S1_GPT_LINES ? st.gpt_lines : NVME_S1_GPT_LINES;

        n = kc_put(text, max, n, "%s\n", st.gpt[0]);
        for (u32 i = 1; i < lines; i++)
            n = kc_put(text, max, n, "%s\n", st.gpt[i]);
        if (st.gpt_total > lines)
            n = kc_put(text, max, n, "gpt: %u more lines not shown (monitor nvme)\n", st.gpt_total - lines);
    } else {
        n = kc_put(text, max, n, "nvme-s1: gpt read failed\n");
    }
    n = kc_put(text, max, n, NVME_S1_STATE_FMT, nvme_s1_state_name(st.state));
    return 0;
}
#endif

int nvme_s1_gpt_window(const struct med_window_cfg *c, struct med_window *w, const char **reason)
{
    if (!s1_view) {
        memset(w, 0, sizeof(*w));
        *reason = "no-gpt";
        return -1;
    }
    return med_window_check(s1_view, c, w, reason);
}

const struct gpt_view *nvme_s1_gpt_view(void)
{
    return s1_view;
}

const struct gpt_raw *nvme_s1_gpt_raw(void)
{
    return s1_raw;
}

struct nvme_med_snap *nvme_s1_med_snap(void)
{
    return &st.med;
}

bool nvme_s1_geometry(u64 *nsze, u32 *lbads)
{
    if (!st.idns_ok || st.state != NVME_S1_UP)
        return false;
    *nsze = st.nsze;
    *lbads = st.lbads;
    return true;
}

void nvme_s1_gpt_backup(u64 *first, u64 *last)
{
    *first = s1_bak_first;
    *last = s1_bak_last;
}

u32 nvme_s1_nn(void)
{
    return s1_nn;
}

const u8 *nvme_s1_idns_page(void)
{
    return idns_page;
}

void nvme_s1_halt(void)
{
#if defined(NVME_PROBE_ONLY)
    printf("nvme-probe: only, halting before launch\n");
#elif defined(NVME_S1_HALT)
    printf("nvme-s1: halting before launch\n");
#else
    return;
#endif
    /* As zc_stage2_refused parks: the guest has not run, the log is cleaned to PoC and the boot core waits in wfe (never a bare wfi).
     * Exit path: the machine reset; the debug core keeps serving the monitor. */
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    if (mb)
        mb->main_stage = DBG_STAGE_PARKED;
    dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
    sysop("dsb sy");
    for (;;) {
#ifdef NVME_S1_KC_START
        /* the one command PARKED admits (dbg_cmd_allowed): the debug core's `nvme start` post wakes this core with
         * SEV, the KC/arex ANS start runs here, the answer goes back through the mailbox */
        dbg_mbox_service();
#endif
        cpuperf_park_hook(); /* the guest never runs, no vCPU ticks: drop a cluster raised at launch (empty without CPUPERF_GUARD) */
        sysop("wfe");
    }
}
