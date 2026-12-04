/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "types.h"
#include "string.h"
#include "stdbool.h"
#include <stdarg.h>
#include "edk2_handoff.h"
#include "malloc.h"
#include "adt.h"
#include "altboot_gate.h"
#include "apfs_read.h"
#include "bootmac.h"
#include "bootmac_value.h"
#include "nor_flash.h"
#include "nor_write.h"
#include "nvram_gate.h"
#include "nvme.h"
#include "nvram_build.h"
#include "nvram_parse.h"
#include "ob_settings_write.h"
#include "openboot_gpt.h"
#include "pmgr.h"
#include "utils.h"
#include "vsprintf.h"

#define NVRAM_BANK_MAX   0x10000u /* one bank buffer; the ADT says 64 KiB */
#define NVRAM_BANKS_MAX  16
#define DISK_NSID        1
#define DISK_BLOCK       4096
#define CAND_MAX         8
#define VAL_TEXT         128

struct out {
    char *buf;
    size_t max, len;
};

static void __attribute__((format(printf, 2, 3))) pr(struct out *o, const char *fmt, ...)
{
    va_list ap;
    size_t left = o->max - o->len;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(o->buf + o->len, left, fmt, ap);
    va_end(ap);
    if (n > 0)
        o->len += (size_t)n < left ? (size_t)n : left - 1;
}

/* ---- the NOR and its ADT nodes ---- */

struct nor_info {
    u64 reg_addr, reg_size;
    u32 bank_size, bank_count, cur_bank;
    bool geo_from_adt, clk;
    u32 jedec, nclk_hz, period_ns;
};

static struct nor_flash nor;
static struct nor_info ni;
static int nor_state; /* 0 not tried, 1 ready, -1 failed */
static const char *nor_why;
/* One NOR user at a time, whatever core it runs on: a commit (nvram_commit), `monitor nvram` and `bootvol` all use bank_buf and the QSPI controller. Every
 * caller takes it with nvram_gate_enter (nvram_gate.h): a second user is refused, never waited for, and check_commit_gate.sh checks that every nor_open call site
 * holds it. */
static u32 commit_busy;

static u8 *bank_buf; /* NVRAM_BANK_MAX bytes from the heap at the first read: 64 KiB of .bss would not fit its slack */
static struct nvram_bank banks[NVRAM_BANKS_MAX];

static bool adt_u32(int node, const char *name, u32 *v)
{
    return node >= 0 && ADT_GETPROP(adt, node, name, v) >= 0;
}

/* The reg pair of the anvram node is flash space, not CPU space, so it is read raw and never run through
 * the ranges of its parents; its cell counts are the parent's (spinor). */
static const char *nor_adt_region(int nv, int spinor, u64 *addr, u64 *size)
{
    u32 ac = 1, sc = 1, len, w[4] = {0};
    const void *p;

    adt_u32(spinor, "#address-cells", &ac);
    adt_u32(spinor, "#size-cells", &sc);
    p = adt_getprop(adt, nv, "reg", &len);
    if (!p || (ac != 1 && ac != 2) || (sc != 1 && sc != 2) || len < (ac + sc) * 4 || len > sizeof w)
        return "anvram reg missing or odd";
    memcpy(w, p, len);
    *addr = ac == 2 ? w[0] | (u64)w[1] << 32 : w[0];
    *size = sc == 2 ? w[ac] | (u64)w[ac + 1] << 32 : w[ac];
    return NULL;
}

static const char *nor_open_once(void)
{
    int qpath[8], qspi = adt_path_offset_trace(adt, "/arm-io/qspi", qpath);
    int spinor = adt_path_offset(adt, "/arm-io/qspi/spinor");
    int nv = adt_path_offset(adt, "/arm-io/qspi/spinor/anvram");
    int chosen = adt_path_offset(adt, "/chosen");
    u32 nclk = 0, period = 0, hz = 0;

    if (qspi < 0 || spinor < 0 || nv < 0)
        return "no arm-io/qspi/spinor/anvram node";
    if (!adt_is_compatible(adt, nv, "nvram,nor"))
        return "anvram is not nvram,nor";
    if (adt_get_reg(adt, qpath, "reg", 0, &nor.p_base, NULL) < 0 ||
        adt_get_reg(adt, qpath, "reg", 1, &nor.c_base, NULL) < 0)
        return "no qspi reg";
    if (nor_adt_region(nv, spinor, &ni.reg_addr, &ni.reg_size))
        return "anvram reg missing or odd";
    if (nor_region_set(&nor, ni.reg_addr, ni.reg_size))
        return "anvram reg outside the flash";

    ni.geo_from_adt = adt_u32(chosen, "nvram-bank-size", &ni.bank_size) &&
                      adt_u32(chosen, "nvram-bank-count", &ni.bank_count);
    if (!ni.geo_from_adt) {
        ni.bank_size = 0x10000;
        ni.bank_count = (u32)(ni.reg_size / ni.bank_size);
    }
    if (!adt_u32(chosen, "nvram-current-bank", &ni.cur_bank))
        ni.cur_bank = ~0u;
    if (!ni.bank_size || ni.bank_size > NVRAM_BANK_MAX || !ni.bank_count || ni.bank_count > NVRAM_BANKS_MAX ||
        (u64)ni.bank_size * ni.bank_count > ni.reg_size)
        return "bank geometry does not fit the reg";

    /* Power the controller through OpenBoot's own pmgr code (the clock-gates of the ADT node) before the
     * first register read. Nothing may be assumed about the block being on: a normal boot comes straight
     * from iBoot, and a gated block faults the main core on the first RD(). So a failure ends here. */
    if (pmgr_adt_power_enable("/arm-io/qspi"))
        return "qspi power on failed";
    ni.clk = edk2_nvstore_clocks_from_adt(adt, adt_get_size(), &nclk, &period, &hz);
    ni.nclk_hz = ni.clk ? nclk : 0;
    ni.period_ns = ni.clk ? period : 0;
    if (nor_qspi_init(&nor, ni.nclk_hz, ni.period_ns, &ni.jedec))
        return "qspi init or JEDEC read failed";
    return NULL;
}

