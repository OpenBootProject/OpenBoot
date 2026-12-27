/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include <string.h>
#include "dbg/dbg_rsp.h"
#include "dbg/dbg_guard.h"
#include "dbg/dbg_hw.h"
#include "dbg/dbg_mon.h"
#include "dbg/dbg_region.h"
#include "dbg/dbg_util.h"

#define RSP_PACKET 0x10000 /* PacketSize in the qSupported reply, DC-20 */
#define NREGS      38      /* x0-x30, sp, pc, cpsr, esr, far, elr, spsr */
#define READ_CHUNK 128
#define CON_TICK_MS 20 /* the running view sends console bytes at most this often */

#define XREG(n) "<reg name=\"x" #n "\" bitsize=\"64\" regnum=\"" #n "\"/>\n"
#define FAULT_REG(nm, n) "<reg name=\"" nm "\" bitsize=\"64\" regnum=\"" #n "\"/>\n"

/* Sent raw by qXfer, so it holds none of # $ } * */
static const char target_xml[] =
    "<?xml version=\"1.0\"?>\n"
    "<!DOCTYPE target SYSTEM \"gdb-target.dtd\">\n"
    "<target version=\"1.0\">\n"
    "<architecture>aarch64</architecture>\n"
    "<feature name=\"org.gnu.gdb.aarch64.core\">\n"
    XREG(0) XREG(1) XREG(2) XREG(3) XREG(4) XREG(5) XREG(6) XREG(7) XREG(8) XREG(9) XREG(10)
    XREG(11) XREG(12) XREG(13) XREG(14) XREG(15) XREG(16) XREG(17) XREG(18) XREG(19) XREG(20)
    XREG(21) XREG(22) XREG(23) XREG(24) XREG(25) XREG(26) XREG(27) XREG(28) XREG(29) XREG(30)
    "<reg name=\"sp\" bitsize=\"64\" type=\"data_ptr\" regnum=\"31\"/>\n"
    "<reg name=\"pc\" bitsize=\"64\" type=\"code_ptr\" regnum=\"32\"/>\n"
    "<reg name=\"cpsr\" bitsize=\"32\" regnum=\"33\"/>\n"
    "</feature>\n"
    "<feature name=\"org.openboot.fault\">\n"
    FAULT_REG("esr", 34) FAULT_REG("far", 35) FAULT_REG("elr", 36) FAULT_REG("spsr", 37)
    "</feature>\n"
    "</target>\n";

/* hex of "aarch64-unknown-none" */
#define HOST_INFO "triple:616172636836342d756e6b6e6f776e2d6e6f6e65;ptrsize:8;endian:little;"

static const struct {
    const char *query, *reply;
} fixed_replies[] = {
    {"qSupported", "PacketSize=10000;QStartNoAckMode+;qXfer:features:read+"},
    {"qfThreadInfo", "m1"},
    {"qsThreadInfo", "l"},
    {"qC", "QC1"},
    {"qAttached", "1"},
    {"qHostInfo", HOST_INFO},
    {"qProcessInfo", "pid:1;" HOST_INFO},
};

bool dbg_dram_clamp(const struct dbg_cfg *cfg, u64 addr, u64 len, u64 *ok_len)
{
    for (u32 i = 0; i < cfg->n_dram && i < 4; i++) {
        u64 base = cfg->dram[i].base, size = cfg->dram[i].size;

        if (addr >= base && addr - base < size) {
            u64 left = size - (addr - base);

            *ok_len = len < left ? len : left;
            return true;
        }
    }
    return false;
}

void dbg_dram_set(struct dbg_cfg *cfg, u64 base, u64 end)
{
    u64 hole = DBG_REGION_BASE, hole_end = DBG_REGION_BASE + DBG_REGION_SIZE;

    cfg->n_dram = 0;
    if (base < hole)
        cfg->dram[cfg->n_dram++] = (struct dbg_dram_range){base, (end < hole ? end : hole) - base};
    if (end > hole_end) {
        u64 from = base > hole_end ? base : hole_end;

        cfg->dram[cfg->n_dram++] = (struct dbg_dram_range){from, end - from};
    }
}

