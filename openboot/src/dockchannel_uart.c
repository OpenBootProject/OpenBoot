/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#include <stdarg.h>

#include "adt.h"
#include "dbg/dbg_config.h"
#include "iodev.h"
#include "types.h"
#include "utils.h"
#include "vsprintf.h"
#ifdef MON_DOCKCHANNEL
#include "dbg/dbg_dockch.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_mbox.h"
#include "dockch_diag_core.h"
#ifdef TICK_CONSOLE
#include "el2_con_relay.h" /* el2_con_relay_pre_guest: the F2 window after dbgcore=give (g4-give-review.md) */
#endif
#include "log_verbose.h"
#include "memory.h"
#include "ui.h"
#endif

#define DATA_TX8      0x4004
#define DATA_TX_FREE  0x4014
#define DATA_RX8      0x401c
#define DATA_RX_COUNT 0x402c

static u64 uart_base = 0;

int dockchannel_uart_init(void)
{
    int path[8];

    if (adt_path_offset_trace(adt, "/arm-io/dockchannel-uart", path) < 0)
        return -1;

    if (adt_get_reg(adt, path, "reg", 0, &uart_base, NULL)) {
        printf("!!! Failed to get dockchannel UART reg property!\n");
        return -1;
    }

    printf("Initialized dockchannel UART at 0x%lx\n", uart_base);

    return 0;
}

#ifdef MON_DOCKCHANNEL
static u64 con_ticks(void);
static struct dockch_tx con_tx;

static u32 con_tx_free(void)
{
    return read32(uart_base + DATA_TX_FREE);
}
#endif

#ifdef MON_DOCKCHANNEL
static u32 g_relay_owns; /* the tick console relay writes the FIFO: this sink stays silent (one writer) */

void dockchannel_uart_relay_owns(bool on)
{
    __atomic_store_n(&g_relay_owns, on ? 1 : 0, __ATOMIC_RELEASE);
}
#endif

void dockchannel_uart_putbyte(u8 c)
{
    if (!uart_base)
        return;
#ifdef MON_DOCKCHANNEL
    /* One writer either way: this direct sink stays silent once the tick relay runs; before that it is the writer, including the F2 window after dbgcore=give when the
     * launch is refused with no guest started — dbg_mbox_core_up is false there and no tick runs, so without this sink the refusal line would reach the FIFO never
     * (only the lifeline ring, replayed after a VDM reset). The give alone must not silence the sink: only the relay's first run may (el2_con_relay_pre_guest). */
    if (__atomic_load_n(&g_relay_owns, __ATOMIC_ACQUIRE)
#ifdef TICK_CONSOLE
        && !el2_con_relay_pre_guest()
#endif
    )
        return;
#endif

#ifdef MON_DOCKCHANNEL
    /* console_lock is held by the caller: an unbounded wait here stops every core that prints once the reader of a native-mode FIFO is gone */
    if (!dockch_tx_admit(&con_tx, con_tx_free, con_ticks, mrs(CNTFRQ_EL0) / 1000 * DOCKCH_TX_WAIT_MS)) {
        volatile struct dbg_mbox *mb = dbg_main_mbox();

        if (mb)
            mb->con_drop = con_tx.drops;
        return;
    }
#else
    while (read32(uart_base + DATA_TX_FREE) == 0)
        ;
#endif
    write32(uart_base + DATA_TX8, c);
}

u8 dockchannel_uart_getbyte(void)
{
    if (!uart_base)
        return 0;

    while (read32(uart_base + DATA_RX_COUNT) == 0)
        ;

    return read32(uart_base + DATA_RX8) >> 8;
}

void dockchannel_uart_putchar(u8 c)
{
    if (c == '\n')
        dockchannel_uart_putbyte('\r');

    dockchannel_uart_putbyte(c);
}

u8 dockchannel_uart_getchar(void)
{
    return dockchannel_uart_getbyte();
}

void dockchannel_uart_puts(const char *s)
{
    while (*s)
        dockchannel_uart_putchar(*(s++));

    dockchannel_uart_putchar('\n');
}