static bool nor_open(void)
{
    if (!nor_state) {
        nor_why = nor_open_once();
        nor_state = nor_why ? -1 : 1;
    }
    return nor_state > 0;
}

/* What the controller showed during the last transfer; nothing if none started. fifo is P+0x20 (TX fill in
 * bits 15:8, RX fill in 31:24), cirq C+0x2C (bit 0 complete), pirq P+0x30, fifo0 the FIFO before the first word
 * (a TX fill there is left over from an earlier transfer). */
static void nor_diag_pr(struct out *o)
{
    const struct nor_diag *d = &nor.diag;

    if (nor.wedged)
        pr(o, "nor: controller state unknown after the failed transfer: monitor reboot, run no NOR command\n");
    if (!d->tx_total)
        return;
    pr(o, "nor-diag: rc=%d stage=%s flash=0x%x chunk=%u tx=%u/%u rx=%u/%u spins=%u fifo0=0x%08x fifo=0x%08x "
          "cirq=0x%x pirq=0x%x\n",
       d->rc, nor_stage_name(d->stage), d->flash_off, d->chunk, d->txi, d->tx_total, d->rxi, d->rx_len, d->spins,
       d->fifo0, d->fifo, d->cirq, d->pirq);
}

static void nor_report(struct out *o)
{
    pr(o, "nor: pmgr=ok jedec=%06x%s clk=%s nclk=%u period=%uns div=0x%x>0x%x fifo-init=0x%08x\n", ni.jedec,
       ni.jedec == NOR_JEDEC_M5 ? "" : " (expected c88317)", ni.clk ? "adt" : "unset", ni.nclk_hz,
       ni.period_ns, nor.div_before, nor.div_after, nor.fifo_init);
    pr(o, "nvram: node=anvram reg=0x%lx+0x%lx flash=0x%x bank=0x%x count=%u cur=%d%s\n", ni.reg_addr,
       ni.reg_size, nor.region_off, ni.bank_size, ni.bank_count, ni.cur_bank == ~0u ? -1 : (int)ni.cur_bank,
       ni.geo_from_adt ? "" : " (geometry derived from reg)");
}

static bool blank(const u8 *p, u32 n)
{
    for (u32 i = 0; i < n; i++) {
        if (p[i] != 0xFF)
            return false;
    }
    return true;
}

static const char *fmt_name(u8 fmt)
{
    return fmt == NVRAM_FMT_V3 ? "v3" : fmt == NVRAM_FMT_CHRP ? "chrp" : "other";
}

/* Probes every bank; the index of the active one and its image in bank_buf, or -1 with out filled. */
static int nvram_load_active(struct out *o, bool list)
{
    u8 hdr[NVRAM_PROBE_BYTES];
    int active, rc;

    if (!bank_buf)
        bank_buf = memalign(SZ_4K, NVRAM_BANK_MAX);
    for (u32 i = 0; i < ni.bank_count; i++) {
        rc = nor_read(&nor, i * ni.bank_size, hdr, sizeof hdr);
        if (rc) {
            pr(o, "nvram: read of bank %u failed rc=%d\n", i, rc);
            nor_diag_pr(o);
            return -1;
        }
        nvram_bank_probe(hdr, ni.bank_size, &banks[i]);
        if (blank(hdr, sizeof hdr))
            banks[i].fmt = NVRAM_FMT_NONE;
    }
    active = nvram_pick_active(banks, ni.bank_count);
    for (u32 i = 0; list && i < ni.bank_count; i++) {
        const struct nvram_bank *b = &banks[i];

        if (b->fmt == NVRAM_FMT_NONE)
            pr(o, "bank%u: blank\n", i);
        else
            pr(o, "bank%u: %s gen=%u state=0x%02x size=0x%x%s%s\n", i, fmt_name(b->fmt), b->generation, b->state,
               b->size, b->valid ? "" : " BAD-HEADER", (int)i == active ? " ACTIVE" : "");
    }
    if (active < 0) {
        pr(o, "nvram: no valid bank\n");
        return -1;
    }
    rc = nor_read(&nor, (u32)active * ni.bank_size, bank_buf, ni.bank_size);
    if (rc) {
        pr(o, "nvram: read of the active bank failed rc=%d\n", rc);
        nor_diag_pr(o);
        return -1;
    }
    return active;
}

static void put_value(struct out *o, const struct nvram_rec *r)
{
    char t[VAL_TEXT];

    nvram_value_text(r, t, sizeof t);
    pr(o, "%s", t);
}

static const char *const var_names[] = {"boot-volume", "alt-boot-volume", "auto-boot", "bootdelay"};

