// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Runs the real park routine (openboot/src/dbg/dbg_park.S) on QEMU's virt machine at EL2 with two cores, MMU off. Core 1 is started by PSCI CPU_ON and calls dbg_park(slot) with
 * the slot the routine's copy was written to (a different address than the one it is linked at: it must be position independent). Core 0 expects the magic in the slot,
 * the canary "core 1 started" set and no sign of core 1 after dbg_park (the canary behind the call stays 0), core 1 still ON by PSCI (parked, not powered off), and the
 * routine's size inside the slot. Then core 0 writes the go word (an entry address), cleans the line and SEVs: the same core 1 must run the entry (the restart the new
 * image does) and stay ON. The last output line is PASS or FAIL. */
typedef unsigned long u64;
typedef unsigned char u8;

#define UART   ((volatile unsigned int *)0x09000000UL)
#define SLOT   0x43000100UL
#define STARTED ((volatile u64 *)0x43001000UL)
#define AFTER   ((volatile u64 *)0x43001008UL)
#define MAGIC  0x504152414b454421UL
#define CODE_OFF 0x10
#define CODE_MAX 0xf0

extern u8 dbg_park_slot_code[], dbg_park_slot_code_end[];
extern u8 dbg_park_probe_code[], dbg_park_probe_code_end[];
extern u64 dbg_park_probe(u64 target);
#define PROBE_OFF 0xc0
#define PROBE_RET 0x5052UL
extern void second(void);
extern void reborn(void);
extern u8 dbg_park_pad[], dbg_park_pad_probe[], dbg_park_pad_end[];
#define REBORN  ((volatile u64 *)0x43001010UL)
#define REBORN2 ((volatile u64 *)0x43001018UL)
#define SLOT2   0x43000200UL /* the ABI 2 park: only the magic and the go word, the routine is the pad in the text */
#define GO_OFF  0x08

/* What openboot/src/dbg/dbg_vectors.S needs besides its own code: the guard words and the crash path (never reached here). */
volatile unsigned int dbg_guard_armed, dbg_guard_hit;
volatile u64 dbg_guard_esr, dbg_guard_far;
const u64 dbg_stack_top = 0x43003000UL;
extern char dbg_vectors[];
static void putc(char c) { *UART = (unsigned int)c; }
static void puts(const char *s) { while (*s) putc(*s++); }

static u64 smc(u64 fn, u64 a, u64 b, u64 c)
{
    register u64 x0 __asm__("x0") = fn, x1 __asm__("x1") = a, x2 __asm__("x2") = b, x3 __asm__("x3") = c;

    __asm__ volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}

static u64 ticks(void)
{
    u64 v;

    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
}

static int check(const char *what, int ok)
{
    puts(what);
    puts(ok ? ": ok\n" : ": FAILED\n");
    return ok;
}

void dbg_crash_restart(void *f)
{
    (void)f;
    puts("unexpected crash path in the debug vectors\nFAIL\n");
    for (;;)
        __asm__ volatile("wfi");
}