void rsp_init(struct dbg_rsp *r, u8 *rx, u32 rxsize, u8 *tx, u32 txsize, const struct dbg_rsp_env *env)
{
    memset(r, 0, sizeof *r);
    r->env = *env;
    r->rx = rx;
    r->tx = tx;
    r->rxsize = rxsize;
    r->txsize = txsize;
    r->maxpay = txsize - 5 < RSP_PACKET ? txsize - 5 : RSP_PACKET; /* '+' '$' '#' and two digits */
    r->opkt = (r->maxpay - 1) / 2; /* 'O' and two digits a byte */
    if (env->o_pkt_max && env->o_pkt_max < r->opkt)
        r->opkt = env->o_pkt_max;
    rsp_reset(r);
}

void rsp_reset(struct dbg_rsp *r)
{
    r->rx_state = RSP_IDLE;
    r->rx_len = r->tx_pos = r->tx_end = r->rep_end = r->plen = r->resends = 0;
    r->ack = true;
    r->interrupt_pending = r->int_held = r->running = r->closing = r->noreply = false;
    r->mon_state = MS_IDLE;
    /* a request another stub has out is not ours to cancel */
    if (!r->env.mon->owner || r->env.mon->owner == r) {
        mon_cancel(r->env.mon);
        r->env.mon->owner = NULL;
    }
}

static bool busy(const struct dbg_rsp *r)
{
    return r->tx_pos < r->tx_end;
}

bool rsp_idle(const struct dbg_rsp *r)
{
    return !busy(r) && r->mon_state == MS_IDLE;
}

u32 rsp_pending(const struct dbg_rsp *r)
{
    return r->tx_end - r->tx_pos;
}

/* No new packet runs while the reply is draining or a monitor command is still answering. */
static bool blocked(const struct dbg_rsp *r)
{
    return busy(r) || r->mon_state != MS_IDLE;
}

/* The monitor's text: the part of tx past the largest packet. */
static char *mon_text(const struct dbg_rsp *r)
{
    return (char *)r->tx + r->maxpay + 5;
}

static u32 mon_room(const struct dbg_rsp *r)
{
    return r->txsize - r->maxpay - 5;
}

static void rep_char(struct dbg_rsp *r, char c)
{
    if (r->plen < r->maxpay)
        r->tx[2 + r->plen++] = c;
}

static void rep_str(struct dbg_rsp *r, const char *s)
{
    while (*s)
        rep_char(r, *s++);
}

static void rep_hex(struct dbg_rsp *r, const u8 *p, u32 n)
{
    char h[2];

    while (n--) {
        dbg_hex_byte(h, *p++);
        rep_char(r, h[0]);
        rep_char(r, h[1]);
    }
}

/* Binary reply data: # $ } * go out as '}' and the byte xor 0x20. */
static void rep_bin(struct dbg_rsp *r, u8 b)
{
    if (b == '#' || b == '$' || b == '}' || b == '*') {
        rep_char(r, '}');
        b ^= 0x20;
    }
    rep_char(r, b);
}

static bool parse_hex(const char **s, u64 *v)
{
    int d = dbg_hex_val(**s);

    if (d < 0)
        return false;
    for (*v = 0; d >= 0; d = dbg_hex_val(**s)) {
        *v = *v << 4 | d;
        (*s)++;
    }
    return true;
}

static bool parse_char(const char **s, char c)
{
    if (**s != c)
        return false;
    (*s)++;
    return true;
}

static bool parse_addr_len(const char **s, u64 *addr, u64 *len)
{
    return parse_hex(s, addr) && parse_char(s, ',') && parse_hex(s, len);
}

