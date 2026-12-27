/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "sideload_main.h"
#include "obslot_boot_hw.h"
#include "adt.h"
#include "boot_fail.h"
#include "cpu_regs.h"
#include "exception.h"
#include "fb.h"
#include "sideload_fault.h"
#include "dbg/dbg_config.h"
#include "dbg/dbg_core.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_park.h"
#include "dbg/dbg_region.h"
#include "dbg_hold.h"
#include "errno.h"
#include "fd_embed.h"
#include "heapblock.h"
#include "lifeline.h"
#include "memory.h"
#include "native_kis.h"
#include "smp.h"
#include "string.h"
#include "ui.h"
#include "uefi_launch.h"
#include "utils.h"
#include "vsprintf.h"
#include "wdt.h"
#include "xnuboot.h"
#if defined(TB_DP_VIDEO) || defined(OB_DCPX)
#include "dcpx/dcpx.h"
#endif

extern u8 _stack_top[]; /* the guard page below the main stack: unmapped (memory.c) */

/* chainload_asm.S: the relocation stub chainload_image already uses (copy 16 bytes, dc cvau, ic ivau, next; then br x4 with x0 left alone) */
extern u8 _chainload_stub_start[];
extern u8 _chainload_stub_end[];
extern u8 _vectors_start[];

#define STOP_QUIESCE_MS 1500 /* the debug core's drain is bounded at 500 ms; this is the main core's wait for it to say so */
#define STOP_PARK_MS    2000 /* from the go to the park routine's magic in the slot (the routine runs a dozen instructions after the go) */

static struct sl_window g_win;
static bool g_noslot; /* `sideload image ... noslot`: the handover leaves the next image no install slot */
/* How the debug core went down, for the handover record: its state, how long it took, and the core it is */
static u32 g_dbg_state = SL_DBG_NONE, g_dbg_ms, g_dbg_cpu, g_dbg_abi;
/* The staged image (sideload_image_stage), for the park pad check before the go */
static u64 g_pl_src, g_pl_len;
/* The new image: the record the previous image left */
static bool g_inherited;
static struct sl_rec g_rec;

/* The handover's stage (sideload_fault.h): 0 outside a handover. Read by the exception handler, which cannot take a lock. */
static volatile u32 g_stage;

void sideload_stage(u32 stage)
{
    if (stage != SL_ST_QUIESCE && !g_stage)
        return; /* main.c's next-stage steps are shared with other chainloads: only a handover that began here announces them */
    g_stage = stage;
    printf("sideload: stage %u %s\n", stage, sl_stage_name(stage));
}

void sideload_stage_end(void)
{
    g_stage = SL_ST_NONE;
}

u32 sideload_stage_now(void)
{
    return g_stage;
}

/* The panel: a dark red block over the top of the screen the display scans, the lines in the console font at a large scale, white on red; then everything halts.
 * Written with plain stores (the same ones the red bar of exc_fb_marker uses), no allocation, no lock. */
