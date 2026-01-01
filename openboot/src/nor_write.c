/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "nor_write.h"

#ifdef DBG_HOST
#define UDELAY(n) ((void)(n))
#else
#include "utils.h"
#define UDELAY(n) udelay(n)
#endif

#define OP_WREN          0x06
#define OP_RDSR          0x05
#define OP_SECTOR_ERASE  0x20
#define OP_PAGE_PROGRAM  0x02

#define SR_WIP 0x01
#define SR_WEL 0x02

/* Three times the observed behaviour's driver timeouts (WEL 50 ms, page program 3 ms, sector erase 400 ms). */
#define WEL_POLLS   100
#define WEL_POLL_US 1500
#define PROG_POLLS  100
#define PROG_POLL_US 100
#define ERASE_POLLS 1200
#define ERASE_POLL_US 1000

bool nor_write_op_allowed(u8 opcode)
{
    return opcode == OP_WREN || opcode == OP_RDSR || opcode == OP_SECTOR_ERASE || opcode == OP_PAGE_PROGRAM;
}

/* Every transfer of this module goes through here. A controller level error (the transfer failed, or the
 * controller left a word in either FIFO) wedges the controller for good: the flag stops every later transfer,
 * so nothing is ever sent on top of a state the code cannot see. */
static int xfer(struct nor_flash *f, const u8 *cmd, u32 cmd_len, const u8 *tx, u32 tx_len, u8 *rx, u32 rx_len)
{
    int rc = nor_xfer(f, nor_write_op_allowed, cmd, cmd_len, tx, tx_len, rx, rx_len, 0, NOR_WIRE_SINGLE);

    if (!rc && !nor_fifo_clean(f->diag.fifo))
        rc = NOR_E_FIFO;
    if (rc)
        f->wedged = true;
    return rc;
}

/* nor_read plus the same FIFO rule. */
static int rd(struct nor_flash *f, u32 off, u8 *buf, u32 len)
{
    int rc = nor_read(f, off, buf, len);

    if (!rc && !nor_fifo_clean(f->diag.fifo))
        rc = NOR_E_FIFO;
    if (rc && rc != NOR_E_INVAL)
        f->wedged = true;
    return rc;
}

static int rdsr(struct nor_flash *f, u8 *sr)
{
    return xfer(f, (const u8[]){OP_RDSR}, 1, NULL, 0, sr, 1);
}

/* WREN, then the status until WEL shows. Before every erase and every program. */
static int wren(struct nor_flash *f)
{
    u8 sr = 0;
    int rc = xfer(f, (const u8[]){OP_WREN}, 1, NULL, 0, NULL, 0);

    for (u32 i = 0; !rc && i < WEL_POLLS; i++) {
        rc = rdsr(f, &sr);
        if (!rc && (sr & SR_WEL))
            return 0;
        UDELAY(WEL_POLL_US);
    }
    return rc ? rc : NOR_E_IO;
}

/* The status until WIP is clear. NOR_E_TIMEOUT here is the chip staying busy; a transfer that failed returns
 * its own code and has wedged the controller (f->wedged tells the two apart). */
static int wait_idle(struct nor_flash *f, u32 polls, u32 interval_us)
{
    u8 sr = SR_WIP;
    int rc;

    for (u32 i = 0; i < polls; i++) {
        rc = rdsr(f, &sr);
        if (rc)
            return rc;
        if (!(sr & SR_WIP))
            return 0;
        UDELAY(interval_us);
    }
    return NOR_E_TIMEOUT;
}

static void addr_cmd(u8 *cmd, u8 op, u32 addr)
{
    cmd[0] = op;
    cmd[1] = (u8)(addr >> 16);
    cmd[2] = (u8)(addr >> 8);
    cmd[3] = (u8)addr;
}

