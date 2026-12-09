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

_Static_assert(SL_REC_OFF + SL_REC_SIZE <= OBSLOT_FWD_REC_OFF && OBSLOT_FWD_REC_OFF + OBSLOT_FWD_REC_SIZE <= 0x4000, "the forward record lies behind the handover record in the page");
_Static_assert(DBG_SLOTFWD_SIZE == OBSLOT_REGION_SIZE, "the forward area holds one slot region");
_Static_assert(DBG_SLOTFWD_OFF >= DBG_MTP_STATE_OFF + DBG_MTP_STATE_SIZE && DBG_SLOTFWD_OFF + DBG_SLOTFWD_SIZE <= DBG_PARK_OFF && DBG_SLOTFWD_OFF >= DBG_MTP_OFF,
               "the forward area lies in the part of the debug region a start does not clear, clear of the MTP state and the park page");

static struct ob_accept g_accept;
static bool g_accept_set;
static bool g_init;
static u8 g_vgid[16];
static bool g_vgid_ok;
static char g_win_why[80];
static u32 g_win_esp_part; /* its number in the live partition array */
static u8 g_win_esp[16];   /* the ESP inside the derived window (derive's esp_out) of this boot's decision, zero when none */
static bool g_win_open;    /* this boot's decision opened a window */
static bool g_win_decided; /* obslot_boot_hw_window ran in this boot */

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
#if OB_SIDELOAD_OWN_PIN
    obslot_boot_ownpin_describe(text, sizeof text);
    printf("%s", text);
#endif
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

void obslot_boot_hw_withhold(void)
{
    memset(fwd_rec_page(), 0, OBSLOT_FWD_REC_SIZE);
    dc_civac_range(fwd_rec_page(), OBSLOT_FWD_REC_SIZE);
    sysop("dsb sy");
    printf("sideload: slot forward: withheld (noslot): the next image finds no install slot\n");
}

int obslot_boot_hw_window(const char *path, const char **why, struct med_window *w, struct med_window *w2, u64 nsze, u32 lba_bytes, const u8 *idns)
{
    struct obslot_window sh;
    struct nvme_geom geo;
    enum obslot_src src;
    const struct obslot_view *slot;
    struct med_window dw, dw2;
    char line[200];
    bool open;

    obslot_boot_hw_init();
    slot = obslot_boot_shadow_view(&src);
    memset(&geo, 0, sizeof geo);
    geo.nsze = nsze;
    geo.lba_bytes = lba_bytes;
    geo.nn = nvme_s1_nn(); /* the controller's NN, informational: the window is bound to NSID 1 and the others are no condition */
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
        obslot_window_eval(&sh, slot, src, nvme_s1_gpt_view(), &geo, g_vgid_ok ? g_vgid : NULL);
        if (have_nv && aslot)
            obslot_window_accept(&sh, aslot, nvme_s1_gpt_view(), &geo, g_vgid_ok ? g_vgid : NULL, nv, sizeof nv);
    }
    if (g_accept.state != OBAC_NONE)
        printf("accept: %s why=%s diffs=%d\n", g_accept.state == OBAC_OFFER ? "offer" : g_accept.state == OBAC_ACCEPTED ? "accepted" : "not-offered", g_accept.why, g_accept.ndiff);
    obslot_window_format(line, sizeof line, &sh, path);
    printf("%s", line);
    open = obslot_window_decide(&sh, &dw, &dw2, g_win_why, sizeof g_win_why);
    obslot_window_banner(line, sizeof line, &sh, open);
    printf("%s", line);
#ifdef OB_RELEASE_PROFILE
    obslot_release_banner(line, sizeof line, slot, &sh, open);
    printf("%s", line);
#endif
    memset(w, 0, sizeof *w);
    if (w2)
        memset(w2, 0, sizeof *w2);
    g_win_open = open;
    g_win_decided = true;
    memset(g_win_esp, 0, sizeof g_win_esp);
    g_win_esp_part = 0;
    if (!open) {
        *why = g_win_why;
#ifndef NVME_NO_WRITE
        obslot_boot_latch(NULL, NULL);
#endif
        return -1;
    }
    *w = dw;
    if (w2)
        *w2 = dw2;
    memcpy(g_win_esp, sh.res.esp, 16);
    g_win_esp_part = sh.res.esp_part;
#ifndef NVME_NO_WRITE
    obslot_boot_latch(&dw, &dw2); /* the window that stands: nothing asks the latch unless NVME_WLATCH=1 */
#endif
    return 0;
}

u32 obslot_boot_hw_window_esp_part(void)
{
    return g_win_open ? g_win_esp_part : 0;
}

bool obslot_boot_hw_window_decided(void)
{
    return g_win_decided;
}

bool obslot_boot_hw_window_esp(u8 esp[16])
{
    static const u8 zero[16] = {0};

    if (!g_win_open || !memcmp(g_win_esp, zero, 16))
        return false;
    memcpy(esp, g_win_esp, 16);
    return true;
}

const struct ob_accept *obslot_boot_hw_accept(void)
{
    return g_accept_set ? &g_accept : NULL;
}

/* the trackpad firmware's source (mtfw_src.h): the authoritative slot of this boot, measured or the parent's; the sideload shadow slot is never one */
#include "mtfw_src.h"
const struct obslot_view *mtfw_slot_view(void)
{
    obslot_boot_hw_init();
    return obslot_boot_get();
}