static void fault_draw(char lines[][SL_FAULT_LINE_LEN], u32 n)
{
    struct fail_surface s;
    const u8 *glyphs;
    u32 gw, gh, scale, chars = 0, pitch, bh, red;
    volatile u32 *px;

    if (!uefi_fail_surface(&s) || !s.base)
        return;
    red = s.white == 0x3fcff3fcU ? 0x2c000000U : 0x00b00000U; /* x2r10g10b10 or x8r8g8b8 */
    px = (volatile u32 *)(uintptr_t)s.base;
#ifdef OB_FAULT_PANEL
    if (!fb_font(&glyphs, &gw, &gh)) { /* before fb_init: the linked retina font (fb.c) */
        extern u8 _binary_build_font_retina_bin_start[];
        glyphs = _binary_build_font_retina_bin_start;
        gw = 16;
        gh = 32;
    }
    if (!gw || !gh || s.width < gw * 8) {
#else
    if (!fb_font(&glyphs, &gw, &gh) || !gw || !gh || s.width < gw * 8) {
#endif
        for (u32 y = 0; y < s.height / 4; y++)
            for (u32 x = 0; x < s.width; x++)
                px[(u64)y * s.stride + x] = red;
        return;
    }
    for (u32 i = 0; i < n; i++) {
        u32 l = 0;

        while (lines[i][l])
            l++;
        chars = l > chars ? l : chars;
    }
    scale = s.width / (gw * (chars + 2));
    scale = scale < 1 ? 1 : scale > 6 ? 6 : scale;
    pitch = gh * scale + gh * scale / 2;
#ifdef OB_FAULT_PANEL
    if ((n + 1) * pitch > s.height)
        pitch = gh * scale + gh * scale / 8;
#endif
    bh = (n + 1) * pitch;
    bh = bh > s.height ? s.height : bh;
    for (u32 y = 0; y < bh; y++)
        for (u32 x = 0; x < s.width; x++)
            px[(u64)y * s.stride + x] = red;
    for (u32 i = 0; i < n; i++) {
        u32 y0 = pitch / 2 + i * pitch;

        for (u32 c = 0; lines[i][c]; c++) {
            u8 ch = (u8)lines[i][c];
            const u8 *g;

            if (ch < 0x20 || ch >= 0x7f)
                ch = '?';
            g = glyphs + (u32)(ch - 0x20) * gw * gh;
            for (u32 yy = 0; yy < gh * scale; yy++) {
                for (u32 xx = 0; xx < gw * scale; xx++) {
                    u32 x = gw * scale / 2 + c * gw * scale + xx, y = y0 + yy;

                    if (x < s.width && y < s.height && g[(yy / scale) * gw + xx / scale] >= 0x80)
                        px[(u64)y * s.stride + x] = s.white;
                }
            }
        }
    }
    dc_civac_range((void *)(uintptr_t)s.base, (size_t)bh * s.stride * 4);
    asm volatile("dsb sy" ::: "memory");
}

#ifdef OB_FAULT_PANEL
extern const char *const openboot_version;
#define BF_ROWS 30
#define BF_COLS 104

/* Diagnostic builds (OB_FAULT_PANEL=1): an unguarded fault outside a handover draws ESR, FAR, ELR, registers and the tail of the boot log, then halts instead of rebooting. */
void boot_fault_halt(u64 *regs, u64 spsr, u64 elr, u64 esr, u64 far)
{
    static char lines[BF_ROWS + 1][SL_FAULT_LINE_LEN];
    static char fl[SL_FAULT_LINES][SL_FAULT_LINE_LEN];
    static char tail[4096];
    static volatile u32 once;
    struct sl_fault f = {.esr = esr, .far = far, .elr = elr, .spsr = spsr, .sctlr = in_el2() ? mrs(SCTLR_EL2) : mrs(SCTLR_EL1), .sp = (u64)regs + 256,
                         .lr = regs[30], .x = {regs[0], regs[1], regs[2], regs[3]}, .image_base = (u64)_base, .image_size = (u64)(_end - _base)};
    u32 n = 0, fn, len = 0, rows = 0, start;

    if (once) /* a fault while drawing: the first panel stays */
        for (;;)
            sysop("wfe");
    once = 1;
    fn = sl_fault_lines(&f, fl, SL_FAULT_LINES);
    n += (u32)(snprintf(lines[n], BF_COLS + 1, "OPENBOOT BOOT FAULT: halted, photograph this  cpu %lx  %s", mrs(MPIDR_EL1), openboot_version) > 0);
    for (u32 i = 2; i < fn; i++, n++)
        snprintf(lines[n], BF_COLS + 1, "%s", fl[i]);
    lines[n++][0] = 0;
    len = (u32)lifeline_log_tail(tail, sizeof(tail) - 1);
    /* walk back over the rows that fit: a row is a line or a BF_COLS piece of one */
    start = len;
    for (u32 col = 0; start; start--) {
        char c = tail[start - 1];

        if (c == '\n' || ++col > BF_COLS) {
            if (++rows >= BF_ROWS - n - 2)
                break;
            col = c != '\n';
        }
    }
    for (u32 i = start, col = 0; i < len && n < BF_ROWS; i++) {
        char c = tail[i];

        if (c == '[' && !strncmp(&tail[i], "[uptime ", 8)) {
            while (i < len && tail[i] != ']')
                i++;
            i++; /* and the space */
            continue;
        }
        if (c == '\r')
            continue;
        if (c == '\n' || col == BF_COLS) {
            lines[n++][col] = 0;
            col = 0;
            if (c == '\n')
                continue;
        }
        if (n < BF_ROWS) {
            lines[n][col++] = c;
            lines[n][col] = 0;
            if (i + 1 == len)
                n++;
        }
    }
    fault_draw(lines, n);
    wdt_disable(); /* else the watchdog iBoot armed takes the panel away; a fault in here ends at `once` */
    msr(DAIF, 0xf << 6);
    for (;;)
        sysop("wfe");
}
#endif

void sideload_fault_halt(u64 *regs, u64 spsr, u64 elr, u64 esr, u64 far)
{
    struct sl_fault f = {.stage = g_stage,
                         .esr = esr,
                         .far = far,
                         .elr = elr,
                         .spsr = spsr,
                         .sctlr = in_el2() ? mrs(SCTLR_EL2) : mrs(SCTLR_EL1),
                         .sp = (u64)regs + 256,
                         .lr = regs[30],
                         .x = {regs[0], regs[1], regs[2], regs[3]},
                         .image_base = (u64)_base,
                         .image_size = (u64)(_end - _base)};
    char lines[SL_FAULT_LINES][SL_FAULT_LINE_LEN];
    u32 n = sl_fault_lines(&f, lines, SL_FAULT_LINES);

    fault_draw(lines, n); /* the screen first: the console path below is what may have wedged */
    for (u32 i = 0; i < n; i++)
        printf("%s\n", lines[i]);
    msr(DAIF, 0xf << 6);
    for (;;)
        sysop("wfe");
}

void sideload_window_init(void)
{
    void *blk;

    if (hold_verdict != HOLD_DEBUG || g_win.size)
        return;
    blk = heapblock_alloc_aligned(SL_WINDOW_SIZE, SL_WINDOW_ALIGN);
    g_win = (struct sl_window){(u64)(uintptr_t)blk, SL_WINDOW_SIZE};
    printf("sideload: window 0x%lx+0x%lx (a heap block; the stub page is the last 0x%lx bytes)\n", g_win.base, g_win.size,
           (u64)SL_STUB_SIZE);
}

void sideload_window_get(u64 *base, u64 *size)
{
    *base = g_win.base;
    *size = g_win.size;
}

#define SL_VERIFY_WAIT_US 3000000 /* the debug core's answer: eight passes of its loop, a fraction of a millisecond each, normally */

/* The candidate block into the mailbox and the debug core asked to prove every page of it (dbg_mbox.h DBG_SLV_*): the block before the state, the state last. */
static void window_ask(const struct sl_window *w)
{
    volatile struct dbg_mbox *mb = dbg_mbox();

    mb->sl_base = w->base;
    mb->sl_size = w->size;
    sysop("dmb sy");
    mb->sl_vstate = DBG_SLV_ASK;
}

/* Waits for the debug core's DONE: an event in the mailbox, with a deadline in case the core is gone. */
static bool window_wait(void)
{
    volatile struct dbg_mbox *mb = dbg_mbox();
    u64 timeout = timeout_calculate(SL_VERIFY_WAIT_US);

    while (!timeout_expired(timeout)) {
        sysop("dmb ld");
        if (mb->sl_vstate == DBG_SLV_DONE)
            return true;
    }
    return false;
}

/* What the debug core made of the block it was asked about: the longest run of pages it could write, now in the mailbox's sl_base and sl_size. */
static struct sl_window window_verdict(void)
{
    volatile struct dbg_mbox *mb = dbg_mbox();

    sysop("dmb ld");
    printf("sideload: debug core probed %u pages of the block: %u bad (first 0x%lx, esr 0x%lx), longest writable run 0x%lx+0x%lx\n", mb->sl_vpages, mb->sl_vbad,
           mb->sl_vfirst, mb->sl_vesr, mb->sl_base, mb->sl_size);
    return (struct sl_window){mb->sl_base, mb->sl_size};
}

/* The debug core has answered a later ask (the wait ran out first): take its window, so the checks of `sideload fd` and `sideload image` use the one it writes. */
static void window_adopt(void)
{
    volatile struct dbg_mbox *mb = dbg_mbox();

    sysop("dmb ld");
    if (g_win.size && mb->sl_vstate == DBG_SLV_DONE)
        g_win = (struct sl_window){mb->sl_base, mb->sl_size};
}

void sideload_window_verify(void)
{
#ifndef DBG_INLINE /* inline mode has no second core: the main loop runs the debug loop and its pass proves the block, nobody can wait here for it */
    struct sl_verify v = {0};

    if (!g_win.size)
        return;
    for (;;) {
        struct sl_window got, use;
        enum sl_vact act;

        if (!window_wait()) {
            printf("sideload: the debug core did not answer the page probe of the window 0x%lx+0x%lx in %u ms: the window stays as taken\n", g_win.base,
                   g_win.size, SL_VERIFY_WAIT_US / 1000);
            return;
        }
        got = window_verdict();
        act = sl_verify_step(&v, &got, &use);
        if (act == SL_V_RETRY) {
            void *blk = heapblock_alloc_aligned(SL_WINDOW_SIZE, SL_WINDOW_ALIGN);

            printf("sideload: no run of 0x%lx bytes in the block 0x%lx+0x%lx; trying the heap block 0x%lx+0x%lx\n", (u64)SL_WINDOW_MIN, g_win.base, g_win.size,
                   (u64)(uintptr_t)blk, (u64)SL_WINDOW_SIZE);
            g_win = (struct sl_window){(u64)(uintptr_t)blk, SL_WINDOW_SIZE};
            window_ask(&g_win);
            continue;
        }
        if (act == SL_V_ACCEPT || (act == SL_V_FALLBACK && use.base == got.base && use.size == got.size)) {
            g_win = use;
            break;
        }
        /* the longest run was in an earlier block (FALLBACK) or there is none (NONE, an empty candidate): the debug core takes that as its window by proving it again */
        g_win = use;
        window_ask(&use);
        if (!window_wait()) {
            printf("sideload: the debug core did not answer the second page probe: no window\n");
            g_win = (struct sl_window){0, 0};
            return;
        }
        g_win = window_verdict();
        break;
    }
    printf("sideload: window 0x%lx+0x%lx, every page proved writable by the debug core (the stub page is the last 0x%lx bytes)\n", g_win.base, g_win.size,
           (u64)SL_STUB_SIZE);
    if (!g_win.size)
        printf("sideload: no window: no block of the heap has a writable run of 0x%lx bytes, the TADFU interface advertises none\n", (u64)SL_WINDOW_FLOOR);
#endif
}

static int refuse(char *msg, u32 max, const char *cmd, const char *why)
{
    snprintf(msg, max, "%s: refused: %s", cmd, why);
    return -EINVAL;
}

/* How much of the object the running image sits in is iBoot's or the chainload's to give: from the image's base to the first blob iBoot left behind
 * it, RTBuddySeg (chainplan.py running_size). 0 when the ADT does not name it. */
static u64 running_size(void)
{
    u64 v[2];
    int node = adt_path_offset(adt, "/chosen/memory-map");

    if (node < 0 || ADT_GETPROP_ARRAY(adt, node, "RTBuddySeg", v) < 0 || v[0] <= (u64)_base)
        return 0;
    return v[0] - (u64)_base;
}

int sideload_fd_stage(const struct dbg_mbox_req *r, char *msg, u32 max, struct sl_fd_plan *plan)
{
    u64 addr = r->arg[0], len = r->arg[1];
    u32 flags = r->arg[2], crc;
    const char *why;

    window_adopt();
    why = sl_range_check(&g_win, addr, len);
    if (why)
        return refuse(msg, max, "sideload fd", why);
    dc_civac_range((void *)addr, len); /* the debug core wrote these bytes: its lines are cleaned already, ours must not be stale */
    sysop("dsb sy");
    why = sl_fd_plan(&g_win, (const u8 *)addr, addr, len, plan);
    if (why)
        return refuse(msg, max, "sideload fd", why);
    why = sl_crc_check((const u8 *)addr, len, flags, (u32)r->arg[3], &crc);
    if (why)
        return refuse(msg, max, "sideload fd", why);
    if (!uefi_fd_base_is_free_ram(plan->fd_base) || dbg_ranges_overlap(plan->fd_base, plan->fd_size, g_win.base, g_win.size))
        return refuse(msg, max, "sideload fd", "the FD base is not free RAM by the carveout map");
    if (flags & SL_CHECK) {
        snprintf(msg, max, "sideload fd: check ok: %s fd=0x%lx+0x%lx entry=0x%lx fdcrc=0x%08x crc=0x%08x tag=%s",
                 plan->package ? "package" : "bare FD", plan->fd_base, plan->fd_size, plan->entry, plan->fd_crc, crc,
                 plan->tag[0] ? plan->tag : "-");
        return 0;
    }
    /* what fd_embed_stage does with the embedded FD: copy, then clean and invalidate to PoC so the guest's non-cached view and the debug core see it */
    memcpy((void *)plan->fd_base, plan->fd, plan->fd_size);
    dc_civac_range((void *)plan->fd_base, plan->fd_size);
    asm volatile("dsb sy\n\tisb" ::: "memory");
    fd_embed_note_sideload(plan->fd_crc, plan->tag[0] ? plan->tag : "sideload");
    snprintf(msg, max, "sideload fd: staged %s at 0x%lx+0x%lx entry=0x%lx fdcrc=0x%08x", plan->package ? "package" : "bare FD", plan->fd_base,
             plan->fd_size, plan->entry, plan->fd_crc);
    return 1;
}

int sideload_image_stage(const struct dbg_mbox_req *r, char *msg, u32 max)
{
    u64 addr = r->arg[0], len = r->arg[1], stub_size = _chainload_stub_end - _chainload_stub_start;
    u32 flags = r->arg[2], crc;
    struct sl_image_plan pl;
    const char *why;

#if defined(TB_DP_VIDEO) || defined(OB_DCPX)
    if (dcpx_attached()) /* launch latch (plan tb5-dp 2.6): dcpext0 still DMAs into this image's heap and reads its framebuffer */
        return refuse(msg, max, "sideload image", "dcpext session attached: reset first");
#endif
    window_adopt();
    why = sl_range_check(&g_win, addr, len);
    if (why)
        return refuse(msg, max, "sideload image", why);
    if (smp_secondaries_alive())
        return refuse(msg, max, "sideload image", "secondary cores are running: reboot first");
    if (uefi_prepare_attempted())
        return refuse(msg, max, "sideload image", "a UEFI prepare ran in this boot (it has side effects only a launch or a reboot ends): reboot first");
    dc_civac_range((void *)addr, len);
    sysop("dsb sy");
    if (flags & SL_KC) {
        struct sl_kc_info kc;

        why = sl_kc_image_plan(&g_win, (const u8 *)addr, addr, len, flags, (u64)_base, running_size(), boot_args_addr, (u64)_vectors_start - (u64)_base, &pl, &kc);
    } else if ((u64)_vectors_start != (u64)_base) {
        /* a plain image into a KC install: iBoot's RVBAR and the park pad are at the KC's +SL_KC_TEXT_EXEC_OFF, the plain image's vectors at +0 */
        why = "this image is the KC layout: push a KC image (`sideload image kc`), a plain image cannot be entered by the secondaries here";
    } else {
        why = sl_image_plan(&g_win, (const u8 *)addr, addr, len, flags, (u64)_base, running_size(), boot_args_addr, &pl);
    }
    if (why)
        return refuse(msg, max, "sideload image", why);
    why = sl_crc_check((const u8 *)addr, len, flags, (u32)r->arg[3], &crc);
    if (why)
        return refuse(msg, max, "sideload image", why);
    if (flags & SL_CHECK) {
        snprintf(msg, max, "sideload image: check ok: tag=%s len=0x%lx crc=0x%08x dst=0x%lx entry=0x%lx copy=0x%lx tail=0x%lx stub=0x%lx", pl.tag,
                 pl.len, crc, pl.dst, pl.entry, pl.copy_len, pl.tail, pl.stub);
        return 0;
    }
    g_pl_src = pl.src;
    g_pl_len = pl.len;
    g_noslot = (flags & SL_NOSLOT) != 0;
    /* the tail the stub copies after the image: zeros, so the new image does not find the old package header behind it */
    if (pl.tail) {
        memset((void *)(pl.src + pl.len), 0, pl.tail);
        dc_civac_range((void *)(pl.src + pl.len), pl.tail);
    }
    /* the stub, from a page nothing else uses: written through the caches, so cleaned to the point of unification and the instruction cache dropped,
     * as chainload_image does; the MMU shutdown cleans the rest */
    memcpy((void *)pl.stub, _chainload_stub_start, stub_size);
    dc_cvau_range((void *)pl.stub, stub_size);
    ic_ivau_range((void *)pl.stub, stub_size);
    asm volatile("dsb sy\n\tisb" ::: "memory");
    /* the registers of m1n1's chainload: x0 the boot args, x1 source, x2 destination, x3 length, x4 the entry */
    next_stage.entry = (generic_func *)pl.stub;
    next_stage.args[0] = pl.boot_args;
    next_stage.args[1] = pl.src;
    next_stage.args[2] = pl.dst;
    next_stage.args[3] = pl.copy_len;
    next_stage.args[4] = pl.entry;
    next_stage.restore_logo = false;
    snprintf(msg, max, "sideload image: handing over: tag=%s crc=0x%08x 0x%lx bytes to 0x%lx, entry 0x%lx; the debug core stops, the new image starts", pl.tag,
             crc, pl.copy_len, pl.dst, pl.entry);
    return 1;
}

static bool wait_ms(volatile const u32 *state, u32 want, u32 ms)
{
    u64 t = timeout_calculate(ms * 1000);

    while (*state != want) {
        if (timeout_expired(t))
            return false;
        sysop("dmb ld");
    }
    return true;
}

/* The park routine into the core's slot: written through this core's caches, so cleaned to the point of coherency and the instruction cache dropped, as
 * the relocation stub is. The first u64 (the magic the core writes once it has parked) is cleared first. */
static bool park_stage(u64 slot, bool pad)
{
    u64 n = dbg_park_slot_code_end - dbg_park_slot_code, np = dbg_park_probe_code_end - dbg_park_probe_code;

    if (!slot || n > DBG_PARK_CODE_MAX || np > DBG_PARK_PROBE_MAX)
        return false;
    memset((void *)slot, 0, DBG_PARK_SLOT);
    if (!pad) { /* ABI 1: the routine and its probe pair in the slot. ABI 2: the routine is the pad in the image text; the slot holds only the magic and the go word */
        memcpy((void *)(slot + DBG_PARK_CODE_OFF), dbg_park_slot_code, n);
        memcpy((void *)(slot + DBG_PARK_PROBE_OFF), dbg_park_probe_code, np); /* the pair the halted core fetches first (park_probe) */
    }
    dc_civac_range((void *)slot, DBG_PARK_SLOT);
    if (!pad) {
        ic_ivau_range((void *)(slot + DBG_PARK_CODE_OFF), n);
        ic_ivau_range((void *)(slot + DBG_PARK_PROBE_OFF), np);
    }
    asm volatile("dsb sy\n\tisb" ::: "memory");
    return true;
}

static bool park_magic(u64 slot)
{
    dc_civac_range((void *)slot, 64); /* the core's store went to memory with its MMU off: drop this core's line before the read */
    sysop("dsb sy");
    return read64(slot) == DBG_PARK_MAGIC;
}

/* True when the staged image carries this image's park pad at the same address: the copy then writes the bytes the parked core runs with themselves. */
static bool park_pad_kept(void)
{
    u64 off = (u64)dbg_park_pad - (u64)_base, n = dbg_park_pad_end - dbg_park_pad;

    if (!g_pl_len || off + n > g_pl_len)
        return false;
    return !memcmp((const void *)(g_pl_src + off), dbg_park_pad, n);
}

#define GIVE_PARK_MS 100 /* dbgcore=give: from the go to the magic in the slot */
#define PARK_PROBE_MS 200 /* from DBG_HO_PROBE to the halted core's answer (two MMU switches and a branch) */

/* Asks the halted debug core to fetch the probe pair in its slot with the MMU off, as the park routine will be fetched, and to come back (DBG_HO_PROBE, dbg_core.c
 * park_probe_pass). DBG_PROBE_RAN: the go may follow. DBG_PROBE_FAULT: the core cannot run the park routine there (the mailbox has the ESR and FAR); it is still in its
 * runtime, so the handover can abort and the monitor stays. DBG_PROBE_NONE: no answer in PARK_PROBE_MS: the core went into the MMU-off branch and did not come back
 * (or runs an image without the probe): as lost as a park without the magic. Hardware runs kc-plain2 and tso-actlr-try (kernel-collection install) parked nothing. */
static u32 park_probe(volatile struct dbg_mbox *mb)
{
    u64 t;

    mb->park_probe = DBG_PROBE_NONE;
    sysop("dsb sy");
    mb->sl_handover = DBG_HO_PROBE;
    sysop("dsb sy");
    t = timeout_calculate(PARK_PROBE_MS * 1000);
    while (mb->park_probe == DBG_PROBE_NONE && !timeout_expired(t))
        sysop("dmb ld");
    sysop("dmb ld");
    return mb->park_probe;
}

static void give_abort(volatile struct dbg_mbox *mb)
{
    u64 t;

    mb->sl_handover = DBG_HO_ABORT;
    sysop("dsb sy");
    mdelay(30);
    t = timeout_calculate(3000 * 1000);
    while (mb->dbg_state == DBG_STATE_HALTED && !timeout_expired(t))
        sysop("dmb ld");
    mb->sl_handover = DBG_HO_NONE;
    sysop("dsb sy");
}

int sideload_park_debug_core(int cpu)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    u64 slot = dbg_park_slot(cpu), t;

    if (!mb || cpu < 0 || !slot || !dbg_mbox_core_up(mb))
        return SL_PARK_REFUSED;
    mb->sl_handover = DBG_HO_QUIESCE;
    sysop("dsb sy");
    if (!wait_ms(&mb->dbg_state, DBG_STATE_HALTED, STOP_QUIESCE_MS)) {
        give_abort(mb); /* before the go word: the core starts its runtime again */
        return SL_PARK_REFUSED;
    }
    /* The monitor publishes serror_seen BEFORE the HALTED state (dbg_core.c handover_pass: store, dbg_dmb(), HALTED store — a release), so a read here — after the halt, before the
     * slot is staged and GO is sent — sees the session's record even if it raced or was taken after the caller's pre-park pure check. wait_ms's dmb sits on its mismatch path only,
     * so on a first-try HALTED load this matching acquire barrier orders the serror_seen read after it. A pending SError the restarted core would take in exception_initialize
     * (A unmasked) refuses the give: abort (the halted core resumes its runtime on ABORT) and report it; the flag is not consumed or cleared, the monitor still owns it. */
    sysop("dmb ld");
    if (mb->serror_seen) {
        give_abort(mb);
        return SL_PARK_SERROR;
    }
    {
        enum sl_park_how how = sl_park_how(smp_reserved_rvbar(cpu), (u64)_vectors_start, (u64)_base, true); /* the give keeps this image: its pad stays */

        if (how != SL_PARK_PAD && how != SL_PARK_SLOT) {
            printf("dbgcore: give: cpu%d not parked: %s\n", cpu, sl_park_how_name(how));
            give_abort(mb);
            return SL_PARK_REFUSED;
        }
        mb->park_pad = how == SL_PARK_PAD;
        if (!park_stage(slot, how == SL_PARK_PAD)) {
            give_abort(mb);
            return SL_PARK_REFUSED;
        }
    }
    switch (park_probe(mb)) {
        case DBG_PROBE_RAN:
            break;
        case DBG_PROBE_FAULT:
            printf("dbgcore: give: cpu%d cannot execute its park slot 0x%lx with the MMU off (esr 0x%lx far 0x%lx): not parked, the monitor runs on\n", cpu, slot,
                   (u64)mb->park_probe_esr, (u64)mb->park_probe_far);
            give_abort(mb);
            return SL_PARK_REFUSED;
        default:
            give_abort(mb);
            return mb->dbg_state != DBG_STATE_HALTED ? SL_PARK_REFUSED : SL_PARK_LOST;
    }
    mb->sl_handover = DBG_HO_GO;
    sysop("dsb sy");
    t = timeout_calculate(GIVE_PARK_MS * 1000);
    while (!park_magic(slot)) {
        if (timeout_expired(t)) {
            /* told to park, not confirmed: try to take it back (a core that has not parked starts its runtime again), then say what became of it */
            give_abort(mb);
            return park_magic(slot) ? SL_PARK_LOST : mb->dbg_state != DBG_STATE_HALTED ? SL_PARK_REFUSED : SL_PARK_LOST;
        }
        udelay(100);
    }
    return SL_PARK_OK;
}

