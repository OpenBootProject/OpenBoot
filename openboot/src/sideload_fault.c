/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "sideload_fault.h"

/* One string, the names NUL separated in SL_ST_* order: a table of pointers would cost a dynamic relocation each, and the raw image's .rela.dyn sits 700 bytes under a
 * 16 KiB step that moves .bss up by 64 KiB (openboot-raw.ld, check_image_layout.sh headroom). */
static const char stage_text[] = "not in a handover\0"
                                 "quiesce debug core\0"
                                 "park routine to slot\0"
                                 "go, wait for park\0"
                                 "flush image by VA\0"
                                 "halt host xHCIs\0"
                                 "MTP shutdown\0"
                                 "handover record\0"
                                 "nvme/exception off\0"
                                 "display off\0"
                                 "framebuffer off\0"
                                 "MMU off\0"
                                 "stub copy and jump\0";

const char *sl_stage_name(u32 stage)
{
    const char *p = stage_text;

    if (stage >= SL_ST_COUNT)
        return "?";
    while (stage--)
        while (*p++)
            ;
    return p;
}

u32 sl_flush_spans(u64 base, u64 end, u64 hole, u64 hole_size, struct sl_span out[2])
{
    u64 hole_end = hole + hole_size;
    u32 n = 0;

    if (end <= base)
        return 0;
    if (!hole_size || hole_end <= base || hole >= end || hole_end < hole) {
        out[n++] = (struct sl_span){base, end - base};
        return n;
    }
    if (hole > base)
        out[n++] = (struct sl_span){base, hole - base};
    if (hole_end < end)
        out[n++] = (struct sl_span){hole_end, end - hole_end};
    return n;
}

/* A tiny writer: no libc, so the file builds in the firmware and on the host alike. */
struct w {
    char *p;
    u32 n, max;
};

static void put_c(struct w *w, char c)
{
    if (w->n + 1 < w->max)
        w->p[w->n++] = c;
    w->p[w->n] = 0;
}

static void put_s(struct w *w, const char *s)
{
    while (*s)
        put_c(w, *s++);
}

static void put_x(struct w *w, u64 v)
{
    int top = 60;

    put_s(w, "0x");
    while (top > 0 && !((v >> top) & 0xf))
        top -= 4;
    for (int i = top; i >= 0; i -= 4)
        put_c(w, "0123456789abcdef"[(v >> i) & 0xf]);
}

static void put_d(struct w *w, u64 v)
{
    char t[24];
    int n = 0;

    do {
        t[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        put_c(w, t[--n]);
}

/* an address, and image+offset when it lies in the image */
static void put_addr(struct w *w, u64 a, const struct sl_fault *f)
{
    put_x(w, a);
    if (f->image_size && a >= f->image_base && a - f->image_base < f->image_size) {
        put_s(w, " (image+");
        put_x(w, a - f->image_base);
        put_c(w, ')');
    }
}

static const char *ec_name(u32 ec)
{
    switch (ec) {
        case 0x00: return "unknown";
        case 0x16: return "hvc";
        case 0x18: return "sysreg trap";
        case 0x20:
        case 0x21: return "instruction abort";
        case 0x22: return "PC alignment";
        case 0x24:
        case 0x25: return "data abort";
        case 0x26: return "SP alignment";
        case 0x2f: return "SError";
        case 0x3c: return "brk";
        default: return "other class";
    }
}

static const char *fsc_name(u32 fsc)
{
    switch (fsc & 0x3c) {
        case 0x04: return "translation fault";
        case 0x08: return "access flag fault";
        case 0x0c: return "permission fault";
        case 0x10: return "synchronous external abort";
        case 0x18: return "synchronous parity/ECC error";
        default: break;
    }
    return fsc == 0x21 ? "alignment fault" : fsc == 0x30 ? "TLB conflict abort" : "other fault status";
}

void sl_esr_text(u64 esr, char *buf, u32 n)
{
    struct w w = {buf, 0, n};
    u32 ec = (u32)(esr >> 26) & 0x3f, iss = (u32)esr & 0x1ffffff, fsc = iss & 0x3f;

    if (!n)
        return;
    buf[0] = 0;
    put_s(&w, ec_name(ec));
    if (ec == 0x24 || ec == 0x25 || ec == 0x20 || ec == 0x21) {
        put_s(&w, ": ");
        put_s(&w, fsc_name(fsc));
        if ((fsc & 0x3c) == 0x04 || (fsc & 0x3c) == 0x08 || (fsc & 0x3c) == 0x0c) {
            put_s(&w, ", level ");
            put_d(&w, fsc & 3);
        } else {
            put_s(&w, " (");
            put_x(&w, fsc);
            put_c(&w, ')');
        }
        if (ec == 0x24 || ec == 0x25) {
            put_s(&w, iss & 0x40 ? ", write" : ", read");
            if (iss & 0x100)
                put_s(&w, ", cache maintenance (dc/ic)");
        }
    }
}

u32 sl_fault_lines(const struct sl_fault *f, char lines[][SL_FAULT_LINE_LEN], u32 max)
{
    struct w w;
    char t[SL_FAULT_LINE_LEN];
    u32 n = 0;

#define LINE_BEGIN()                          \
    do {                                      \
        if (n >= max)                         \
            return n;                         \
        w = (struct w){lines[n], 0, SL_FAULT_LINE_LEN}; \
        lines[n][0] = 0;                      \
    } while (0)
    LINE_BEGIN();
    put_s(&w, "SIDELOAD HANDOVER FAULT: halted, photograph this");
    n++;
    LINE_BEGIN();
    put_s(&w, "stage ");
    put_d(&w, f->stage);
    put_s(&w, " of ");
    put_d(&w, SL_ST_COUNT - 1);
    put_s(&w, ": ");
    put_s(&w, sl_stage_name(f->stage));
    n++;
    LINE_BEGIN();
    sl_esr_text(f->esr, t, sizeof t);
    put_s(&w, "ESR ");
    put_x(&w, f->esr);
    put_s(&w, " = ");
    put_s(&w, t);
    n++;
    LINE_BEGIN();
    put_s(&w, "FAR ");
    put_addr(&w, f->far, f);
    n++;
    LINE_BEGIN();
    put_s(&w, "ELR ");
    put_addr(&w, f->elr, f);
    n++;
    LINE_BEGIN();
    put_s(&w, "SPSR ");
    put_x(&w, f->spsr);
    put_s(&w, "  SCTLR_EL2 ");
    put_x(&w, f->sctlr);
    put_s(&w, f->sctlr & 1 ? " (MMU on)" : " (MMU off)");
    n++;
    LINE_BEGIN();
    put_s(&w, "x0 ");
    put_x(&w, f->x[0]);
    put_s(&w, " x1 ");
    put_x(&w, f->x[1]);
    put_s(&w, " x2 ");
    put_x(&w, f->x[2]);
    put_s(&w, " x3 ");
    put_x(&w, f->x[3]);
    n++;
    LINE_BEGIN();
    put_s(&w, "LR ");
    put_addr(&w, f->lr, f);
    put_s(&w, "  SP ");
    put_x(&w, f->sp);
    n++;
#undef LINE_BEGIN
    return n;
}
