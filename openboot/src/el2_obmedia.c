/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The RAM media loader (OBMEDIA=1, ): \OBMEDIA\MEDIA.000.. and DRIVER.IMG from the boot stick into the top of the UEFI
 * window, before the launch. The plan is the pure obmedia.c. EL2 holds the RAM until the machine resets; the stick holds nothing. */

#include "el2_obmedia.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_util.h"
#include "obmedia.h"
#include "openboot_uefi_storage.h"
#include "openboot_usb_handover.h"
#include "string.h"
#include "ui.h"
#include "utils.h"

#define DIR_PATH    "/OBMEDIA"
#define DRIVER_PATH "/OBMEDIA/DRIVER.IMG"
#define MEDIA_PATH  DIR_PATH "/MEDIA.000"
#define PIECE       (1u << 20) /* one read call: the readers return int */
#define PROGRESS_US 5000000    /* one console line per 5 s of loading */
#define UI_STEP     24         /* the Windows entry shows the progress every 16 MiB */

static struct obm_plan g_plan;
static bool g_loading; /* a load runs: the UI tick inside it must not start a second one */
static u64 g_top; /* the window top the reservation was cut from */
static struct {
    u64 total, done, t0, last; /* bytes to load and loaded, ticks at the start and at the last line */
    u64 crc_ticks;             /* ticks spent in the CRC */
} g_prog;

struct scan {
    struct openboot_uefi_volume *vol;
    struct obm_chunk chunk[OBM_MAX_CHUNKS + 1];
};

static bool file_size(struct openboot_uefi_volume *vol, const char *path, u64 *bytes)
{
    int dir = 0;

    return openboot_uefi_volume_stat(vol, path, bytes, &dir) == 0 && !dir;
}

/* "/OBMEDIA/MEDIA.<i>", three decimal digits */
static void media_path(char path[sizeof MEDIA_PATH], u32 i)
{
    memcpy(path, MEDIA_PATH, sizeof MEDIA_PATH);
    path[sizeof MEDIA_PATH - 4] = '0' + i / 100;
    path[sizeof MEDIA_PATH - 3] = '0' + i / 10 % 10;
    path[sizeof MEDIA_PATH - 2] = '0' + i % 10;
}

static bool chunk_exists(void *ctx, u32 i, u64 *bytes)
{
    struct scan *s = ctx;
    char path[sizeof MEDIA_PATH];

    if (i > 999)
        return false;
    media_path(path, i);
    if (!file_size(s->vol, path, bytes))
        return false;
    if (i <= OBM_MAX_CHUNKS)
        s->chunk[i].bytes = *bytes;
    return true;
}

/* After each piece, before the next USB command: the debug core sees the main core alive, the screen and the USB tick run, and a
 * line says how far the load is. Only the load calls it, which is before the launch. */
static void progress(u32 n)
{
    u64 now = get_ticks(), us = ticks_to_usecs(now - g_prog.t0);
    char text[40];

    main_checkpoint();
    if (ticks_to_usecs(now - g_prog.last) >= PROGRESS_US) {
        g_prog.last = now;
        printf(OBM_PROGRESS_FMT, (unsigned long long)(g_prog.done >> 20), (unsigned long long)(g_prog.total >> 20),
               (unsigned long long)(us ? (g_prog.done >> 20) * 1000000 / us : 0));
    }
    if (g_prog.done >> UI_STEP != (g_prog.done - n) >> UI_STEP) {
        snprintf(text, sizeof text, "Loading media %llu of %llu MiB", (unsigned long long)(g_prog.done >> 20),
                 (unsigned long long)(g_prog.total >> 20));
        ui_entry_set(UIB_USB, 0, text); /* off while loading: a click or the timer would launch into the half-filled reservation */
    }
    ui_tick();
}

/* The file into RAM at dst, its CRC chained into *crc. False on a short or failed read. */
static bool read_into(struct openboot_uefi_volume *vol, const char *path, u64 bytes, u8 *dst, u32 *crc)
{
    for (u64 off = 0; off < bytes; off += PIECE) {
        u32 n = bytes - off < PIECE ? (u32)(bytes - off) : PIECE;

        if (openboot_uefi_volume_read_file(vol, path, off, dst + off, n) != (int)n)
            return false;
        u64 t = get_ticks();
        *crc = dbg_crc32(*crc, dst + off, n);
        g_prog.crc_ticks += get_ticks() - t;
        g_prog.done += n;
        progress(n);
    }
    return true;
}