bool sideload_stop_debug_core(void)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    int cpu = smp_dbg_cpu();
    u64 t, t0, slot = dbg_park_slot(cpu);
    enum sl_park_how how;

    sideload_stage(SL_ST_QUIESCE); /* the handover has begun: from here a fault shows the panel (with no debug core up the stage has nothing to quiesce) */
    if (!mb || cpu < 0 || !dbg_mbox_core_up(mb))
        return true; /* nothing runs on the reserved core */
    if (!slot) {
        printf("sideload: cpu%d has no park slot, handover aborted\n", cpu);
        sideload_stage_end();
        return false;
    }
    /* Where the core can run while the copy replaces this image (sl_park_how), decided before anything is asked of it: a refusal leaves it in its runtime. */
    how = sl_park_how(smp_reserved_rvbar(cpu), (u64)_vectors_start, (u64)_base, park_pad_kept());
    printf("sideload: debug core cpu%d parks in %s (RVBAR 0x%lx, vectors 0x%lx, pad at 0x%lx %s)\n", cpu, sl_park_how_name(how), smp_reserved_rvbar(cpu),
           (u64)_vectors_start, (u64)dbg_park_pad, park_pad_kept() ? "kept by the pushed image" : "not in the pushed image");
    if (how != SL_PARK_PAD && how != SL_PARK_SLOT) {
        printf("sideload: handover aborted, the debug core runs on\n");
        sideload_stage_end();
        return false;
    }
    mb->sl_handover = DBG_HO_QUIESCE;
    sysop("dsb sy");
    if (!wait_ms(&mb->dbg_state, DBG_STATE_HALTED, STOP_QUIESCE_MS)) {
        printf("sideload: the debug core did not halt in %d ms, handover aborted\n", STOP_QUIESCE_MS);
        mb->sl_handover = DBG_HO_ABORT;
        sysop("dsb sy");
        mdelay(30); /* a few passes of the debug core's loop see it (a core that halted starts its runtime again, a core still draining just carries on) */
        t = timeout_calculate(3000 * 1000);
        while (mb->dbg_state == DBG_STATE_HALTED && !timeout_expired(t))
            sysop("dmb ld");
        mb->sl_handover = DBG_HO_NONE;
        sysop("dsb sy");
        sideload_stage_end();
        return false;
    }
    native_kis_report(); /* the withdraw it made before halting */
    /* The core is not stopped: a stopped core does not start again (cpu17 read 0x5580804aef20d900 after a stop and two start attempts, 0x558040000000d800 cold,
     * and never reached the reset vector). It is parked: dbg_park.h. The new image starts the same core from the park by a go word in the slot. */
    sideload_stage(SL_ST_PARK_STAGE);
    mb->park_pad = how == SL_PARK_PAD;
    g_dbg_abi = how == SL_PARK_PAD ? DBG_PARK_ABI : DBG_PARK_ABI_SLOT;
    if (!park_stage(slot, how == SL_PARK_PAD)) {
        printf("sideload: the park routine does not fit the slot, handover aborted\n");
        mb->sl_handover = DBG_HO_ABORT;
        sysop("dsb sy");
        mdelay(30);
        mb->sl_handover = DBG_HO_NONE;
        sysop("dsb sy");
        sideload_stage_end();
        return false;
    }
    switch (park_probe(mb)) {
        case DBG_PROBE_RAN:
            break;
        case DBG_PROBE_FAULT:
            /* before the point of no return: the core is in its runtime, halted. The old image keeps its debug core and its monitor, and the host is told why. */
            printf("sideload: the debug core cpu%d cannot execute %s with the MMU off (esr 0x%lx far 0x%lx, RVBAR 0x%lx): handover aborted, the debug core runs on\n", cpu,
                   sl_park_how_name(how), (u64)mb->park_probe_esr, (u64)mb->park_probe_far, smp_reserved_rvbar(cpu));
            mb->sl_handover = DBG_HO_ABORT;
            sysop("dsb sy");
            mdelay(30);
            t = timeout_calculate(3000 * 1000);
            while (mb->dbg_state == DBG_STATE_HALTED && !timeout_expired(t))
                sysop("dmb ld");
            mb->sl_handover = DBG_HO_NONE;
            sysop("dsb sy");
            sideload_stage_end();
            return false;
        default:
            /* it went into the MMU-off branch and did not come back: the same state as a park without the magic, past the point of no return */
            g_dbg_state = SL_DBG_UNCONFIRMED;
            g_dbg_ms = PARK_PROBE_MS;
            g_dbg_cpu = (u32)cpu;
            printf("sideload: the debug core cpu%d did not come back from the MMU-off probe of its slot in %d ms, going on (the new image cannot start it)\n", cpu,
                   PARK_PROBE_MS);
            return true;
    }
    sideload_stage(SL_ST_PARK_GO);
    mb->sl_handover = DBG_HO_GO;
    sysop("dsb sy");
    t0 = get_ticks();
    t = timeout_calculate(STOP_PARK_MS * 1000);
    while (!park_magic(slot)) {
        if (timeout_expired(t)) {
            /* past the point of no return: the core has been told to park and may still run this image. The new image does not start it. */
            g_dbg_state = SL_DBG_UNCONFIRMED;
            g_dbg_ms = STOP_PARK_MS;
            g_dbg_cpu = (u32)cpu;
            printf("sideload: the debug core cpu%d did not confirm the park in %d ms, going on (the new image cannot start it)\n", cpu, STOP_PARK_MS);
            return true;
        }
        udelay(100);
    }
    g_dbg_state = SL_DBG_PARKED;
    g_dbg_ms = (u32)ticks_to_msecs(get_ticks() - t0);
    g_dbg_cpu = (u32)cpu;
    /* The core's caches may hold lines of this image (its stack and variables are in .bss, its code in .text): clean and invalidate the span by virtual address,
     * which reaches every core's caches (a set/way operation does not), before anything overwrites it. NOT the whole of [_base, _end): the guard page below the main
     * stack (memory.c mmu_add_default_mappings, mmu_rm_mapping(_stack_top)) is unmapped, and a cache operation on it is a translation fault: hardware run sl-c18 took
     * that fault here and the machine rebooted. The spans around the hole, and, as the net under anything else unmapped, a guard that skips a faulting line. */
    sideload_stage(SL_ST_FLUSH);
    {
        struct sl_span sp[2];
        u32 ns = sl_flush_spans((u64)_base, (u64)_end, (u64)_stack_top, get_page_size(), sp), faults = 0;
        enum exc_guard_t saved = exc_guard;
        int before = exc_count;

        exc_guard = GUARD_SKIP | GUARD_SILENT;
        for (u32 i = 0; i < ns; i++)
            dc_civac_range((void *)sp[i].base, sp[i].size);
        exc_guard = saved;
        faults = (u32)(exc_count - before);
        sysop("dsb sy");
        if (faults)
            printf("sideload: flush skipped %u unmapped line(s)\n", faults);
    }
    printf("sideload: debug core cpu%d parked after %u ms (slot 0x%lx, PMGR status 0x%lx); the new image starts this same core from its slot\n", cpu, g_dbg_ms, slot,
           smp_reserved_status(cpu));
    return true;
}