static int nvram_report_locked(char *buf, size_t max)
{
    struct out o = {buf, max, 0};
    struct nvram_sum s;
    struct nvram_rec r;
    int active;

    buf[0] = 0;
    if (!nor_open()) {
        pr(&o, "nvram: %s\n", nor_why);
        nor_diag_pr(&o);
        return -1;
    }
    nor_report(&o);
    active = nvram_load_active(&o, true);
    if (active < 0)
        return -1;
    pr(&o, "active: bank%d gen=%u adt-cur=%d %s\n", active, banks[active].generation,
       ni.cur_bank == ~0u ? -1 : (int)ni.cur_bank, (u32)active == ni.cur_bank ? "agrees" : "DIFFERS");

    nvram_summarize(bank_buf, ni.bank_size, &s);
    pr(&o, "recs: total=%u present=%u deleted=%u transit=%u crc_bad=%u%s", s.total, s.present, s.deleted,
       s.transit, s.crc_bad, s.adler_bad ? " adler=BAD" : "");
    if (s.err)
        pr(&o, " parse-error=%d@0x%x", s.err, s.err_off);
    pr(&o, "\n");
    pr(&o, "states: 0x7f=%u 0x7e=%u 0x7c=%u other=%u\n", s.present, s.st7e, s.st7c, s.st_other);
    if (s.crc_bad) {
        struct nvram_iter it;
        u32 shown = 0;

        nvram_iter_init(&it, bank_buf, ni.bank_size);
        while (nvram_iter_next(&it, &r) > 0 && shown < 6) {
            if (r.has_crc && !r.crc_ok && r.state == NVRAM_REC_PRESENT) {
                pr(&o, "crc BAD: %.*s\n", (int)r.name_len, (const char *)r.name);
                shown++;
            }
        }
    }
    for (u32 i = 0; i < sizeof var_names / sizeof var_names[0]; i++) {
        if (!nvram_lookup(bank_buf, ni.bank_size, var_names[i], &r)) {
            pr(&o, "%s=(unset)\n", var_names[i]);
            continue;
        }
        pr(&o, "%s=", var_names[i]);
        put_value(&o, &r);
        pr(&o, "%s%s\n", r.part == NVRAM_PART_SYSTEM ? " [system]" : r.part == NVRAM_PART_COMMON ? " [common]" : "",
           r.has_crc ? (r.crc_ok ? " crc=ok" : " crc=BAD") : "");
    }
    return 0;
}

int bootmac_cmd_nvram(char *buf, size_t max)
{
    struct out o = {buf, max, 0};
    int rc;

    buf[0] = 0;
    if (!nvram_gate_enter(&commit_busy)) {
        pr(&o, "nvram: another NVRAM access is in progress on another core, try again\n");
        return -1;
    }
    rc = nvram_report_locked(buf, max);
    nvram_gate_leave(&commit_busy);
    return rc;
}

/* ---- the macOS target value: APFS containers on the internal NVMe ---- */

static u8 disk_blk[DISK_BLOCK] ALIGNED(SZ_4K);

static int disk_read(__maybe_unused void *ctx, u64 offset, void *buffer, size_t size)
{
    u8 *o = buffer;

    while (size) {
        u32 within = offset % DISK_BLOCK;
        size_t n = min(size, (size_t)(DISK_BLOCK - within));

        if (!nvme_read(DISK_NSID, offset / DISK_BLOCK, disk_blk))
            return -1;
        memcpy(o, disk_blk + within, n);
        o += n;
        offset += n;
        size -= n;
    }
    return 0;
}

struct cand {
    u32 part;         /* 1-based GPT entry number */
    u64 size_mib;
    u64 first_lba, nblocks; /* of the partition, in DISK_BLOCK units */
    u8 unique[16];    /* the GPT unique GUID as on the disk */
    char gpt[BOOTMAC_GUID_TEXT];
    char part_text[BOOTMAC_GUID_TEXT];
};

static const u8 apfs_type[16] = {0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11,
                                 0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC};

/* Fills c[] with the GPT partitions of the APFS type; *more counts those past max. Negative with a
 * reason in *why when the disk cannot be read. */
static int find_candidates(struct cand *c, u32 max, u32 *more, const char **why)
{
    static u8 sb[DISK_BLOCK] ALIGNED(SZ_4K);
    struct openboot_gpt gpt;
    struct openboot_gpt_partition p;
    uint32_t cursor = 0;
    u32 n = 0;
    int rc;

    *more = 0;
    if (!nvme_is_initialized() && !nvme_init()) {
        *why = "nvme not available";
        return -1;
    }
    if (disk_read(NULL, DISK_BLOCK, sb, 512)) {
        *why = "GPT header read failed";
        return -1;
    }
    /* the primary header's alternate LBA is the last LBA of the disk */
    u64 last = 0;

    for (int i = 7; i >= 0; i--)
        last = last << 8 | sb[32 + i];
    if (openboot_gpt_mount(&gpt, NULL, disk_read, DISK_BLOCK, last)) {
        *why = "no GPT on the internal disk";
        return -1;
    }
    while ((rc = openboot_gpt_next(&gpt, &cursor, &p)) != OPENBOOT_GPT_ERR_NOT_FOUND) {
        if (rc == OPENBOOT_GPT_ERR_IO) {
            *why = "GPT entry read failed";
            return -1;
        }
        if (rc || memcmp(p.type_guid, apfs_type, 16))
            continue;
        if (n == max) {
            (*more)++;
            continue;
        }
        c[n].part = cursor;
        c[n].size_mib = (p.last_lba - p.first_lba + 1) * DISK_BLOCK >> 20;
        c[n].first_lba = p.first_lba;
        c[n].nblocks = p.last_lba >= p.first_lba ? p.last_lba - p.first_lba + 1 : 0;
        memcpy(c[n].unique, p.unique_guid, 16);
        bootmac_fmt_gpt_guid(p.unique_guid, c[n].gpt);
        bootmac_fmt_guid(p.unique_guid, c[n].part_text);
        n++;
    }
    return (int)n;
}

