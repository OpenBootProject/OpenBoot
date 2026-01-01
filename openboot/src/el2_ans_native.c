/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See el2_ans_native.h. */

#include "el2_ans_native.h"
#include "adt.h"
#include "ans_native.h"
#include "arm_cpu_regs.h"
#include "el2_guest_cfg.h" /* el2_resume_elr */
#include "el2_mmio.h"
#include "el2_usbpt.h" /* el2_usbpt_add_level_row: the completion line is a row of the AIC-to-vGIC forwarder, USBPT or not */
#ifdef ANS_NATIVE_CRC
#include "fdpkg.h"
#include "malloc.h"
#endif
#include "lifeline.h"
#include "nvme.h"
#include "nvme_med_guard.h"
#include "nvme_s1.h"
#include "nvme_window_cfg.h"
#include "obslot_boot_hw.h"
#include "string.h"
#include "utils.h"

static struct ansn_info g_info __attribute__((aligned(4096)));
static u8 g_pad[4096 - sizeof(struct ansn_info) % 4096]; /* the page is read as zeros behind the record */
static bool g_ready, g_released, g_audit_ok; /* g_audit_ok: the GPT audit of the last prepare accepted the layout */
static u32 g_rd, g_wr; /* guest accesses of the info page */
static char g_why[32] = "not prepared";

bool el2_ans_native_ready(void)
{
    return g_ready;
}

bool el2_ans_native_window_ok(const char **reason)
{
    if (reason)
        *reason = g_why;
    return g_ready && g_audit_ok;
}

/* The completion line: /arm-io/ans interrupts[nvme-interrupt-idx] (AIC 2338 on Mac17,8; raised with an IEN CQ, run c051704). True when the forwarder
 * has a row that raises EL2_ANS_NATIVE_INTID for it. */
static bool native_irq_row(int node)
{
    u32 idx = 0, len = 0, vec;
    const u8 *p = adt_getprop(adt, node, "interrupts", &len);

    if (ADT_GETPROP(adt, node, "nvme-interrupt-idx", &idx) < 0 || !p || len < 4 * (idx + 1))
        return false;
    p += 4 * idx;
    vec = p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24);
    if (el2_usbpt_add_level_row(vec, EL2_ANS_NATIVE_INTID, USBPT_OWN_ANS) < 0)
        return false;
    printf("ans-native: completion line AIC %u -> SPI %u (level, forwarded)\n", vec, EL2_ANS_NATIVE_INTID);
    return true;
}

#ifdef ANS_NATIVE_CRC
/* Test images: the CRC32 (zlib) of 1 MiB at four places of the disk, read by EL2 before the release: for the guest's rdbench --crc to be compared with,
 * and to be compared between boots around a write test. 0 is the GPT and the head of the first Apple partition, 1 GiB lies in the APFS container, 700 GiB
 * in the Windows partition, 931 GiB in the last Apple partition (Recovery). */
static void native_crc(u64 nsze, u32 lba_bytes)
{
    static const u64 at_gib[4] = {0, 1, 700, 931};
    u8 *buf = memalign(4096, 1024 * 1024);

    if (!buf || lba_bytes != 4096)
        return;
    for (u32 k = 0; k < 4; k++) {
        u64 lba = (at_gib[k] << 30) / 4096;
        bool ok = lba + 256 <= nsze;

        for (u32 i = 0; ok && i < 256; i++)
            ok = nvme_read(1, lba + i, buf + i * 4096);
        if (ok)
            printf("ans-native: crc offset-gib=%lu bytes=1048576 crc32=0x%08x\n", at_gib[k], fdpkg_crc32(buf, 1024 * 1024));
        else
            printf("ans-native: crc offset-gib=%lu not read\n", at_gib[k]);
    }
    free(buf);
}
#endif