/* 0 until the main core has reported a context; 33 is the 32-bit cpsr */
static u64 reg_value(const volatile struct dbg_ctx *c, u32 n)
{
    if (c->kind == DBG_CTX_NONE)
        return 0;
    if (n < 31)
        return c->x[n];
    switch (n) {
        case 31: return c->sp;
        case 32: return c->pc;
        case 33: return c->cpsr;
        case 34: return c->esr;
        case 35: return c->far;
        case 36: return c->elr;
        default: return c->spsr;
    }
}

static void rep_reg(struct dbg_rsp *r, u32 n)
{
    u64 v = reg_value(&r->env.mbox->main_ctx, n);
    u32 size = n == 33 ? 4 : 8;
    u8 b[8];

    for (u32 i = 0; i < size; i++)
        b[i] = v >> (8 * i);
    rep_hex(r, b, size);
}

static void note_serror(struct dbg_rsp *r)
{
    if (dbg_serror_pending() && !r->serror_traced) {
        r->serror_traced = true;
        dbg_trace("SError pending, machine state uncertain");
    }
}

int dbg_mem_read_coherent(u64 addr, void *buf, u32 n)
{
    /* A cache op on a bad line faults outside the guard, so a guarded read probes the chunk first;
     * the second read, after the invalidate, sees what the main core wrote. */
    int fault = dbg_mem_read(addr, buf, n);

    if (!fault) {
        dbg_dc_civac((void *)addr, n);
        fault = dbg_mem_read(addr, buf, n);
    }
    return fault;
}

/* Reads see the DRAM and, inside the DBG region, the fbshot picture: the one part of it the host is meant
 * to fetch. Writes and `crc32` stay DRAM only. */
static bool read_clamp(const struct dbg_cfg *cfg, u64 addr, u64 len, u64 *ok_len)
{
    u64 base = DBG_REGION_BASE + DBG_FBSHOT_OFF;

    if (addr >= base && addr - base < DBG_FBSHOT_SIZE) {
        u64 left = DBG_FBSHOT_SIZE - (addr - base);

        *ok_len = len < left ? len : left;
        return true;
    }
    return dbg_dram_clamp(cfg, addr, len, ok_len);
}

static void mem_read(struct dbg_rsp *r, const char *s)
{
    bool bin = *s++ == 'x';
    u64 addr, len, ok;
    u8 buf[READ_CHUNK];
    int fault = 0;

    if (!parse_addr_len(&s, &addr, &len)) {
        rep_str(r, "E01");
        return;
    }
    if (bin && !len) { /* the probe lldb and gdb send */
        rep_str(r, "OK");
        return;
    }
    if (!read_clamp(r->env.cfg, addr, len, &ok)) {
        rep_str(r, "E01");
        return;
    }
    if (ok > r->maxpay / 2) /* so the hex, or the escaped bytes, fit one reply */
        ok = r->maxpay / 2;
    for (u64 off = 0; off < ok && !fault; off += READ_CHUNK) {
        u32 n = ok - off < READ_CHUNK ? ok - off : READ_CHUNK;

        fault = dbg_mem_read_coherent(addr + off, buf, n);
        for (u32 i = 0; i < n && !fault; i++) {
            if (bin)
                rep_bin(r, buf[i]);
            else
                rep_hex(r, &buf[i], 1);
        }
    }
    note_serror(r);
    if (fault) {
        r->plen = 0;
        rep_str(r, "E14");
    }
}

/* Decodes the data of an M (hex) or X (binary, escaped) packet in place. The byte count, or -1. */
static int decode_write_data(u8 *p, const u8 *end, bool bin)
{
    const u8 *start = p;
    u8 *out = p;

    if (!bin && (end - p) % 2)
        return -1;
    while (p < end) {
        if (!bin) {
            int hi = dbg_hex_val(p[0]), lo = dbg_hex_val(p[1]);

            if (hi < 0 || lo < 0)
                return -1;
            *out++ = hi << 4 | lo;
            p += 2;
        } else if (*p == '}') {
            if (p + 1 == end)
                return -1;
            *out++ = p[1] ^ 0x20;
            p += 2;
        } else {
            *out++ = *p++;
        }
    }
    return out - start;
}