/* The value of a variable as a NUL terminated string, false when unset. */
static bool var_text(const char *name, char *dst, u32 size)
{
    struct nvram_rec r;
    u32 n;

    if (!nvram_lookup(bank_buf, ni.bank_size, name, &r))
        return false;
    for (n = 0; n < r.data_len && n + 1 < size && r.data[n]; n++)
        dst[n] = (char)r.data[n];
    dst[n] = 0;
    return true;
}

/* /chosen apfs-preboot-uuid as text, false when absent. In the observation ADT dump it equals the VG field of
 * boot-volume, so it is the one volume group id known without reading the disk. */
static bool preboot_uuid(char *dst, u32 size)
{
    int chosen = adt_path_offset(adt, "/chosen");
    const u8 *p;
    u32 len = 0, n;

    p = chosen < 0 ? NULL : adt_getprop(adt, chosen, "apfs-preboot-uuid", &len);
    if (!p)
        return false;
    for (n = 0; n < len && n + 1 < size && p[n]; n++)
        dst[n] = (char)p[n];
    dst[n] = 0;
    return n > 0;
}

/* ---- the volume groups of every APFS partition (apfs_read.c, K51) ---- */

/* Every group of every partition fits: at most APFS_VOL_MAX groups in each of CAND_MAX partitions. */
_Static_assert(CAND_MAX * APFS_VOL_MAX <= APFS_REC_MAX, "apfs_tally records");

static struct apfs_scan apfs;
static struct apfs_groups groups;
static struct apfs_tally tally; /* the verdict logic is apfs_read.c's, host tested */
static char macos_val[BOOTMAC_VALUE_TEXT]; /* the value of the one verified macOS candidate, else empty */

static int apfs_disk_read(void *ctx, u64 block, void *buf)
{
    const struct cand *c = ctx;

    return disk_read(NULL, (c->first_lba + block) * DISK_BLOCK, buf, DISK_BLOCK);
}

/* The group id as text; "-" for a volume that has none (all zero), which saves 35 bytes of a line that must
 * fit the mailbox text with every other line. */
static void vg_text(const u8 *vg, char *t)
{
    u8 any = 0;

    for (int i = 0; i < 16; i++)
        any |= vg[i];
    if (any) {
        bootmac_fmt_guid(vg, t);
    } else {
        t[0] = '-';
        t[1] = 0;
    }
}

static void role_pr(struct out *o, u16 role)
{
    const char *name = apfs_role_name(role);

    if (name)
        pr(o, "%s", name);
    else
        pr(o, "role0x%x", role);
}

/* Reads the volumes of one APFS partition, prints one line per volume and one per volume group, and adds
 * the groups to the tally, which also remembers that the partition was not read in full or verified. */
static void report_partition(struct out *o, const struct cand *cand, int idx, const u8 *ob_vg)
{
    const struct cand *c = &cand[idx];
    struct apfs_io io = {apfs_disk_read, (void *)c, c->nblocks};
    char t[BOOTMAC_GUID_TEXT];
    int rc = apfs_scan(&apfs, &io);

    if (rc) {
        if (apfs_tally_scan_failed(&tally, rc)) {
            pr(o, "apfs%d: partition %u skipped: not an NXSB (not an APFS container)\n", idx, c->part);
            return;
        }
        pr(o, "apfs%d: partition %u FAILED: %s (rc=%d block=0x%lx type=0x%x reads=%u)\n", idx, c->part,
           apfs_strerror(rc), rc, apfs.last_blk, apfs.last_type, apfs.reads);
        return;
    }
    pr(o, "apfs%d: partition %u xid=%lu desc=%u@0x%lx nxsb=%u torn=%u vols=%u%s cksum=", idx, c->part, apfs.xid,
       apfs.desc_blocks, apfs.desc_base, apfs.nxsb, apfs.torn, apfs.nvols, apfs.more ? "+more" : "");
    if (apfs_scan_cksum_ok(&apfs))
        pr(o, "ok\n");
    else
        pr(o, "BAD(b0=%d omap=%d nodes=%u vols=%u)\n", !apfs.b0_cksum_ok, !apfs.omap_cksum_ok,
           apfs.cksum_bad_nodes, apfs.bad_vols);

    for (u32 i = 0; i < apfs.nvols; i++) {
        const struct apfs_vol *v = &apfs.vol[i];

        if (v->err) {
            pr(o, "vol%u: oid=0x%lx ERR %s (block=0x%lx type=0x%x)\n", v->slot, v->oid, apfs_strerror(v->err),
               v->err_blk, v->err_type);
            continue;
        }
        vg_text(v->vg, t);
        pr(o, "vol%u: ", v->slot);
        role_pr(o, v->role);
        pr(o, " %s vg=%s \"%s\"%s", apfs_seal_name(v), t, v->name, v->cksum_ok ? "" : " cksum-BAD");
        if (v->ov_flags)
            pr(o, " omap-flags=0x%x", v->ov_flags);
        pr(o, "\n");
    }
    apfs_groups_build(&apfs, ob_vg, &groups);
    for (u32 j = 0; j < groups.n; j++) {
        const struct apfs_group *g = &groups.g[j];
        const struct apfs_vol *nv = g->system >= 0 ? &apfs.vol[g->system] : g->data >= 0 ? &apfs.vol[g->data] : NULL;
        const char *tag = g->openboot ? "OPENBOOT" : g->macos ? "MACOS-CANDIDATE" : ob_vg ? "other" : "";

        bootmac_fmt_guid(g->vg, t);
        pr(o, "group%u: vg=%s vols=%u system=%s data=%s \"%s\" %s\n", j, t, g->nvols,
           g->system >= 0 ? apfs_seal_name(&apfs.vol[g->system]) : "none", g->data >= 0 ? "yes" : "none",
           nv ? nv->name : "", tag);
    }
    apfs_tally_partition(&tally, (unsigned)idx, &apfs, &groups);
    if (groups.ungrouped)
        pr(o, "apfs%d: %u volume(s) without a group id or unreadable\n", idx, groups.ungrouped);
}