/* where the record lies: the tail of the page iBoot gave the first stage as boot args */
static u8 *rec_page(void)
{
    return (u8 *)(uintptr_t)(boot_args_addr + SL_REC_OFF);
}

void sideload_handover_agents(int xhci)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    u32 native_latched __attribute__((unused)) = mb ? mb->native_latched : 0; /* the debug core's latch: the port is in native KIS mode and the next image serves ch-0 */
    struct sl_rec r;
    u32 mtp;

    sideload_stage(SL_ST_MTP);
    mtp = ui_mtp_handover();
    r = (struct sl_rec){.mtp = mtp,
                       .mtp_st_off = mtp == SL_MTP_LIVE ? DBG_MTP_STATE_OFF : 0,
                       .mtp_st_size = mtp == SL_MTP_LIVE ? ui_mtp_state_len() : 0,
                       .mtp_abi = mtp == SL_MTP_LIVE ? SL_MTP_STATE_ABI : 0,
                       .pool_off = ui_mtp_pool_kept() ? DBG_MTP_OFF : 0,
                       .pool_size = ui_mtp_pool_kept() ? DBG_MTP_SIZE : 0,
                       .dbg = g_dbg_state,
#if DBG_GADGET
                       .native = native_latched ? 1 : 0,
#else
                       .native = 1, /* DBG_GADGET=0: the port is only ever native */
#endif
                       .xhci = xhci > 0 ? (u32)xhci : 0,
                       .dbg_ms = g_dbg_ms,
                       .park_cpu = g_dbg_cpu,
                       .park_abi = g_dbg_state == SL_DBG_PARKED ? g_dbg_abi : 0};

    sideload_stage(SL_ST_RECORD);
    sl_rec_encode(rec_page(), &r);
    dc_civac_range(rec_page(), SL_REC_SIZE);
    sysop("dsb sy");
    printf("sideload: handed over: mtp %s; debug core %s (%u ms, cpu%u); %u host xHCI(s) halted; record at 0x%lx\n", sl_rec_mtp_name(r.mtp), sl_rec_dbg_name(r.dbg), r.dbg_ms,
           r.park_cpu, r.xhci, (u64)(uintptr_t)rec_page());
    if (g_noslot)
        obslot_boot_hw_withhold(); /* the empty-slot gate: the next image finds no slot, whatever this one holds */
    else
        obslot_boot_hw_forward(); /* the install slot this image holds goes to the next one: a sideloaded image never supplies its own */
}