void main(void)
{
    volatile u8 *slot = (volatile u8 *)SLOT;
    u64 n = (u64)(dbg_park_slot_code_end - dbg_park_slot_code), freq, t0, rc;
    int ok = 1;

    for (u64 i = 0; i < 0x100; i++)
        slot[i] = 0;
    *STARTED = 0;
    *AFTER = 0;
    for (u64 i = 0; i < n; i++)
        slot[CODE_OFF + i] = dbg_park_slot_code[i];
    __asm__ volatile("dc cvau, %0\n\tic ivau, %0\n\tdsb sy\n\tisb" ::"r"(SLOT + CODE_OFF) : "memory");
    ok &= check("the routine fits the slot", n <= PROBE_OFF - CODE_OFF && n > 0);
    {
        u64 np = (u64)(dbg_park_probe_code_end - dbg_park_probe_code);

        for (u64 i = 0; i < np; i++)
            slot[PROBE_OFF + i] = dbg_park_probe_code[i];
        __asm__ volatile("dc cvau, %0\n\tic ivau, %0\n\tdsb sy\n\tisb" ::"r"(SLOT + PROBE_OFF) : "memory");
        ok &= check("the probe pair fits behind the routine", np > 0 && PROBE_OFF + np <= 0x100);
        ok &= check("the probe runs the pair with the MMU off and comes back", dbg_park_probe(SLOT + PROBE_OFF) == PROBE_RET);
        /* a fetch that faults (beyond the physical address size: an instruction abort with the MMU off) comes back through the debug vectors with 0 */
        __asm__ volatile("msr vbar_el2, %0\n\tisb" ::"r"(dbg_vectors) : "memory");
        dbg_guard_hit = 0;
        dbg_guard_armed = 1;
        rc = dbg_park_probe(0x0000ffff00000000UL);
        dbg_guard_armed = 0;
        ok &= check("a faulting probe fetch returns 0 to the caller", rc == 0);
        ok &= check("the guard saw an instruction abort at this EL", dbg_guard_hit == 1 && (dbg_guard_esr >> 26) == 0x21);
    }
    ok &= check("the pad's probe pair runs in place with the MMU off", dbg_park_probe((u64)dbg_park_pad_probe) == PROBE_RET);
    ok &= check("the pad fits a vector slot", (u64)(dbg_park_pad_end - dbg_park_pad) <= 0x80);
    for (u64 i = 0; i < 0x100; i++)
        ((volatile u8 *)SLOT2)[i] = 0;
    *REBORN2 = 0;
    rc = smc(0xC4000003UL, 1, (u64)second, SLOT); /* PSCI CPU_ON */
    ok &= check("core 1 started", rc == 0);
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    t0 = ticks();
    while (ticks() - t0 < freq / 2 && *(volatile u64 *)SLOT != MAGIC)
        ;
    ok &= check("the magic is in the slot", *(volatile u64 *)SLOT == MAGIC);
    ok &= check("core 1 reached dbg_park", *STARTED == 1);
    t0 = ticks();
    while (ticks() - t0 < freq / 10)
        ;
    ok &= check("nothing runs on core 1 after the park", *AFTER == 0);
    ok &= check("core 1 is still on (parked, not powered off)", smc(0xC4000004UL, 1, 0, 0) == 0); /* PSCI AFFINITY_INFO: 0 = ON */
    /* the go word: the new image writes its reset vector, cleans the line and SEVs; the parked core jumps there */
    ok &= check("the parked core has not run the new entry before the go word", *REBORN == 0);
    *(volatile u64 *)(SLOT + GO_OFF) = (u64)reborn;
    __asm__ volatile("dc civac, %0\n\tdsb sy\n\tsev" ::"r"(SLOT + GO_OFF) : "memory");
    t0 = ticks();
    while (ticks() - t0 < freq / 2 && *REBORN != 1)
        ;
    ok &= check("the same core runs the new entry after the go word", *REBORN == 1);
    ok &= check("core 1 is still on after the restart", smc(0xC4000004UL, 1, 0, 0) == 0);
    /* ABI 2: the restarted core parks again, in the park pad in the text (dbg_park(slot2, 1)); the slot holds only the magic and the go word */
    t0 = ticks();
    while (ticks() - t0 < freq / 2 && *(volatile u64 *)SLOT2 != MAGIC)
        ;
    ok &= check("the pad stored the magic in its slot", *(volatile u64 *)SLOT2 == MAGIC);
    ok &= check("the pad's slot holds no code (only magic and go word)", *(volatile u64 *)(SLOT2 + CODE_OFF) == 0);
    ok &= check("core 1 is still on while parked in the pad", smc(0xC4000004UL, 1, 0, 0) == 0);
    *(volatile u64 *)(SLOT2 + GO_OFF) = (u64)reborn;
    __asm__ volatile("dc civac, %0\n\tdsb sy\n\tsev" ::"r"(SLOT2 + GO_OFF) : "memory");
    t0 = ticks();
    while (ticks() - t0 < freq / 2 && *REBORN2 != 1)
        ;
    ok &= check("the same core runs the new entry after the pad's go word", *REBORN2 == 1);
    puts(ok ? "PASS\n" : "FAIL\n");
    smc(0x84000008UL, 0, 0, 0); /* SYSTEM_OFF */
    for (;;)
        __asm__ volatile("wfi");
}
