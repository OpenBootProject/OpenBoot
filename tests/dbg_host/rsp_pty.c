// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The RSP stub and the monitor built as a Linux process (spec 8, stock clients). It bridges a pty to
 * rsp_feed, rsp_drain and rsp_tick, so gdb and lldb drive the stub the way the transport will.
 * The fixture is 64 KiB of "DRAM" at the lifeline address (header magic, main_ctx checkpoint
 * pc 0x1000 sp 0x2000, stage MAINLOOP), and a thread plays the main core by answering every
 * mailbox command with "stub ok". Prints "PTY <slave path>" and runs until SIGTERM. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "fake_mem.h"
#include "dbg/dbg_mon.h"
#include "dbg/dbg_rsp.h"

#define RING_BASE 0x10023500000ULL

static lifeline_log_t ring;
static struct dbg_mbox mbox;
static struct dbg_stall stall;
static struct dbg_dwc3 usb;
static struct dbg_link kis;
static struct dbg_console con;
static u32 crashes, redisarm;
static struct dbg_mon mon;
static struct dbg_rsp r;
static u8 rxbuf[0x10000], txbuf[0x20000];
static int master;
static volatile sig_atomic_t stop;

/* dbg_mon.c asks the driver three things; there is no USB in this process. */
bool dwc3_configured(const struct dbg_dwc3 *d)
{
    return false;
}

const char *dwc3_cause_name(u32 cause)
{
    return "?";
}

int dwc3_restart(struct dbg_dwc3 *d, u64 now)
{
    return 0;
}

static void on_term(int sig)
{
    stop = 1;
}

/* The fake clock runs at the real one: 1000 ticks per ms. */
static void clock_update(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    fake_now = (u64)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void *main_core(void *arg)
{
    struct dbg_mbox_req req;
    u32 served = 0;

    while (!stop) {
        if (dbg_mbox_take(&mbox, &served, &req))
            dbg_mbox_answer(&mbox, req.seq, 0, 0, 0, "stub ok");
        usleep(500);
    }
    return NULL;
}

static void fixture(void)
{
    ring.magic = LIFELINE_LOG_MAGIC;
    ring.size = LIFELINE_LOG_SIZE;
    fake_mem_map(RING_BASE, &ring, sizeof ring);
    mbox.magic = DBG_MBOX_MAGIC;
    mbox.main_stage = DBG_STAGE_MAINLOOP;
    mbox.main_ctx_seq = 1;
    mbox.main_ctx.kind = DBG_CTX_CHECKPOINT;
    mbox.main_ctx.pc = 0x1000;
    mbox.main_ctx.sp = 0x2000;
    mbox.cfg.dram[0] = (struct dbg_dram_range){RING_BASE, LIFELINE_LOG_SIZE};
    mbox.cfg.n_dram = 1;
    clock_update();
    stall.hb_changed_at = fake_now;
    mon_init(&mon, &(struct dbg_mon_env){.mbox = &mbox,
                                         .usb = &usb,
                                         .link = &kis,
                                         .con = &con,
                                         .stall = &stall,
                                         .ring = &ring,
                                         .crashes = &crashes,
                                         .wdt_redisarm = &redisarm,
                                         .mbox_timeout_ms = 5000});
    rsp_init(&r, rxbuf, sizeof rxbuf, txbuf, sizeof txbuf,
             &(struct dbg_rsp_env){.mbox = &mbox,
                                   .cfg = &mbox.cfg,
                                   .ring = &ring,
                                   .mon = &mon,
                                   .o_pkt_max = 1024});
}

/* A raw pty. Holding the slave open keeps its termios while no client has it. */
static void open_pty(void)
{
    struct termios t;
    int slave;

    master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0 || grantpt(master) || unlockpt(master) || (slave = open(ptsname(master), O_RDWR | O_NOCTTY)) < 0) {
        perror("rsp_pty: pty");
        exit(1);
    }
    tcgetattr(slave, &t);
    cfmakeraw(&t);
    tcsetattr(slave, TCSANOW, &t);
    printf("PTY %s\n", ptsname(master));
    fflush(stdout);
}

/* One round of the transport's loop: run a waiting packet, send the output. */
static u32 pump(void)
{
    u8 out[4096];
    u32 n;

    clock_update();
    rsp_tick(&r, fake_now);
    n = rsp_drain(&r, out, sizeof out);
    for (u32 off = 0; off < n;) {
        ssize_t w = write(master, out + off, n - off);

        if (w < 0)
            return 0; /* SIGTERM, or the client is gone */
        off += w;
    }
    return n;
}

int main(void)
{
    struct sigaction sa = {.sa_handler = on_term};
    pthread_t tid;

    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    fixture();
    open_pty();
    pthread_create(&tid, NULL, main_core, NULL);
    while (!stop) {
        struct pollfd pfd = {.fd = master, .events = POLLIN};
        u8 in[4096];
        ssize_t n;

        pump();
        if (poll(&pfd, 1, 1) <= 0 || (n = read(master, in, sizeof in)) <= 0)
            continue;
        for (ssize_t off = 0; off < n && !stop;) {
            off += rsp_feed(&r, in + off, n - off, fake_now);
            if (off < n && !pump())
                usleep(200);
        }
    }
    pthread_join(tid, NULL);
    return 0;
}