/* OpenBoot's group against /chosen apfs-preboot-uuid and boot-volume, then the macOS candidates with the
 * value phase 2 would write. Anything but exactly one candidate, read in full and verified, with OpenBoot's
 * group found on the disk and boot-volume agreeing with it, is a stop. Returns the apfs_verdict() stop bits. */
static unsigned summary(struct out *o, const struct cand *cand, const char *pre, bool ob_known, const char *bv,
                        bool has_bv)
{
    const struct apfs_rec *ob = NULL;
    bool bv_agrees = ob_known && has_bv && (bootmac_match(bv, NULL, pre) & BOOTMAC_M_VG);
    unsigned stop;
    char val[BOOTMAC_VALUE_TEXT];

    for (u32 k = 0; k < tally.nrec; k++) {
        if (tally.rec[k].kind == APFS_REC_OPENBOOT)
            ob = &tally.rec[k];
    }
    if (!ob_known) {
        pr(o, "openboot: apfs-preboot-uuid is missing or not a UUID, OpenBoot's group cannot be told apart\n");
    } else {
        pr(o, "openboot: vg=%s group-on-disk=", pre);
        if (ob)
            pr(o, "yes(partition %u)", cand[ob->part].part);
        else
            pr(o, "NO");
        pr(o, " boot-volume-vg=%s\n", !has_bv ? "unset" : bv_agrees ? "agrees" : "DIFFERS");
    }
    stop = apfs_verdict(&tally, ob_known, has_bv, bv_agrees);
    if (!stop) {
        pr(o, "macos: exactly 1 candidate\n");
    } else {
        pr(o, "macos: %u candidate(s)", tally.nmac);
        for (unsigned bit = 1; bit <= APFS_STOP_BV_DIFFERS; bit <<= 1) {
            if (stop & bit)
                pr(o, ", %s", apfs_stop_name(bit));
        }
        pr(o, " -- STOP for phase 2\n");
    }
    for (u32 k = 0; k < tally.nrec; k++) {
        const struct apfs_rec *r = &tally.rec[k];

        if (r->kind != APFS_REC_MACOS)
            continue;
        bootmac_value(cand[r->part].unique, r->vg, val);
        pr(o, "macos%u: partition %u \"%s\" value=%s\n", r->mac, cand[r->part].part, r->name, val);
        if (!stop)
            memcpy(macos_val, val, sizeof macos_val);
    }
    return stop;
}

/* What boot-volume (or alt-boot-volume) shares with the candidates: the role, the first candidate whose
 * partition GUID is its second field, and which volume group on the disk its third field is. */
static void match_line(struct out *o, const char *var, const char *text, bool set, const struct cand *c, int n,
                       const char *preboot)
{
    const struct apfs_rec *r = NULL;
    int part = -1;

    if (!set) {
        pr(o, "match: %s unset\n", var);
        return;
    }
    for (int i = 0; i < n && part < 0; i++) {
        if (bootmac_match(text, c[i].part_text, NULL) & BOOTMAC_M_PART)
            part = i;
    }
    pr(o, "match: %s role=%s part=", var, bootmac_match(text, NULL, NULL) & BOOTMAC_M_ROLE ? "ok" : "NO");
    if (part >= 0)
        pr(o, "cand%d(partition %u)", part, c[part].part);
    else
        pr(o, "none");
    for (u32 k = 0; k < tally.nrec && !r; k++) {
        char vt[BOOTMAC_GUID_TEXT];

        bootmac_fmt_guid(tally.rec[k].vg, vt);
        if ((bootmac_match(text, c[tally.rec[k].part].part_text, vt) & (BOOTMAC_M_PART | BOOTMAC_M_VG)) ==
            (BOOTMAC_M_PART | BOOTMAC_M_VG))
            r = &tally.rec[k];
    }
    pr(o, " vg=");
    if (r && r->kind == APFS_REC_OPENBOOT)
        pr(o, "openboot-group");
    else if (r && r->kind == APFS_REC_MACOS)
        pr(o, "macos%u", r->mac);
    else if (r)
        pr(o, "other-group");
    else if (preboot && bootmac_match(text, NULL, preboot) & BOOTMAC_M_VG)
        pr(o, "apfs-preboot-uuid(group not on the disk)");
    else
        pr(o, "no-group-on-the-disk");
    pr(o, "\n");
}