bool el2_ans_native_prepare(void)
{
    struct med_window_cfg wc = {.first = NVME_WINDOW_FIRST,
                                .last = NVME_WINDOW_LAST,
                                .disk_guid = NVME_WINDOW_DISK_GUID,
                                .esp = NVME_WINDOW_ESP_GUID,
                                .win = NVME_WINDOW_WIN_GUID,
                                .msr = NVME_WINDOW_MSR_GUID,
                                .winre = NVME_WINDOW_WINRE_GUID,
                                .apple_digest = NVME_WINDOW_APPLE_DIGEST,
                                .apple_count = NVME_WINDOW_APPLE_COUNT};
    struct med_window w = {0};
    struct ansn_info i = {0};
    const char *why = "";
    const u8 *idns = nvme_s1_idns_page();
    int path[8], spath[8];
    u64 nsze = 0, mask = 0;
    u32 lbads = 0;
    int node, iop, wrc;

    (void)g_pad;
    g_ready = g_audit_ok = false;
    memset(&g_info, 0, sizeof(g_info));
    if (g_released) {
        strncpy(g_why, "released", sizeof(g_why) - 1);
        return false;
    }
    if (!nvme_is_initialized() || !idns || !nvme_s1_geometry(&nsze, &lbads) || (lbads != 9 && lbads != 12)) {
        strncpy(g_why, "s1 not up", sizeof(g_why) - 1);
        printf("ans-native: off, S1 is not up\n");
        return false;
    }
    node = adt_path_offset_trace(adt, "/arm-io/ans", path);
    if (node < 0 || adt_get_reg(adt, path, "reg", 0, &i.asc_pa, NULL) < 0 || adt_get_reg(adt, path, "reg", 9, &i.nvme_pa, NULL) < 0 ||
        adt_path_offset_trace(adt, "/arm-io/sart-ans", spath) < 0 || adt_get_reg(adt, spath, "reg", 0, &i.sart_pa, NULL) < 0) {
        strncpy(g_why, "adt", sizeof(g_why) - 1);
        printf("ans-native: off, the ADT does not name the ANS and SART registers\n");
        return false;
    }
    iop = adt_first_child_offset(adt, node);
    if (iop >= 0)
        ADT_GETPROP(adt, iop, "asc-dram-mask", &mask); /* absent: 0, as rtkit.c */
    i.magic = ANSN_MAGIC;
    i.version = ANSN_VERSION;
    i.hw_tags = ANSN_MAX_HW_TAGS;
    i.lba_bytes = 1u << lbads;
    i.mdts_bytes = 1024u * 1024u;
    i.sart_version = 4;
    i.queue_entries = ANSN_QUEUE_ENTRIES;
    i.nsze = nsze;
    i.asc_dram_mask = mask;
    nvme_s1_gpt_backup(&i.gpt_bak_first, &i.gpt_bak_last);
    memcpy(i.nguid, idns + 104, 16);
    memcpy(i.eui64, idns + 120, 8);
    wc.lba_bytes = i.lba_bytes;
    wrc = nvme_s1_gpt_window(&wc, &w, &why);
#ifdef ANS_NATIVE_WINDOW_SCRATCH
    if (wrc == 0) { /* the audit passed: the window becomes the scratch partition alone, found by its GUID at its known LBAs */
        static const u8 guid[16] = NVME_WINDOW_SCRATCH_GUID;
        const struct gpt_view *v = nvme_s1_gpt_view();
        bool found = false;

        for (u32 k = 0; v && k < GPT_MAX_ENTRIES; k++)
            if (!memcmp(v->e[k].uniq, guid, 16) && v->e[k].first == NVME_WINDOW_SCRATCH_FIRST && v->e[k].last == NVME_WINDOW_SCRATCH_LAST)
                found = true;
        if (found) {
            w.first = NVME_WINDOW_SCRATCH_FIRST;
            w.last = NVME_WINDOW_SCRATCH_LAST;
        } else {
            wrc = -1;
            why = "no scratch entry";
        }
    }
#endif
#ifndef ANS_NATIVE_WINDOW_SCRATCH
    if (wrc == 0) { /* the Windows window plus the OBLLLOG partition (maintainer decision: our own log volume is writable): a second window, only for the entry found by GUID at its exact LBAs
                     * after the whole-disk audit (which has already compared the digest of the Apple-set slots, OBLLLOG among them) */
        static const u8 guid[16] = NVME_WINDOW_SCRATCH_GUID;
        const struct gpt_view *v = nvme_s1_gpt_view();

        for (u32 k = 0; v && k < GPT_MAX_ENTRIES; k++)
            if (!memcmp(v->e[k].uniq, guid, 16) && v->e[k].first == NVME_WINDOW_SCRATCH_FIRST && v->e[k].last == NVME_WINDOW_SCRATCH_LAST &&
                (NVME_WINDOW_SCRATCH_FIRST > w.last || NVME_WINDOW_SCRATCH_LAST < w.first)) { /* disjoint from the first window */
                i.win2_first = NVME_WINDOW_SCRATCH_FIRST;
                i.win2_last = NVME_WINDOW_SCRATCH_LAST;
            }
    }
#endif
    { /* shadow: the install slot's derive_window beside the old check, printed; the old check decides (dual build: both must agree) */
        struct med_window ow2 = {.first = i.win2_first, .last = i.win2_last, .enabled = i.win2_last != 0};

        wrc = obslot_boot_hw_window(
#ifdef ANS_NATIVE_WINDOW_SCRATCH
            "ans-native-scratch",
#else
            "ans-native",
#endif
            wrc, &why, &w, &ow2, true, nsze, i.lba_bytes, idns);
        if (wrc != 0)
            i.win2_first = i.win2_last = 0;
    }
    if (wrc == 0) {
        i.win_first = w.first;
        i.win_last = w.last;
#ifndef NVME_NO_WRITE
        i.flags |= ANSN_F_WRITE_ENABLED; /* only a write build, and only with a window the audit of this boot accepted */
#endif
    }
    if (native_irq_row(node))
        i.flags |= ANSN_F_IRQ;
#ifdef ANS_NATIVE_CRC
    native_crc(nsze, i.lba_bytes);
#endif
    g_info = i;
    g_ready = true;
    g_audit_ok = wrc == 0;
    strncpy(g_why, wrc == 0 ? "ok" : why, sizeof(g_why) - 1);
    printf("ans-native: info nsze=0x%lx lba=%u tags=%u asc=0x%lx nvme=0x%lx sart=0x%lx dram-mask=0x%lx\n", i.nsze, i.lba_bytes, i.hw_tags, i.asc_pa, i.nvme_pa,
           i.sart_pa, i.asc_dram_mask);
    if (wrc == 0)
        printf("ans-native: window%s first=0x%lx last=0x%lx %s\n",
#ifdef ANS_NATIVE_WINDOW_SCRATCH
               " (scratch partition only)",
#else
               "",
#endif
               i.win_first, i.win_last,
               (i.flags & ANSN_F_WRITE_ENABLED) ? "enabled" : "ok (not enabled: NO_WRITE build)");
    if (wrc == 0 && i.win2_last)
        printf("ans-native: window 2 (OBLLLOG) first=0x%lx last=0x%lx\n", i.win2_first, i.win2_last);
    else
        printf("ans-native: window REFUSED %s: the drivers get no write window\n", why);
    return true;
}

