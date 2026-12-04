/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The firmware's side of obslot_boot.h (obslot_boot_hw.h). */

#include "obslot_boot_hw.h"
#include "adt.h"
#include "dbg/dbg_region.h"
#include "fdpkg.h"
#include "lifeline_gpt.h"
#include "memory.h"
#include "nvme_s1.h"
#include "ob_menu.h"
#include "ob_settings.h"
#include "obslot_boot.h"
#include "sideload_main.h"
#include "sideload_rec.h"
#include "string.h"
#include "uefi_launch.h"
#include "utils.h"
#include "xnuboot.h"

/* The active-namespace count is read by S1 (nvme_s1_nn: Identify CNS 2, an admin read only). That is the one wired source, so the marker is defined here and
 * nowhere else; the dual decision below takes nn from it and never from OBSLOT_NN_ASSUMED. */
#define OBSLOT_NN_VERIFIED 1

_Static_assert(SL_REC_OFF + SL_REC_SIZE <= OBSLOT_FWD_REC_OFF && OBSLOT_FWD_REC_OFF + OBSLOT_FWD_REC_SIZE <= 0x4000, "the forward record lies behind the handover record in the page");
_Static_assert(DBG_SLOTFWD_SIZE == OBSLOT_REGION_SIZE, "the forward area holds one slot region");
_Static_assert(DBG_SLOTFWD_OFF >= DBG_MTP_STATE_OFF + DBG_MTP_STATE_SIZE && DBG_SLOTFWD_OFF + DBG_SLOTFWD_SIZE <= DBG_PARK_OFF && DBG_SLOTFWD_OFF >= DBG_MTP_OFF,
               "the forward area lies in the part of the debug region a start does not clear, clear of the MTP state and the park page");

static struct ob_accept g_accept;
static bool g_accept_set;
static bool g_init;
static u8 g_vgid[16];
static bool g_vgid_ok;
#if OB_DUAL_ENFORCE
static char g_dual_why[80];
#endif

static u8 *fwd_rec_page(void)
{
    return (u8 *)(uintptr_t)(boot_args_addr + OBSLOT_FWD_REC_OFF);
}

static u8 *fwd_area(void)
{
    return (u8 *)(uintptr_t)(DBG_REGION_BASE + DBG_SLOTFWD_OFF);
}

/* /chosen apfs-preboot-uuid (the text of OpenBoot's volume group id, bootmac.c) as the GUID-order bytes mkslot.py writes */
static bool chosen_vgid(u8 out[16])
{
    int chosen = adt_path_offset(adt, "/chosen");
    const u8 *p;
    u32 len = 0;
    char txt[40];

    p = chosen < 0 ? NULL : adt_getprop(adt, chosen, "apfs-preboot-uuid", &len);
    if (!p || len < 36 || len >= sizeof txt)
        return false;
    memcpy(txt, p, len);
    txt[len] = 0;
    return ll_gpt_parse_guid(txt, out);
}

void obslot_boot_hw_init(void)
{
    struct obslot_boot_in in = {0};
    const struct fdpkg_hdr *h = NULL;
    u64 base;
    char text[256];
    bool sideloaded;

    if (g_init)
        return;
    g_init = true;
    g_vgid_ok = chosen_vgid(g_vgid);
    in.chosen_vgid = g_vgid_ok ? g_vgid : NULL;
    sideloaded = sideload_inherited();
    in.sideloaded = sideloaded;
    /* this image's own package: only a v2 header that passes every check names a slot region */
    if (fdpkg_peek_fd_base(_payload_start, FDPKG_PKG_SIZE, &base) == FDPKG_OK && fdpkg_check_hdr(_payload_start, FDPKG_PKG_SIZE, base, &h) == FDPKG_OK && h) {
        in.own = fdpkg_slot(h);
        in.own_avail = in.own ? obslot_own_avail(h->slot_size) : 0;
    }
    if (sideloaded) {
        in.fwd = fwd_area();
        in.fwd_avail = DBG_SLOTFWD_SIZE;
        in.fwd_rec = fwd_rec_page();
    }
    obslot_boot_init(&in);
    if (sideloaded) { /* once: a later boot of this page is not a handover */
        memset(fwd_rec_page(), 0, OBSLOT_FWD_REC_SIZE);
        dc_civac_range(fwd_rec_page(), OBSLOT_FWD_REC_SIZE);
    }
    obslot_boot_describe(text, sizeof text);
    printf("%s", text);
#if OB_GATE_IGNORE_PARENT_SLOT
    if (sideloaded)
        printf("obslot: parent slot IGNORED (gate build)\n");
#endif
    if (!g_vgid_ok)
        printf("obslot: /chosen apfs-preboot-uuid is missing or not a UUID\n");
}