static void mem_write(struct dbg_rsp *r, const char *s)
{
    bool bin = *s++ == 'X';
    u64 addr, len, ok;
    u8 *data;
    int n, fault;

    if (!parse_addr_len(&s, &addr, &len) || !parse_char(&s, ':')) {
        rep_str(r, "E01");
        return;
    }
    data = r->rx + (s - (const char *)r->rx);
    n = decode_write_data(data, r->rx + r->rx_len, bin);
    if (n < 0 || (u64)n != len) {
        rep_str(r, "E01");
        return;
    }
#ifdef OB_MON_READONLY /* OB_MON_WRITES=0: an installed object writes no memory for a host, the probe below included */
    rep_str(r, "E01");
    return;
#endif
    if (!len) { /* the probe lldb and gdb send */
        rep_str(r, "OK");
        return;
    }
    if (!dbg_dram_clamp(r->env.cfg, addr, len, &ok) || ok < len) {
        rep_str(r, "E01");
        return;
    }
    if (!dbg_exec_pool_write_ok(r->env.mbox->exec_pool, r->env.mbox->exec_pool_size, addr, len)) {
        rep_str(r, "E01");
        return;
    }
    fault = dbg_mem_write(addr, data, len);
    note_serror(r);
    if (fault) {
        rep_str(r, "E14");
        return;
    }
    dbg_dc_cvac((void *)addr, len);
    dbg_ic_ivau((void *)addr, len);
    rep_str(r, "OK");
}

static bool is_query(const char *s, const char *name)
{
    u32 n = dbg_strlen(name);

    return !dbg_strncmp(s, name, n) && (s[n] == '\0' || s[n] == ':');
}

#define XFER_TARGET_XML "qXfer:features:read:target.xml:"

static void xfer_target_xml(struct dbg_rsp *r, const char *s)
{
    u32 size = sizeof target_xml - 1;
    u64 off, len, left, n;

    if (!parse_addr_len(&s, &off, &len)) {
        rep_str(r, "E01");
        return;
    }
    left = off < size ? size - off : 0;
    n = len < left ? len : left;
    if (n > r->maxpay - 1)
        n = r->maxpay - 1;
    rep_char(r, n < left ? 'm' : 'l');
    for (u64 i = 0; i < n; i++)
        rep_char(r, target_xml[off + i]);
}

/* qRcmd,<hex>: runs the command line; its text goes out as O packets once it is complete. */
static void rcmd(struct dbg_rsp *r, const char *hex, u64 now)
{
    char *line = (char *)r->rx; /* decoded in place, the line is half as long as the hex */
    struct dbg_mon_out out = {mon_text(r), 0, mon_room(r)};
    u32 n = 0;
    int rc;

    for (; *hex; hex += 2) {
        int hi = dbg_hex_val(hex[0]), lo = dbg_hex_val(hex[1]);

        if (hi < 0 || lo < 0) {
            rep_str(r, "E01");
            return;
        }
        line[n++] = hi << 4 | lo;
    }
    line[n] = 0;
    if (r->env.mon->owner && r->env.mon->owner != r) {
        rep_str(r, "E10"); /* busy: another transport's command is still working, one monitor command at a time */
        return;
    }
    rc = mon_exec(r->env.mon, line, &out, now);
    if (rc == MON_PENDING)
        r->env.mon->owner = r;
    r->mon_len = out.len;
    r->mon_off = 0;
    r->mon_rc = rc;
    r->mon_state = rc == MON_PENDING ? MS_PENDING : MS_SENDING;
}