static int bootvol_scan(char *buf, size_t max)
{
    struct out o = {buf, max, 0};
    static struct cand cand[CAND_MAX];
    char bv[VAL_TEXT] = "", abv[VAL_TEXT] = "", pre[VAL_TEXT];
    const char *why = NULL;
    u8 ob_vg[16];
    u32 more;
    bool has_bv = false, has_abv = false, has_pre, ob_known, nv_busy = false;
    unsigned stop;
    int n, active;

    buf[0] = 0;
    macos_val[0] = 0;
    apfs_tally_init(&tally);
    if (!nvram_gate_enter(&commit_busy)) {
        /* a commit or the nvram report is using bank_buf and the controller: the variables are unknown, which is not "(unset)" */
        pr(&o, "bootvol: nvram: another NVRAM access is in progress on another core, try again\n");
        nv_busy = true;
    } else {
        if (!nor_open()) {
            pr(&o, "bootvol: nvram: %s\n", nor_why);
            nor_diag_pr(&o);
        } else {
            active = nvram_load_active(&o, false);
            if (active >= 0) {
                has_bv = var_text("boot-volume", bv, sizeof bv);
                has_abv = var_text("alt-boot-volume", abv, sizeof abv);
            }
        }
        nvram_gate_leave(&commit_busy);
    }
    has_pre = preboot_uuid(pre, sizeof pre);
    ob_known = has_pre && bootmac_guid_parse(pre, ob_vg);
    pr(&o, "boot-volume=%s\nalt-boot-volume=%s\n", has_bv ? bv : "(unset)", has_abv ? abv : "(unset)");
    pr(&o, "apfs-preboot-uuid=%s\n", has_pre ? pre : "(absent)");

    n = find_candidates(cand, CAND_MAX, &more, &why);
    if (n < 0) {
        pr(&o, "bootvol: %s\n", why);
        return -1;
    }
    for (int i = 0; i < n; i++)
        pr(&o, "cand%d: part=%u %luMiB gpt=%s part-field=%s\n", i, cand[i].part, cand[i].size_mib, cand[i].gpt,
           cand[i].part_text);
    pr(&o, "cands: %d APFS partition(s)%s\n", n, more ? ", more not listed" : "");
    for (int i = 0; i < n; i++)
        report_partition(&o, cand, i, ob_known ? ob_vg : NULL);
    if (more) /* APFS partitions that were not listed were not read */
        apfs_tally_unread(&tally);
    stop = summary(&o, cand, pre, ob_known, bv, has_bv);
    match_line(&o, "boot-volume", bv, has_bv, cand, n, has_pre ? pre : NULL);
    match_line(&o, "alt-boot-volume", abv, has_abv, cand, n, has_pre ? pre : NULL);
    if (o.len + 1 >= max && max > 8) /* the text ran into the end of the mailbox reply */
        memcpy(buf + max - 8, "\n[cut]\n", 8);
    return nor_state > 0 && !nv_busy && !stop ? 0 : -1;
}

int bootmac_cmd_bootvol(char *buf, size_t max)
{
    return bootvol_scan(buf, max);
}

/* ---- phase 2: the one-shot alt-boot-volume (docs/boot-macos.md) ---- */

static u8 *new_bank; /* NVRAM_BANK_MAX bytes from the heap at the first plan, never freed */

#define V3_MAGIC_LEN 4 /* "3VVN": the bytes that make a v3 bank a bank, written last */

static bool streq(const char *a, const char *b)
{
    return strlen(a) == strlen(b) && !memcmp(a, b, strlen(a));
}

static char why_line[128];

/* The line of a bootvol text that says why it is not one clean macOS candidate: its first "bootvol:" line (the
 * NOR or the disk could not be read), else the "macos:" verdict. */
static const char *scan_why(const char *text)
{
    static const char *const key[] = {"bootvol:", "macos:"};

    for (unsigned k = 0; k < 2; k++) {
        for (const char *p = text; *p;) {
            if (!strncmp(p, key[k], strlen(key[k]))) {
                size_t n = 0;

                while (p[n] && p[n] != '\n' && n < sizeof why_line - 1)
                    n++;
                memcpy(why_line, p, n);
                why_line[n] = 0;
                return why_line;
            }
            while (*p && *p != '\n')
                p++;
            if (*p)
                p++;
        }
    }
    return "bootvol does not name exactly one macOS candidate";
}

static int ab_fail(struct bootmac_restart *r, int code, const char *why)
{
    r->why = why;
    return code;
}

/* The one NVRAM commit. The plan and the write are altboot's, for any variables ab_vars_ok() allows; boot-volume, which names
 * OpenBoot, is never touched. The nor_write_span call below is the only one in the source (check_nor_readonly.sh). */
static const char *commit_latch; /* after a failed write or transfer: why every later commit stops; cleared only by the reset of the SoC */
static int written_bank = -1;    /* the bank and generation of this boot's last verified write: the ADT's nvram-current-bank cannot know them */
static u32 written_gen;