void sideload_inherit_init(void)
{
    u8 *p = rec_page();

    if (!sl_rec_decode(p, &g_rec))
        return;
    g_inherited = true;
    memset(p, 0, SL_REC_SIZE); /* once: a later boot of this page is not a handover */
    printf("handover: this image was sideloaded. Previous image left: MTP %s; debug core %s (%u ms, cpu%u); %u host xHCI(s) halted.\n", sl_rec_mtp_name(g_rec.mtp),
           sl_rec_dbg_name(g_rec.dbg), g_rec.dbg_ms, g_rec.park_cpu, g_rec.xhci);
    printf("handover: handling: MTP -> %s; debug core -> %s; xHCIs -> brought up again.\n",
           g_rec.mtp == SL_MTP_NOT_RUN ? "booted as after iBoot" : g_rec.mtp == SL_MTP_LIVE ? "the running session adopted" : "left alone, input stays dead",
           g_rec.dbg == SL_DBG_NONE ? "cold start" : g_rec.dbg == SL_DBG_PARKED ? "same core, started from its park slot" : "cannot be started, only a power cycle helps");
    ui_mtp_inherit(g_rec.mtp, sl_rec_pool_kept(&g_rec, DBG_MTP_OFF, DBG_MTP_SIZE), g_rec.mtp_abi, g_rec.mtp_st_off, g_rec.mtp_st_size);
}

