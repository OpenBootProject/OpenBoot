// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Runs the real relocation stub (openboot/src/chainload_asm.S, the one `sideload image` copies to the stub page and chainload_image uses) on QEMU's
 * virt machine, MMU and caches off like the handover: x0 boot args, x1 source, x2 destination, x3 length, x4 entry. The destination gets the
 * image and the zero tail behind it, the guard bytes around it stay, the source stays, and the entry sees x0 unchanged. Output on the PL011; the
 * last line is PASS or FAIL. Freestanding, byte accesses only (with the MMU off the memory is device memory). */
typedef unsigned long u64;
typedef unsigned char u8;

#define UART   ((volatile unsigned int *)0x09000000UL)
#define SRC    0x41000000UL
#define DST    0x42000000UL
#define STUB   0x43000000UL
#define IMAGE  0x20000UL /* the "image" bytes */
#define TAIL   0x4000UL  /* the zeroed tail behind it that the stub copies too */
#define LEN    (IMAGE + TAIL)
#define GUARD  64UL
#define MAGIC  0x626f6f7461726773UL

extern u8 _chainload_stub_start[], _chainload_stub_end[];

static void putc(char c)
{
    *UART = (unsigned int)c;
}

static void puts(const char *s)
{
    while (*s)
        putc(*s++);
}

static void put_hex(u64 v)
{
    for (int i = 60; i >= 0; i -= 4)
        putc("0123456789abcdef"[(v >> i) & 15]);
}

static void poweroff(void)
{
    register u64 x0 __asm__("x0") = 0x84000008; /* PSCI SYSTEM_OFF */
    __asm__ volatile("hvc #0" ::"r"(x0));
    for (;;)
        __asm__ volatile("wfi");
}

static u8 pat(u64 i)
{
    return (u8)(i * 7 + (i >> 8) * 13 + 3);
}

static int check(const char *what, int ok)
{
    puts(what);
    puts(ok ? ": ok\n" : ": FAILED\n");
    return ok;
}

/* The stub's `br x4` lands here with the registers it was entered with. */
void after(u64 x0)
{
    int ok = 1;
    volatile u8 *src = (volatile u8 *)SRC, *dst = (volatile u8 *)DST;
    u64 bad = 0, first = 0;

    ok &= check("x0 reaches the entry unchanged", x0 == MAGIC);
    for (u64 i = 0; i < IMAGE; i++) {
        if (dst[i] != pat(i) && !bad++)
            first = i;
    }
    ok &= check("image bytes at the destination", bad == 0);
    if (bad) {
        puts("first bad offset 0x");
        put_hex(first);
        putc('\n');
    }
    bad = 0;
    for (u64 i = IMAGE; i < LEN; i++)
        bad += dst[i] != 0;
    ok &= check("zero tail copied behind the image", bad == 0);
    bad = 0;
    for (u64 i = 0; i < GUARD; i++)
        bad += (dst[-1 - (long)i] != 0xbb) + (dst[LEN + i] != 0xbb);
    ok &= check("guard bytes around the destination untouched", bad == 0);
    bad = 0;
    for (u64 i = 0; i < IMAGE; i++)
        bad += src[i] != pat(i);
    ok &= check("source untouched", bad == 0);
    puts(ok ? "PASS\n" : "FAIL\n");
    poweroff();
}

void main(void)
{
    volatile u8 *src = (volatile u8 *)SRC, *dst = (volatile u8 *)DST, *stub = (volatile u8 *)STUB;
    u64 n = (u64)(_chainload_stub_end - _chainload_stub_start);

    for (u64 i = 0; i < IMAGE; i++)
        src[i] = pat(i);
    for (u64 i = IMAGE; i < LEN; i++)
        src[i] = 0;
    for (u64 i = 0; i < LEN; i++)
        dst[i] = 0xaa;
    for (u64 i = 0; i < GUARD; i++) {
        dst[-1 - (long)i] = 0xbb;
        dst[LEN + i] = 0xbb;
    }
    for (u64 i = 0; i < n; i++)
        stub[i] = _chainload_stub_start[i];
    __asm__ volatile("dc cvau, %0\n\tic ivau, %0\n\tdsb sy\n\tisb" ::"r"(STUB) : "memory");
    puts("stub bytes: 0x");
    put_hex(n);
    putc('\n');
    {
        register u64 x0 __asm__("x0") = MAGIC;
        register u64 x1 __asm__("x1") = SRC;
        register u64 x2 __asm__("x2") = DST;
        register u64 x3 __asm__("x3") = LEN;
        register u64 x4 __asm__("x4") = (u64)after;
        register u64 x5 __asm__("x5") = STUB;

        __asm__ volatile("br x5" ::"r"(x0), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5));
    }
}