void obslot_boot_hw_forward(void)
{
    u8 rec[OBSLOT_FWD_REC_SIZE];
    u32 n = obslot_boot_forward(fwd_area(), DBG_SLOTFWD_SIZE, rec);

    memcpy(fwd_rec_page(), rec, sizeof rec);
    if (n)
        dc_civac_range(fwd_area(), n);
    dc_civac_range(fwd_rec_page(), OBSLOT_FWD_REC_SIZE);
    sysop("dsb sy");
    printf("sideload: slot forward: %s\n", n ? "the install slot is left for the next image" : "no authoritative slot to leave");
}

int obslot_boot_hw_window(const char *path, int old_rc, const char **why, struct med_window *w, struct med_window *w2, bool old_has_win2, u64 nsze, u32 lba_bytes,
                          const u8 *idns)
{
    struct obslot_shadow sh;
    struct nvme_geom geo;
    enum obslot_src src;
    const struct obslot_view *slot;
    char line[200];

    obslot_boot_hw_init();
    slot = obslot_boot_shadow_view(&src);
    memset(&geo, 0, sizeof geo);
    geo.nsze = nsze;
    geo.lba_bytes = lba_bytes;
#if OB_DUAL_ENFORCE
    geo.nn = nvme_s1_nn(); /* 0 when unread: derive_window refuses `nn`, as for two namespaces */
#else
    geo.nn = nvme_s1_nn() ? nvme_s1_nn() : OBSLOT_NN_ASSUMED; /* shadow: the real count when S1 has it, else the assumption */
#endif
    geo.nsid = 1; /* NVME_S1_NSID: the namespace S1 identified and read the GPT from */
    if (idns) {
        memcpy(geo.nguid, idns + 104, 16);
        memcpy(geo.eui64, idns + 120, 8);
    }
    {
        /* the stored accept digest, read once and used for this decision only; a slot that is not authoritative is never offered or accepted */
        u8 nv[OB_APPLE_ACCEPT_LEN];
        bool have_nv = ob_settings_boot_apple_accept(nv);
        const struct obslot_view *aslot = src == OBSLOT_SRC_MEASURED || src == OBSLOT_SRC_PARENT ? slot : NULL;

        ob_menu_accept_eval(&g_accept, aslot, nvme_s1_gpt_view(), &geo, g_vgid_ok ? g_vgid : NULL, have_nv ? nv : NULL, sizeof nv);
        g_accept_set = true;
        obslot_shadow_eval(&sh, old_rc, old_rc ? *why : "", old_rc ? NULL : w, old_rc ? NULL : w2, old_has_win2, slot, src, nvme_s1_gpt_view(), &geo,
                       g_vgid_ok ? g_vgid : NULL);
        if (have_nv && aslot)
            obslot_shadow_accept(&sh, aslot, nvme_s1_gpt_view(), &geo, g_vgid_ok ? g_vgid : NULL, nv, sizeof nv);
    }
    if (g_accept.state != OBAC_NONE)
        printf("accept: %s why=%s diffs=%d\n", g_accept.state == OBAC_OFFER ? "offer" : g_accept.state == OBAC_ACCEPTED ? "accepted" : "not-offered", g_accept.why, g_accept.ndiff);
    obslot_shadow_format(line, sizeof line, &sh, path);
    printf("%s", line);
#if OB_DUAL_ENFORCE
    {
        struct med_window dw, dw2;
        char dwhy[64];
        bool open = obslot_dual_decide(&sh, &dw, &dw2, dwhy, sizeof dwhy);

        obslot_dual_format(line, sizeof line, &sh, open);
        printf("%s", line);
        if (open) {
            obslot_boot_latch(&dw, &dw2);
        } else {
            printf("dual: %s\n", dwhy);
            snprintf(g_dual_why, sizeof g_dual_why, "dual: %s", dwhy);
            *why = g_dual_why;
            memset(w, 0, sizeof *w);
            if (w2)
                memset(w2, 0, sizeof *w2);
            obslot_boot_latch(NULL, NULL);
            return -1;
        }
        return old_rc;
    }
#else
#ifndef NVME_NO_WRITE
    obslot_boot_latch(old_rc ? NULL : w, old_rc ? NULL : w2); /* shadow: the latch holds the old check's window; nothing asks it unless NVME_WLATCH=1 */
#endif
    return old_rc;
#endif
}

const struct ob_accept *obslot_boot_hw_accept(void)
{
    return g_accept_set ? &g_accept : NULL;
}