/* dbg_prepare: how to start the debug core on cpu. 1: from the park of the previous image (smp_set_parked says where), 0: a cold start, -1: the previous image
 * left that core in a state no start brings back (why: one line for the screen). */
int sideload_debug_core_start(int cpu, char *why, u32 max)
{
    if (!g_inherited || g_rec.dbg == SL_DBG_NONE)
        return 0;
    if (!sl_rec_restartable(&g_rec, cpu, DBG_PARK_ABI)) {
        snprintf(why, max, "cpu%d was left as: %s (park cpu %u abi %u, want %u): only a power cycle brings it back", cpu,
                 sl_rec_dbg_name(g_rec.dbg), g_rec.park_cpu, g_rec.park_abi, DBG_PARK_ABI);
        return -1;
    }
    smp_set_parked(cpu, dbg_park_slot(cpu));
    return 1;
}

void sideload_summary(char *buf, u32 max)
{
    if (!g_inherited) {
        snprintf(buf, max, "no handover record (a normal boot, or the previous image wrote none)");
        return;
    }
    snprintf(buf, max, "sideloaded: MTP %s | previous debug core %s (%u ms, cpu%u) | %u host xHCI(s) halted", sl_rec_mtp_name(g_rec.mtp), sl_rec_dbg_name(g_rec.dbg), g_rec.dbg_ms,
             g_rec.park_cpu, g_rec.xhci);
}

bool sideload_inherited(void)
{
    return g_inherited;
}

bool sideload_hold_inherited(void)
{
    return g_inherited && sl_rec_debug_hold(&g_rec);
}

bool sideload_native_inherited(void)
{
    return g_inherited && sl_rec_native(&g_rec);
}