static void query(struct dbg_rsp *r, const char *s, u64 now)
{
    if (!dbg_strncmp(s, "qRcmd,", 6)) {
        rcmd(r, s + 6, now);
        return;
    }
    for (u32 i = 0; i < sizeof fixed_replies / sizeof fixed_replies[0]; i++) {
        if (is_query(s, fixed_replies[i].query)) {
            rep_str(r, fixed_replies[i].reply);
            return;
        }
    }
    if (is_query(s, "qOffsets")) {
        u64 base = r->env.cfg->image_base;
        char tmp[64];

        dbg_snprintf(tmp, sizeof tmp, "Text=%lx;Data=%lx;Bss=%lx", base, base, base);
        rep_str(r, tmp);
    } else if (!dbg_strncmp(s, XFER_TARGET_XML, sizeof XFER_TARGET_XML - 1)) {
        xfer_target_xml(r, s + sizeof XFER_TARGET_XML - 1);
    }
}

/* The reply to the packet in rx, built as a payload at tx[2]; an empty one is "not supported". */
static void handle(struct dbg_rsp *r, u64 now)
{
    const char *s = (const char *)r->rx;
    u64 n;

    switch (s[0]) {
        case '?':
            rep_str(r, r->env.mbox->main_ctx.kind == DBG_CTX_FAULT ? "T0bthread:1;" : "T05thread:1;");
            break;
        case 'g':
            for (u32 i = 0; i < NREGS; i++)
                rep_reg(r, i);
            break;
        case 'p':
            s++;
            if (parse_hex(&s, &n) && n < NREGS)
                rep_reg(r, n);
            else
                rep_str(r, "E01");
            break;
        case 'G':
        case 'P':
        case 's':
            rep_str(r, "E01");
            break;
        case 'm':
        case 'x':
            mem_read(r, s);
            break;
        case 'M':
        case 'X':
            mem_write(r, s);
            break;
        case 'H':
            rep_str(r, "OK");
            break;
        case 'q':
            query(r, s, now);
            break;
        case 'c': /* the machine runs either way; the stub only starts to report */
            r->running = true;
            r->con_cursor = r->env.ring->write_off;
            r->con_next = now;
            r->ctx_seq = __atomic_load_n(&r->env.mbox->main_ctx_seq, __ATOMIC_ACQUIRE);
            r->noreply = true;
            break;
        case 'k':
            r->closing = r->noreply = true;
            break;
        case 'D':
            r->closing = true;
            rep_str(r, "OK");
            break;
        case 'Q':
            if (!dbg_strcmp(s, "QStartNoAckMode")) {
                r->ack = false;
                rep_str(r, "OK");
            }
            break;
        default:
            break;
    }
}

/* Frames the payload built at tx[2]. with_ack puts the '+' for the packet just received in front. */
static void send_payload(struct dbg_rsp *r, bool with_ack)
{
    u8 cs = 0;

    for (u32 i = 0; i < r->plen; i++)
        cs += r->tx[2 + i];
    r->tx[0] = '+';
    r->tx[1] = '$';
    r->tx[2 + r->plen] = '#';
    dbg_hex_byte((char *)&r->tx[3 + r->plen], cs);
    r->rep_end = r->plen + 5;
    r->tx_pos = with_ack ? 0 : 1;
    r->tx_end = r->rep_end;
    r->resends = 0;
}

static void send_ack_only(struct dbg_rsp *r, bool ack)
{
    if (ack) {
        r->tx[0] = '+';
        r->tx_pos = 0;
        r->tx_end = 1;
    }
}

/* The next piece of a qRcmd reply: an O packet of the text, then the final OK or E01. */
static void mon_send_next(struct dbg_rsp *r, bool with_ack)
{
    r->plen = 0;
    if (r->mon_off < r->mon_len) {
        u32 n = r->mon_len - r->mon_off;

        if (n > r->opkt)
            n = r->opkt;
        rep_char(r, 'O');
        rep_hex(r, (const u8 *)mon_text(r) + r->mon_off, n);
        r->mon_off += n;
    } else {
        rep_str(r, r->mon_rc == MON_OK ? "OK" : "E01");
        r->mon_state = MS_IDLE;
    }
    send_payload(r, with_ack);
}