#ifdef MON_DOCKCHANNEL
static volatile u32 *con_lock; /* the mailbox's dockch_lock once the debug core is prepared; NULL before */

static u64 con_ticks(void)
{
    return get_ticks();
}

void dockchannel_uart_set_lock(volatile u32 *lock)
{
    con_lock = lock;
}

/* The stage-1 translation of pa answers (PAR_EL1.F clear); true while the MMU is off. */
static bool s1_ok(u64 pa, bool write)
{
    u64 saved, par;

    if (!mmu_active() || !in_el2())
        return true;
    saved = mrs(PAR_EL1);
    if (write)
        __asm__ volatile("at s1e2w, %0" ::"r"(pa));
    else
        __asm__ volatile("at s1e2r, %0" ::"r"(pa));
    sysop("isb");
    par = mrs(PAR_EL1);
    msr(PAR_EL1, saved);
    return !(par & 1);
}

u64 dockchannel_uart_debug_base(void)
{
    const u64 page_mask = 0x3fffULL; /* 16 KiB; the data window starts at reg[0] + 0x4000 */
    u64 win = uart_base + 0x4000;

    if (!uart_base)
        return 0;
    if (!(s1_ok(win, false) && s1_ok(win, true))) {
        mmu_add_mapping(win & ~page_mask, win & ~page_mask, page_mask + 1, MAIR_IDX_DEVICE_nGnRnE, PERM_RW_EL0);
        if (!(s1_ok(win, false) && s1_ok(win, true))) {
            printf("dockchannel: data window 0x%lx could not be mapped, monitor transport off\n", win);
            return 0;
        }
        printf("dockchannel: data window 0x%lx was not mapped, added as device memory\n", win);
    }
    return uart_base;
}

/* Once a second the transport is looked at; its line goes to the console and the screen only when dockch_diag_due says so (the FIFO loses, is busy or is stuck), or under
 * `log verbose dockch on` (dockch_diag_core.h). Main loop. Reads of the registers do not pop the FIFO. */
void dockchannel_uart_diag_poll(void)
{
    static u64 next;
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    struct dockch_diag d;
    char line[200];
    u64 now = get_ticks();

    static u32 pkt_seen, trace_printed;
    static struct dockch_diag prev; /* the look of the line before, for dockch_diag_due */

    if (!mb || !mb->dockch_base || !dbg_mbox_core_up(mb))
        return;
    if (mb->dockch.pkt_seq != pkt_seen) { /* a packet the stub finished receiving: its length, checksum verdict and command, at once */
        char pk[40];

        pkt_seen = mb->dockch.pkt_seq;
        for (u32 i = 0; i < sizeof pk && i < sizeof mb->dockch.pkt_cmd; i++)
            pk[i] = mb->dockch.pkt_cmd[i];
        pk[sizeof pk - 1] = 0;
        if (!mb->dockch.pkt_ok || lv_on(LV_DOCKCH)) { /* a good packet is the normal case: only a bad checksum, or `log verbose dockch on`, prints it */
            dockch_diag_format_pkt(line, sizeof line, mb->dockch.pkt_len, mb->dockch.pkt_ok, pk);
            printf("%s\n", line);
            ui_log(mb->dockch.pkt_ok ? UIL_INFO : UIL_WARN, "dockch", line);
        }
    }
    if (now < next)
        return;
    next = now + mrs(CNTFRQ_EL0);
    d = (struct dockch_diag){.reg4018 = read32(mb->dockch_base + DOCKCH_RX_STAT_OFF),
                             .reg402c = read32(mb->dockch_base + DOCKCH_RX_CNT_OFF),
                             .tx_free = read32(mb->dockch_base + DOCKCH_TX_FREE_OFF),
                             .passes = mb->dockch_passes,
                             .rx = mb->dockch_rx,
                             .tx = mb->dockch_tx,
                             .busy = mb->dockch_busy,
                             .lost = mb->dockch_lost,
                             .last = mb->dockch_last,
                             .lock = mb->dockch_lock};
    if (dockch_diag_due(&prev, &d, lv_on(LV_DOCKCH))) {
        dockch_diag_format(line, sizeof line, &d);
        printf("%s\n", line);
        ui_log(UIL_INFO, "dockch", line);
    }
    prev = d;
    /* what the debug core read from the RX data register since the last line: up to four lines of sixteen words a second, the oldest first; printed only under
     * `log verbose dockch on` (the ring is read ahead either way, so turning it on does not replay old words) */
    u32 total = mb->dockch.trace_n;

    if (total - trace_printed > DOCKCH_TRACE)
        trace_printed = total - DOCKCH_TRACE;
    for (u32 k = 0; k < 4 && trace_printed < total; k++) {
        u32 to = total - trace_printed > 16 ? trace_printed + 16 : total;
        u32 raw[DOCKCH_TRACE];
        u16 cnt[DOCKCH_TRACE];

        for (u32 i = trace_printed; i < to; i++) {
            raw[i % DOCKCH_TRACE] = mb->dockch.trace_raw[i % DOCKCH_TRACE];
            cnt[i % DOCKCH_TRACE] = mb->dockch.trace_cnt[i % DOCKCH_TRACE];
        }
        if (lv_on(LV_DOCKCH)) {
            dockch_diag_format_trace(line, sizeof line, raw, cnt, DOCKCH_TRACE, trace_printed, to);
            printf("%s\n", line);
            ui_log(UIL_INFO, "dockch", line);
        }
        trace_printed = to;
    }
}
#endif