static int erase_sector(struct nor_flash *f, u32 addr, struct nor_wstat *st)
{
    u8 cmd[4];
    int rc;

    st->stage = NOR_W_WEL;
    rc = wren(f);
    if (rc)
        return rc;
    st->stage = NOR_W_ERASE;
    st->touched = true;
    addr_cmd(cmd, OP_SECTOR_ERASE, addr);
    rc = xfer(f, cmd, 4, NULL, 0, NULL, 0);
    return rc ? rc : wait_idle(f, ERASE_POLLS, ERASE_POLL_US);
}

static int program_page(struct nor_flash *f, u32 addr, const u8 *data, u32 stage, struct nor_wstat *st)
{
    u8 cmd[4];
    int rc;

    st->stage = NOR_W_WEL;
    rc = wren(f);
    if (rc)
        return rc;
    st->stage = stage;
    st->touched = true;
    addr_cmd(cmd, OP_PAGE_PROGRAM, addr);
    rc = xfer(f, cmd, 4, data, NOR_PAGE, NULL, 0);
    return rc ? rc : wait_idle(f, PROG_POLLS, PROG_POLL_US);
}

static bool all_ff(const u8 *p, u32 n)
{
    for (u32 i = 0; i < n; i++) {
        if (p[i] != 0xFF)
            return false;
    }
    return true;
}

/* Reads len bytes of the span from its start and compares them with img, the first hold bytes expected to be
 * 0xFF whatever img says. */
static int verify(struct nor_flash *f, u32 off, const u8 *img, u32 len, u32 hold, struct nor_wstat *st)
{
    static u8 back[NOR_SECTOR];

    st->stage = NOR_W_VERIFY;
    for (u32 at = 0; at < len; at += NOR_SECTOR) {
        int rc = rd(f, off + at, back, NOR_SECTOR);

        st->flash_off = f->region_off + off + at;
        if (rc)
            return rc;
        for (u32 i = 0; i < NOR_SECTOR; i++) {
            u8 want = at + i < hold ? 0xFF : img[at + i];

            if (back[i] != want)
                return NOR_E_VERIFY;
        }
    }
    return 0;
}

/* The write itself, no recovery. page is a scratch for the first page and for the seal program. */
static int write_all(struct nor_flash *f, u32 off, const u8 *img, u32 len, u32 seal, struct nor_wstat *st)
{
    static u8 page0[NOR_PAGE];
    int rc = 0;

    for (u32 at = 0; !rc && at < len; at += NOR_SECTOR) {
        st->flash_off = f->region_off + off + at;
        rc = erase_sector(f, st->flash_off, st);
        if (!rc)
            st->sectors++;
    }
    /* from the last page to the first; the first page holds the header, and its first seal bytes (the magic that
     * makes a bank a bank) stay erased until everything else is programmed and verified */
    for (u32 page = len / NOR_PAGE; !rc && page-- > 0;) {
        const u8 *src = img + page * NOR_PAGE;

        if (!page) {
            for (u32 i = 0; i < NOR_PAGE; i++)
                page0[i] = i < seal ? 0xFF : src[i];
            src = page0;
        }
        if (all_ff(src, NOR_PAGE))
            continue;
        st->flash_off = f->region_off + off + page * NOR_PAGE;
        rc = program_page(f, st->flash_off, src, NOR_W_PROGRAM, st);
        if (!rc)
            st->pages++;
    }
    if (!rc)
        rc = verify(f, off, img, len, seal, st);
    if (!rc) {
        for (u32 i = 0; i < NOR_PAGE; i++)
            page0[i] = i < seal ? img[i] : 0xFF;
        st->flash_off = f->region_off + off;
        rc = program_page(f, st->flash_off, page0, NOR_W_SEAL, st);
        if (!rc)
            st->pages++;
    }
    if (!rc)
        rc = verify(f, off, img, NOR_SECTOR, 0, st);
    return rc;
}