/* Runs the packet that is waiting in rx, if the reply buffer is free. */
static void run(struct dbg_rsp *r, u64 now)
{
    bool ack = r->ack;

    bool pending = r->mon_state == MS_PENDING;

    if (r->rx_state != RSP_DONE || busy(r) || r->mon_state == MS_SENDING)
        return;
    r->rx_state = RSP_IDLE;
    if (r->bad) {
        if (ack) {
            r->tx[0] = '-';
            r->tx_pos = 0;
            r->tx_end = 1;
        }
        return;
    }
    r->rx[r->rx_len] = 0;
    /* A client that sends qSupported has just connected: whatever an earlier session left (no-ack mode, a pending command, an
     * unsent reply) is over, and the ack of this reply is the ack of a fresh session. */
    if (is_query((const char *)r->rx, "qSupported")) {
        rsp_reset(r);
        ack = true;
        pending = false;
    }
    r->plen = 0;
    r->noreply = false;
    if (pending)
        rep_str(r, "E10"); /* busy (EBUSY): one monitor command at a time, and the answer to the pending one still follows */
    else if (r->over)
        rep_str(r, "E01");
    else
        handle(r, now);
    if (r->mon_state == MS_SENDING)
        mon_send_next(r, ack);
    else if (r->noreply || (r->mon_state == MS_PENDING && !pending))
        send_ack_only(r, ack);
    else
        send_payload(r, ack);
}

static void resend(struct dbg_rsp *r)
{
    if (r->ack && !busy(r) && r->mon_state != MS_PENDING && r->rep_end && r->resends < 3) {
        r->resends++;
        r->tx_pos = 1;
        r->tx_end = r->rep_end;
    }
}

/* A packet is complete in rx (RSP_DONE): keep what the transport's evidence wants of it. */
static void note_packet(struct dbg_rsp *r)
{
    u32 n = r->rx_len < sizeof r->pkt_cmd - 1 ? r->rx_len : (u32)sizeof r->pkt_cmd - 1;

    for (u32 i = 0; i < n; i++)
        r->pkt_cmd[i] = (char)r->rx[i];
    r->pkt_cmd[n] = 0;
    r->pkt_len = r->rx_len;
    r->pkt_ok = !r->bad && !r->over;
    r->pkt_seq++;
}

u32 rsp_feed(struct dbg_rsp *r, const u8 *p, u32 n, u64 now)
{
    u32 i;

    for (i = 0; i < n && r->rx_state != RSP_DONE; i++) {
        u8 c = p[i];

        if (c == '$') { /* escaped inside a packet, so always the start of one */
            r->rx_state = RSP_BODY;
            r->rx_len = 0;
            r->sum = 0;
            r->over = r->bad = false;
        } else if (r->rx_state == RSP_IDLE) {
            if (c == 0x03) {
                r->interrupt_pending = true;
                if (r->mon_state != MS_IDLE)
                    r->int_held = true;
            } else if (c == '-')
                resend(r);
        } else if (r->rx_state == RSP_BODY) {
            if (c == '#') {
                r->rx_state = RSP_CS_HI;
            } else {
                r->sum += c;
                if (r->rx_len + 1 < r->rxsize) /* room for the NUL that ends the body */
                    r->rx[r->rx_len++] = c;
                else
                    r->over = true;
            }
        } else {
            int d = dbg_hex_val((char)c);

            if (d < 0) {
                r->bad = true;
                r->rx_state = RSP_DONE;
                note_packet(r);
            } else if (r->rx_state == RSP_CS_HI) {
                r->cs = d << 4;
                r->rx_state = RSP_CS_LO;
            } else {
                r->bad = r->sum != (r->cs | d);
                r->rx_state = RSP_DONE;
                note_packet(r);
            }
        }
        run(r, now);
    }
    return i;
}