static bool load(struct openboot_uefi_volume *vol, const struct scan *s, const struct obm_plan *p)
{
    u8 *dst = (u8 *)(uintptr_t)p->base;
    u32 crc0 = 0, crc1 = 0;
    u64 t0 = get_ticks(), us0, us1, usc;
    u32 cmds;

    g_prog.total = p->lun0_bytes + p->lun1_bytes;
    g_prog.done = g_prog.crc_ticks = 0;
    cmds = usb_raw_boot_commands();
    g_prog.t0 = g_prog.last = t0;
    for (u32 i = 0; i < p->n_chunks; i++) {
        char path[sizeof MEDIA_PATH];

        media_path(path, i);
        if (!read_into(vol, path, s->chunk[i].bytes, dst, &crc0))
            return false;
        dst += s->chunk[i].bytes;
    }
    us0 = ticks_to_usecs(get_ticks() - t0);
    t0 = get_ticks();
    if (!read_into(vol, DRIVER_PATH, p->lun1_bytes, dst, &crc1))
        return false;
    us1 = ticks_to_usecs(get_ticks() - t0);
    printf(OBM_LUN0_FMT, (unsigned long long)(p->lun0_bytes >> 20), (unsigned long long)(us0 / 1000000),
           (unsigned long long)(us0 / 10000 % 100), crc0);
    printf(OBM_LUN1_FMT, (unsigned long long)(p->lun1_bytes >> 10), (unsigned long long)(us1 / 1000000),
           (unsigned long long)(us1 / 10000 % 100), crc1);
    usc = ticks_to_usecs(g_prog.crc_ticks);
    printf(OBM_LOAD_FMT, (unsigned long long)(g_prog.total >> 20), (unsigned long long)((us0 + us1) / 1000000),
           (unsigned long long)((us0 + us1) / 10000 % 100), usb_raw_boot_commands() - cmds,
           (unsigned long long)(usc / 1000000), (unsigned long long)(usc / 10000 % 100));
    return true;
}

/* The load with the Windows entry off and a nested reserve refused; the entry is back on, with a line, on success and on failure. */
static bool load_guarded(struct openboot_uefi_volume *vol, const struct scan *s, const struct obm_plan *p)
{
    bool ok;

    g_loading = true;
    ui_entry_set(UIB_USB, 0, "Loading media");
    ok = load(vol, s, p);
    g_loading = false;
    ui_entry_set(UIB_USB, 1, ok ? "Media loaded" : "Media load failed");
    return ok;
}

int el2_obmedia_reserve(u64 win_base, u64 *win_size)
{
    static struct scan s;
    struct openboot_uefi_volume *vol;
    struct obm_plan p;
    u64 size = 0;
    int dir = 0, rc;

    if (g_loading) {
        printf(OBM_REFUSED_FMT, "busy");
        return -1;
    }
    if (g_plan.size) {
        if (win_base + *win_size != g_top) {
            printf(OBM_REFUSED_FMT, "window-moved");
            return -1;
        }
        *win_size = g_plan.base - win_base;
        return 0;
    }
    vol = usb_raw_boot_volume();
    if (!vol || openboot_uefi_volume_stat(vol, DIR_PATH, &size, &dir) || !dir) {
        printf(OBM_NONE_LINE);
        return 0;
    }
    s.vol = vol;
    memset(s.chunk, 0, sizeof s.chunk);
    if (!file_size(vol, DRIVER_PATH, &size))
        size = 0;
    rc = obm_plan_make(chunk_exists, &s, size, win_base, *win_size, &p);
    if (rc < 0) {
        printf(OBM_REFUSED_FMT, obm_reason(rc));
        return rc;
    }
    if (!load_guarded(vol, &s, &p)) {
        printf(OBM_REFUSED_FMT, "read-error");
        return -1;
    }
    printf(OBM_RESERVED_FMT, (unsigned long long)p.base, (unsigned long long)p.size);
    g_top = win_base + *win_size;
    g_plan = p;
    *win_size = p.base - win_base;
    return 0;
}

bool el2_obmedia_range(u64 *base, u64 *size)
{
    if (!g_plan.size)
        return false;
    *base = g_plan.base;
    *size = g_plan.size;
    return true;
}

bool el2_obmedia_luns(u64 *base, u64 *lun0_bytes, u64 *lun1_bytes)
{
    if (!g_plan.size)
        return false;
    *base = g_plan.base;
    *lun0_bytes = g_plan.lun0_bytes;
    *lun1_bytes = g_plan.lun1_bytes;
    return true;
}