static int commit_run(const struct nvram_commit_req *q, struct out *o, struct bootmac_restart *r)
{
    char bv0[VAL_TEXT] = "", chk[VAL_TEXT] = "";
    struct nvram_build bi;
    struct nor_wstat ws;
    struct nvram_sum sum;
    u32 want, bsz;
    struct ab_pre pre;
    struct ab_post post;
    int active, target, rc;

    if (!ab_vars_ok(q->vars, q->n, OB_SETTINGS_WRITE)) {
        pr(o, "%s: REFUSED, not a variable this writer may write\n", q->tag);
        return ab_fail(r, BOOTMAC_RM_REFUSED, "not a variable this writer may write");
    }
    if (commit_latch) {
        pr(o, "%s: STOP, %s\n", q->tag, commit_latch);
        return ab_fail(r, BOOTMAC_RM_LATCHED, commit_latch);
    }
    if (!nor_open()) {
        pr(o, "%s: STOP, nvram: %s\n", q->tag, nor_why);
        nor_diag_pr(o);
        return ab_fail(r, BOOTMAC_RM_STOP, nor_why);
    }
    bsz = ni.bank_size;
    active = nvram_load_active(o, false); /* the banks as they are on the flash now */
    if (active < 0)
        return ab_fail(r, BOOTMAC_RM_STOP, "the NVRAM banks could not be read");
    nvram_summarize(bank_buf, bsz, &sum);
    target = nvram_pick_target(banks, ni.bank_count, active);
    pre = (struct ab_pre){.jedec = ni.jedec, .active = active, .cur_bank = ni.cur_bank, .parse_err = sum.err,
                          .crc_bad = sum.crc_bad, .boot_volume = var_text("boot-volume", bv0, sizeof bv0),
                          .target = target, .banks = banks, .count = ni.bank_count, .written_bank = written_bank,
                          .written_gen = written_gen};
    rc = ab_pre_check(&pre);
    if (rc) {
        pr(o, "%s: STOP, %s\n", q->tag, ab_verdict_text(rc));
        pr(o, "%s: jedec=%06x active=%d adt-cur=%d parse-error=%d crc_bad=%u boot-volume=%s target=%d\n", q->tag, ni.jedec,
           active, ni.cur_bank == ~0u ? -1 : (int)ni.cur_bank, sum.err, sum.crc_bad, pre.boot_volume ? "yes" : "no",
           target);
        return ab_fail(r, BOOTMAC_RM_STOP, ab_verdict_text(rc));
    }
    pr(o, "%s: states: 0x7f=%u 0x7e=%u 0x7c=%u other=%u\n", q->tag, sum.present, sum.st7e, sum.st7c, sum.st_other);
    if (!new_bank)
        new_bank = memalign(SZ_4K, NVRAM_BANK_MAX);
    rc = nvram_build_vars(bank_buf, bsz, q->vars, q->n, new_bank, NVRAM_BANK_MAX, &bi);
    if (rc == NVB_NOOP) {
        pr(o, "%s: every variable already holds its value, nothing to write\n", q->tag);
        return BOOTMAC_RM_NOOP;
    }
    if (rc) {
        pr(o, "%s: STOP, %s (%d)\n", q->tag, ab_build_text(rc), rc);
        if (rc == NVB_E_CAP || rc == NVB_E_TAIL || rc == NVB_E_FULL)
            pr(o, "%s: layout size=0x%x used_end=0x%x system_size=0x%x present=0x%x common_size=0x%x present=0x%x\n", q->tag,
               bi.lay.size, bi.lay.used_end, bi.lay.system_size, bi.lay.sys_bytes, bi.lay.common_size, bi.lay.com_bytes);
        return ab_fail(r, BOOTMAC_RM_STOP, ab_build_text(rc));
    }
    want = nvram_plan_token(active, bi.old_gen, target, bi.new_gen, new_bank, bsz);
    pr(o, "%s: plan bank%d gen=%u -> bank%d gen=%u, compact copy\n", q->tag, active, bi.old_gen, target, bi.new_gen);
    pr(o, "%s: kept=%u records (%u of an unknown state, carried unchanged), dropped=%u superseded, replaced=%u old\n", q->tag, bi.kept,
       bi.unknown, bi.dropped, bi.replaced);
    pr(o, "%s: new record at 0x%x len=%u, records end 0x%x (was 0x%x) of 0x%x\n", q->tag, bi.rec_off, bi.rec_len, bi.new_end,
       bi.lay.used_end, bi.lay.size);
    pr(o, "%s: present system=0x%x of system_size=0x%x, common=0x%x of common_size=0x%x\n", q->tag, bi.lay.sys_bytes,
       bi.lay.system_size, bi.lay.com_bytes, bi.lay.common_size);
    for (u32 i = 0; i < q->n; i++) {
        if (q->vars[i].value)
            pr(o, "%s: %s=%s\n", q->tag, q->vars[i].name, q->vars[i].value);
        else
            pr(o, "%s: %s deleted\n", q->tag, q->vars[i].name);
    }
    pr(o, "%s: boot-volume=%s (not touched, OpenBoot stays the default)\n", q->tag, bv0);
    pr(o, "%s: GO, every pre-check passed and the plan built and verified (nothing is written without the token)\n", q->tag);
    if (!q->own_token && !q->token) {
        pr(o, "%s: nothing written. To write it: %s 0x%08x\n", q->tag, q->hint, want);
        return 0;
    }
    if (!q->own_token && q->token != want) {
        pr(o, "%s: token 0x%lx is not the plan's 0x%08x, nothing written\n", q->tag, q->token, want);
        return ab_fail(r, BOOTMAC_RM_STOP, "the token is not the plan's");
    }

    rc = nor_write_span(&nor, (u32)target * bsz, new_bank, bsz, V3_MAGIC_LEN, &ws);
    if (rc) {
        pr(o, "%s: WRITE FAILED rc=%d stage=%u flash=0x%x sectors=%u pages=%u bank%d: %s\n", q->tag, rc, ws.stage,
           ws.flash_off, ws.sectors, ws.pages, target, nor_wstat_text(&ws));
        nor_diag_pr(o);
        r->bank = target;
        return ab_fail(r, BOOTMAC_RM_FAILED, nor_wstat_text(&ws));
    }
    active = nvram_load_active(o, false);
    nvram_summarize(bank_buf, bsz, &sum);
    post = (struct ab_post){.active = active, .target = target, .gen = active < 0 ? 0 : banks[active].generation,
                            .new_gen = bi.new_gen, .parse_err = sum.err, .crc_bad = sum.crc_bad, .alt_ok = true,
                            .boot_ok = var_text("boot-volume", chk, sizeof chk) && streq(chk, bv0),
                            /* the read back bank is the planned one, and the plan was proven to keep every other record */
                            .others_same = active >= 0 && !memcmp(bank_buf, new_bank, bsz)};
    for (u32 i = 0; i < q->n; i++) {
        bool has = var_text(q->vars[i].name, chk, sizeof chk);

        post.alt_ok &= q->vars[i].value ? has && streq(chk, q->vars[i].value) : !has;
    }
    if (ab_post_check(&post)) {
        pr(o, "%s: VERIFY FAILED after the write: %s\n", q->tag, ab_verdict_text(AB_STOP_VERIFY));
        pr(o, "%s: active=%d gen=%u parse-error=%d crc_bad=%u variables=%s boot-volume=%s others=%s\n", q->tag, active,
           post.gen, sum.err, sum.crc_bad, post.alt_ok ? "ok" : "BAD", post.boot_ok ? "ok" : "BAD",
           post.others_same ? "ok" : "BAD");
        r->bank = target;
        return ab_fail(r, BOOTMAC_RM_FAILED, ab_verdict_text(AB_STOP_VERIFY));
    }
    written_bank = target;
    written_gen = bi.new_gen;
    r->bank = target;
    r->gen = bi.new_gen;
    r->img = new_bank;
    r->img_len = bsz;
    pr(o, "%s: written and verified: bank%d gen=%u holds", q->tag, target, bi.new_gen);
    for (u32 i = 0; i < q->n; i++)
        pr(o, "%s %s", i ? "," : "", q->vars[i].name);
    pr(o, ", boot-volume unchanged\n");
    return 0;
}