void dockchannel_uart_write(const void *buf, size_t count)
{
    const u8 *p = buf;
#ifdef MON_DOCKCHANNEL
    /* one write call is never cut by a monitor reply of the debug core (dbg_dockch.h); not before the MMU is on (an atomic needs normal memory) */
    bool locked = con_lock && mmu_active();

    if (locked)
        dockch_con_enter(con_lock, con_ticks, mrs(CNTFRQ_EL0) / 1000 * DOCKCH_CON_STEAL_MS);
#endif
    while (count--)
        dockchannel_uart_putbyte(*p++);
#ifdef MON_DOCKCHANNEL
    if (locked)
        dockch_con_leave(con_lock);
#endif
}

size_t dockchannel_uart_read(void *buf, size_t count)
{
    u8 *p = buf;
    size_t recvd = 0;

    while (count--) {
        *p++ = dockchannel_uart_getbyte();
        recvd++;
    }

    return recvd;
}

int dockchannel_uart_printf(const char *fmt, ...)
{
    va_list args;
    char buffer[512];
    int i;

    va_start(args, fmt);
    i = vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);

    dockchannel_uart_write(buffer, min(i, (int)(sizeof(buffer) - 1)));

    return i;
}

static bool dockchannel_uart_iodev_can_write(__always_unused void *opaque)
{
    if (!uart_base)
        return false;

    return read32(uart_base + DATA_TX_FREE) > 0;
}

static ssize_t dockchannel_uart_iodev_can_read(__always_unused void *opaque)
{
    if (!uart_base)
        return 0;

    return read32(uart_base + DATA_RX_COUNT);
}

static ssize_t dockchannel_uart_iodev_read(__always_unused void *opaque, void *buf, size_t len)
{
    return dockchannel_uart_read(buf, len);
}

static ssize_t dockchannel_uart_iodev_write(__always_unused void *opaque, const void *buf,
                                            size_t len)
{
    dockchannel_uart_write(buf, len);
    return len;
}

static struct iodev_ops iodev_dockchannel_uart_ops = {
    .can_read = dockchannel_uart_iodev_can_read,
    .can_write = dockchannel_uart_iodev_can_write,
    .read = dockchannel_uart_iodev_read,
    .write = dockchannel_uart_iodev_write,
};

struct iodev iodev_dockchannel_uart = {
    .ops = &iodev_dockchannel_uart_ops,
    .usage = USAGE_CONSOLE,
    .lock = SPINLOCK_INIT,
};