bool el2_ans_native_release(void)
{
    bool ok;

    if (g_released || !nvme_is_initialized())
        return true;
    ok = nvme_release_light(NVME_RELEASE_QUIESCE);
    g_released = true;
    printf("ans-native: released (quiesce) %s: EL2 does not touch the ANS again in this boot\n", ok ? "ok" : "WITH A FAILED STEP");
    if (!ok) { /* a controller in an unknown state is not handed to a driver: the page goes back to magic 0 */
        g_ready = false;
        memset(&g_info, 0, sizeof(g_info));
        strncpy(g_why, "release failed", sizeof(g_why) - 1);
    }
    return ok;
}

enum el2_vgic_abort_result el2_ans_native_handle_dabort(struct el2_frame *f)
{
    struct el2_mmio_access acc;
    u64 ipa, val = 0;
    u32 off;

    if (!el2_abort_ipa(f, &ipa) || ipa < ANSN_INFO_IPA || ipa >= ANSN_INFO_IPA + 4096)
        return EL2_VGIC_NOT_MINE;
    if (!el2_mmio_decode(f->esr, &acc))
        return EL2_VGIC_GUEST_FAULT; /* a load/store that cannot be decoded is not answered */
    off = (u32)(ipa - ANSN_INFO_IPA);
    if (acc.write) {
        __atomic_fetch_add(&g_wr, 1, __ATOMIC_RELAXED); /* read-only: the store is dropped */
        if (acc.size == 4 && off >= ANSN_GSTAT && off < ANSN_GSTAT + 4 * ANSN_GSTAT_SLOTS && !(off & 3)) {
            char line[64];
            int n = snprintf(line, sizeof(line), "ans-native: gstat %u 0x%x\n", (off - ANSN_GSTAT) / 4,
                             acc.rt == 31 ? 0u : (u32)f->x[acc.rt]);

            if (n > 0)
                lifeline_log_write(line, (size_t)n); /* the RAM ring `monitor log` reads; a handful of writes per boot */
        }
    } else {
        __atomic_fetch_add(&g_rd, 1, __ATOMIC_RELAXED);
        if (off + acc.size <= sizeof(g_info))
            memcpy(&val, (const u8 *)&g_info + off, acc.size); /* written once before the launch, never after */
        if (acc.rt != 31)
            f->x[acc.rt] = el2_mmio_extend(val, acc.size, acc.sign_extend, acc.wide);
    }
    f->elr = el2_resume_elr(f->esr, f->elr);
    return EL2_VGIC_EMULATED;
}

void el2_ans_native_status(char *out, u32 max)
{
    snprintf(out, max, "ans-native: ready=%u released=%u window=%s flags=0x%x info-rd=%u info-wr=%u\n", g_ready, g_released, g_why, g_info.flags, g_rd, g_wr);
}