/* After a failure: say what the flash shows, and take the first sector back only where that is safe. Nothing is
 * sent after a controller error. Otherwise the chip must answer RDSR with WIP clear (its FIFO is checked by the
 * transfer itself) before anything else goes out. The first sector is erased again after a verify mismatch and
 * after a busy timeout of the seal program (the header may carry the magic); never as a reflex. If that erase
 * fails, or the chip shows WIP when the head is about to be read, the state is unknown (a busy chip reads back
 * whatever floats on the bus, 0xFF included). Otherwise the head is read back and only that reading says blank. */
static void settle(struct nor_flash *f, u32 off, int rc, u32 seal, struct nor_wstat *st)
{
    u8 head[NOR_O_PROBE], sr = SR_WIP;
    struct nor_wstat scratch = {0};

    if (f->wedged) {
        st->outcome = NOR_O_WEDGED;
        return;
    }
    if (!st->touched) {
        st->outcome = NOR_O_UNTOUCHED;
        return;
    }
    st->outcome = NOR_O_UNKNOWN;
    if (rdsr(f, &sr) || (sr & SR_WIP)) {
        st->outcome = f->wedged ? NOR_O_WEDGED : NOR_O_UNKNOWN;
        return;
    }
    if (rc == NOR_E_VERIFY || (rc == NOR_E_TIMEOUT && st->stage == NOR_W_SEAL)) {
        /* an erase that did not finish cleanly leaves "in progress or stuck": nothing is read from it */
        if (erase_sector(f, f->region_off + off, &scratch) && !f->wedged) {
            st->outcome = NOR_O_UNKNOWN;
            return;
        }
    }
    if (f->wedged) {
        st->outcome = NOR_O_WEDGED;
        return;
    }
    /* a busy chip does not answer a read, the bus floats and may read 0xFF: the chip must be idle first */
    if (rdsr(f, &sr) || (sr & SR_WIP)) {
        st->outcome = f->wedged ? NOR_O_WEDGED : NOR_O_UNKNOWN;
        return;
    }
    if (rd(f, off, head, sizeof head)) {
        st->outcome = f->wedged ? NOR_O_WEDGED : NOR_O_UNKNOWN;
        return;
    }
    if (all_ff(head, sizeof head))
        st->outcome = NOR_O_BLANK;
    else if (all_ff(head, seal))
        st->outcome = NOR_O_UNSEALED;
}

int nor_write_span(struct nor_flash *f, u32 off, const u8 *img, u32 len, u32 seal, struct nor_wstat *st)
{
    int rc;

    *st = (struct nor_wstat){0};
    if (!img || !len || ((off | len | f->region_off) & (NOR_SECTOR - 1)) || !f->region_size || off > f->region_size ||
        len > f->region_size - off || !seal || seal > NOR_PAGE) {
        st->rc = NOR_E_INVAL;
        st->outcome = NOR_O_UNTOUCHED;
        return NOR_E_INVAL;
    }
    if (f->wedged) {
        st->rc = NOR_E_WEDGED;
        st->outcome = NOR_O_WEDGED;
        return NOR_E_WEDGED;
    }
    rc = write_all(f, off, img, len, seal, st);
    if (rc)
        settle(f, off, rc, seal, st);
    st->rc = rc;
    return rc;
}

const char *nor_wstat_text(const struct nor_wstat *st)
{
    switch (st->outcome) {
        case NOR_O_NONE:
            return "written";
        case NOR_O_UNTOUCHED:
            return "bank untouched, nothing was changed on the flash";
        case NOR_O_BLANK:
            return "bank reads blank (first 32 bytes read back as 0xFF), the next boot uses the other banks";
        case NOR_O_UNSEALED:
            return "bank has no magic (read back: not a bank) but its head is not erased, the next boot uses the "
                   "other banks";
        case NOR_O_WEDGED:
            return "controller state unknown: monitor reboot, run no NOR command before it";
    }
    return "bank state unknown, it was not read back as blank: do not boot, report this";
}