/* One writer at a time, whatever core it runs on (SYSTEM_RESET's clear on one vCPU, a guest-fatal count on another): bank_buf, new_bank, the latch and
 * the QSPI controller are shared, and two builders in one bank leave a sealed bank missing its records (commit_busy, above, is the gate; readers hold it
 * too). A second caller is refused, never waited for. */
int nvram_commit(const struct nvram_commit_req *q, char *out, size_t max, struct bootmac_restart *r)
{
    struct out o = {out, max, 0};
    int rc;

    out[0] = 0;
    *r = (struct bootmac_restart){.bank = -1, .why = ""};
    if (!nvram_gate_enter(&commit_busy)) {
        pr(&o, "%s: STOP, another NVRAM access is in progress on another core, nothing done\n", q->tag);
        return ab_fail(r, BOOTMAC_RM_STOP, "another NVRAM access is in progress");
    }
    rc = commit_run(q, &o, r);
    if (nor.wedged) { /* a failed transfer: the controller state is unknown until the SoC is reset */
        commit_latch = "NVRAM controller state unknown after a failed access: restart the machine before any other NVRAM action";
        if (rc < 0 && rc != BOOTMAC_RM_LATCHED && rc != BOOTMAC_RM_REFUSED)
            rc = BOOTMAC_RM_WEDGED;
    } else if (rc == BOOTMAC_RM_FAILED) {
        commit_latch = "an NVRAM write failed earlier in this boot: restart the machine before any other NVRAM action";
    }
    nvram_gate_leave(&commit_busy);
    return rc;
}

/* Writes alt-boot-volume = the one macOS candidate into the next bank of the NVRAM ring and nothing else, through nvram_commit;
 * boot-volume, which names OpenBoot, is never touched. token 0 only plans. A commit needs the token of the
 * plan as it is now, so what the maintainer read is what is written; own_token commits the plan it has just made,
 * with no token passed (the boot-menu entry). 0, or BOOTMAC_RM_STOP before anything is sent to the flash,
 * BOOTMAC_RM_FAILED after the write started. r is filled for the boot-menu entry. */
static int altboot(u64 token, bool own_token, char *buf, size_t max, struct bootmac_restart *r)
{
    static char scan[1900];
    struct nvb_var v = {NVB_SYS_GUID, "alt-boot-volume", macos_val};
    struct nvram_commit_req q = {.tag = "altboot", .hint = "altboot", .vars = &v, .n = 1, .token = token,
                                 .own_token = own_token};
    struct out o;
    int rc;

    buf[0] = 0;
    *r = (struct bootmac_restart){.bank = -1, .why = ""};
    if (bootvol_scan(scan, sizeof scan) || !macos_val[0]) {
        o = (struct out){buf, max, 0};
        pr(&o, "altboot: STOP, bootvol does not name exactly one macOS candidate (run bootvol)\n");
        return ab_fail(r, BOOTMAC_RM_STOP, scan_why(scan));
    }
    rc = nvram_commit(&q, buf, max, r);
    if (rc == BOOTMAC_RM_NOOP)
        return 0; /* r->bank stays -1: nothing was written */
    if (!rc && r->bank >= 0) {
        o = (struct out){buf, max, strlen(buf)};
        pr(&o, "altboot: monitor reboot boots macOS once; the boot after it returns to OpenBoot\n");
    }
    return rc;
}

int bootmac_cmd_altboot(u64 token, char *buf, size_t max)
{
    struct bootmac_restart unused;

    return altboot(token, false, buf, max, &unused) ? -1 : 0;
}

int bootmac_restart_macos(char *buf, size_t max, struct bootmac_restart *r)
{
    return altboot(0, true, buf, max, r);
}