u32 rsp_drain(struct dbg_rsp *r, u8 *out, u32 max)
{
    u32 n = r->tx_end - r->tx_pos;

    if (n > max)
        n = max;
    for (u32 i = 0; i < n; i++)
        out[i] = r->tx[r->tx_pos + i];
    r->tx_pos += n;
    return n;
}

/* One O packet of the lifeline bytes the running view has not sent. A lapped or reset ring just
 * moves the cursor; the lost and reset markers belong to the KIS console channel. */
static void console_tick(struct dbg_rsp *r, u64 now)
{
    const volatile lifeline_log_t *ring = r->env.ring;
    u64 end = ring->write_off, pos = r->con_cursor, n, first;

    if (pos > end)
        pos = 0;
    if (end - pos > LIFELINE_LOG_DATA)
        pos = end - LIFELINE_LOG_DATA;
    n = end - pos < r->opkt ? end - pos : r->opkt;
    r->con_cursor = pos;
    if (!n)
        return;
    first = LIFELINE_LOG_DATA - pos % LIFELINE_LOG_DATA;
    first = n < first ? n : first;
    dbg_dc_civac((const void *)&ring->data[pos % LIFELINE_LOG_DATA], first);
    if (n > first)
        dbg_dc_civac((const void *)ring->data, n - first);
    r->plen = 0;
    rep_char(r, 'O');
    for (u64 i = 0; i < n; i++) {
        u8 b = ring->data[(pos + i) % LIFELINE_LOG_DATA];

        rep_hex(r, &b, 1);
    }
    r->con_cursor = pos + n;
    r->con_next = now + CON_TICK_MS * dbg_ticks_per_ms();
    send_payload(r, false);
}

static void stop_reply(struct dbg_rsp *r, const char *stop)
{
    r->running = false;
    r->plen = 0;
    rep_str(r, stop);
    send_payload(r, false);
}

/* The running view: a main-core fault or 0x03 stops it, otherwise the console streams. A 0x03 that
 * came during a monitor command is answered here too, after the command's OK or E01. */
static void view_tick(struct dbg_rsp *r, u64 now)
{
    volatile struct dbg_mbox *mb = r->env.mbox;
    bool reply;

    if (blocked(r))
        return;
    if (r->running) {
        u32 seq = __atomic_load_n(&mb->main_ctx_seq, __ATOMIC_ACQUIRE);

        if (seq != r->ctx_seq) {
            r->ctx_seq = seq;
            if (mb->main_ctx.kind == DBG_CTX_FAULT) {
                stop_reply(r, "T0bthread:1;");
                return;
            }
        }
    }
    if (r->interrupt_pending) {
        reply = r->running || r->int_held;
        r->interrupt_pending = r->int_held = false;
        if (reply) {
            stop_reply(r, "T02thread:1;");
            return;
        }
    }
    if (r->running && (s64)(now - r->con_next) >= 0)
        console_tick(r, now);
}

void rsp_tick(struct dbg_rsp *r, u64 now)
{
    struct dbg_mon_out out = {mon_text(r), r->mon_len, mon_room(r)};
    struct dbg_mon *mon = r->env.mon;
    int rc = MON_OK;

    /* also runs a delayed reboot or usb restart; while another stub's request is out, only that stub polls (it would take the reply) */
    if (!mon->owner || mon->owner == r)
        rc = mon_poll(mon, &out, now);
    if (r->mon_state == MS_PENDING && rc != MON_PENDING) {
        r->mon_len = out.len;
        r->mon_rc = rc;
        r->mon_state = MS_SENDING;
        if (mon->owner == r)
            mon->owner = NULL;
    }
    run(r, now);
    if (r->mon_state == MS_SENDING && !busy(r))
        mon_send_next(r, false);
    else if (r->closing && !blocked(r))
        rsp_reset(r);
    else
        view_tick(r, now);
}
