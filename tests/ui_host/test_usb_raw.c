// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* openboot_usb_raw.c on the host: the real per-port host table, start-up checks, step list, manager and tick, against
 * a fake register file, a fake ADT and a fake xHCI. Drives the ports through openboot_usb_start()/openboot_usb_tick()
 * with a fake clock (test_now, the same time the tick is called with). */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "../../openboot/src/openboot_usb_raw.c"

/* The step, ADT and per-step result lines are traces behind `log verbose usb` (log_verbose.h): every scenario below that reads them runs with the switch on; the one that
 * checks a normal boot (quiet_boot_prints_milestones_and_failures_only) turns it off. */
volatile u32 log_verbose_mask = LV_USB;

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "CHECK failed at %d: %s\n", __LINE__, #x); return 1; } } while (0)

/* ---- fake register file ---- */
static struct { u64 addr; u32 value; } regs[512];
static unsigned reg_count;
static u32 fake_op[2][0x200]; /* operational registers of drd1 [0] and drd2 [1]; PORTSC at +0x400 */
static unsigned drd0_touches, drd2_writes, drd2_reads, drd1_writes, adt_drd2_lookups, pmgr_drd2_paths;
static unsigned drd2_portsc_reads; /* reads of drd2's PORTSC (+0x400, +0x410): the one register an empty port still reads */
static u64 delayed_ms;
static u64 watch_addr; /* the log length at the first access to it: what was announced before */
static unsigned watch_len;
static int watch_hit;

static unsigned reg_find(u64 addr)
{
    for (unsigned i = 0; i < reg_count; i++)
        if (regs[i].addr == addr)
            return i;
    regs[reg_count].addr = addr;
    regs[reg_count].value = 0;
    return reg_count++;
}

static unsigned log_len;
static u32 test_now;                 /* fake ui_clock_ms() and the time of the tick being run */
static u32 cur_step;                 /* the last "usb-drd2: step N" line */
static u32 announce_ms[64], work_ms[64];
static u8 work_seen[64];
static unsigned early_touch;         /* a drd2 register touched within 100 ms of its step line, in the auto run */
static int auto_timing;

u32 ui_clock_ms(void) { return test_now; }

static void touch(u64 addr, int write)
{
    if (addr >> 24 == 0x382 && cur_step && cur_step < 64 && !work_seen[cur_step]) {
        work_seen[cur_step] = 1;
        work_ms[cur_step] = test_now;
        if (auto_timing && test_now - announce_ms[cur_step] < 100)
            early_touch++;
    }
    if (watch_addr && addr == watch_addr && !watch_hit) {
        watch_hit = 1;
        watch_len = log_len;
    }
    if (addr >> 24 == 0x2a2)
        drd0_touches++;
    if (write && addr >> 24 == 0x382)
        drd2_writes++;
    if (!write && addr >> 24 == 0x382)
        drd2_reads++;
    if (write && addr >> 24 == 0x2aa)
        drd1_writes++;
}

/* fake clock for the reset hook wait: every call is 1 us, 1 tick = 1 us */
u64 get_ticks(void)
{
    static u64 now;
    return ++now;
}

u64 ticks_to_usecs(u64 ticks)
{
    return ticks;
}

u32 read32(u64 addr)
{
    if (addr >= (u64)(uintptr_t)fake_op && addr < (u64)(uintptr_t)fake_op + sizeof(fake_op)) {
        u64 offset = addr - (u64)(uintptr_t)fake_op[1];
        if (offset == 0x400 || offset == 0x410)
            drd2_portsc_reads++;
        return *(volatile u32 *)(uintptr_t)addr;
    }
    touch(addr, 0);
    return regs[reg_find(addr)].value;
}

void write32(u64 addr, u32 data)
{
    if (addr >= (u64)(uintptr_t)fake_op && addr < (u64)(uintptr_t)fake_op + sizeof(fake_op)) {
        *(volatile u32 *)(uintptr_t)addr = data;
        return;
    }
    touch(addr, 1);
    regs[reg_find(addr)].value = data;
}

static char logbuf[1 << 16];

void usb_test_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(logbuf + log_len, sizeof(logbuf) - log_len, fmt, ap);
    va_end(ap);
    unsigned step;
    if (n > 0 && sscanf(logbuf + log_len, "usb-drd2: step %u", &step) == 1 && step < 64) {
        cur_step = step;
        announce_ms[step] = test_now;
    }
    if (n > 0 && log_len + (unsigned)n < sizeof(logbuf))
        log_len += (unsigned)n;
}

void usb_test_delay(u32 ms) { delayed_ms += ms; }

static unsigned count_log(const char *needle)
{
    unsigned n = 0;
    for (const char *p = logbuf; (p = strstr(p, needle)); p += strlen(needle))
        n++;
    return n;
}

/* ---- fake ADT: node id = kind * 1000 + drd * 10, +1 for the mapper child of a dart ---- */
void *adt = (void *)1;
enum { K_DRD = 1, K_DART, K_ATC };

static int node_for(const char *path)
{
    unsigned n;
    int kind = 0;
    if (sscanf(path, "/arm-io/usb-drd%u", &n) == 1)
        kind = K_DRD;
    else if (sscanf(path, "/arm-io/dart-usb%u", &n) == 1)
        kind = K_DART;
    else if (sscanf(path, "/arm-io/atc-phy%u", &n) == 1)
        kind = K_ATC;
    if (!kind)
        return -1;
    adt_drd2_lookups += n == 2;
    return kind * 1000 + (int)n * 10;
}

int adt_path_offset(const void *a, const char *path) { (void)a; return node_for(path); }

int adt_path_offset_trace(const void *a, const char *path, int *offsets)
{
    (void)a;
    offsets[0] = node_for(path);
    return offsets[0];
}

int adt_get_reg(const void *a, int *path, const char *prop, int idx, u64 *addr, u64 *size)
{
    (void)a; (void)prop; (void)size;
    const struct openboot_usb_port *p = openboot_usb_port_find((u32)(path[0] % 1000) / 10);
    if (!p)
        return -1;
    switch (path[0] / 1000) {
        case K_DRD: *addr = idx == 0 ? p->drd_base : idx == 1 ? p->config_base : idx == 3 ? p->pipe_base : p->power_base; return 0;
        case K_DART: *addr = p->dart_base; return 0;
        case K_ATC: *addr = p->phy_base; return 0;
    }
    return -1;
}

int adt_get_child_count(const void *a, int offset) { (void)a; (void)offset; return 1; }
int adt_first_child_offset(const void *a, int offset) { (void)a; return offset + 1; }

const char *adt_get_name(const void *a, int offset)
{
    static char name[24];
    (void)a;
    snprintf(name, sizeof(name), "mapper-usb%d", (offset % 1000) / 10);
    return name;
}

const void *adt_getprop(const void *a, int offset, const char *name, u32 *length)
{
    static const u8 sid[4] = {1, 0, 0, 0}, phandle[4] = {0xae, 0x02, 0, 0};
    (void)a;
    *length = 4;
    if (!strcmp(name, "reg") && offset % 10 == 1)
        return sid;
    if (!strcmp(name, "AAPL,phandle") || !strcmp(name, "iommu-parent"))
        return phandle;
    return 0;
}

/* ---- pmgr, phy, ui ---- */
static unsigned drd0_power_paths;
static int phy_rc, phy_makes_run;
static unsigned phy_calls[3];

int pmgr_adt_power_enable(const char *path)
{
    if (strstr(path, "usb-drd0") || strstr(path, "dart-usb0") || strstr(path, "atc-phy0"))
        drd0_power_paths++;
    if (strstr(path, "usb-drd2") || strstr(path, "dart-usb2") || strstr(path, "atc-phy2"))
        pmgr_drd2_paths++;
    return 0;
}

int usb_phy_bringup(u32 idx)
{
    const struct openboot_usb_port *p = openboot_usb_port_find(idx);
    if (idx < 3)
        phy_calls[idx]++;
    if (p && phy_makes_run)
        regs[reg_find(p->phy_base + PHY_USBCTL)].value = PHY_USBCTL_RUN;
    return phy_rc;
}

static int win_enabled = -1; /* UIB_USB as the ports left it: -1 never touched */
static char win_name[64], win_sub[64];
static uint8_t win_esp[16]; /* the GUID the ports last gave UIB_USB */

void ui_entry_set(int idx, int enabled, const char *sub)
{
    if (idx != UIB_USB)
        return;
    win_enabled = enabled;
    snprintf(win_sub, sizeof(win_sub), "%s", sub ? sub : "");
}
void ui_usb_media_detached(void)
{
    memset(win_esp, 0, sizeof win_esp);
    ui_entry_set(UIB_USB, 0, "USB mass storage detached");
}
void ui_entry_esp(int idx, const uint8_t esp[16])
{
    if (idx == UIB_USB)
        memcpy(win_esp, esp, 16);
}
void ui_entry_name(int idx, const char *name)
{
    if (idx == UIB_USB)
        snprintf(win_name, sizeof(win_name), "%s", name);
}

/* ---- fake xHCI: only the calls the manager makes before a device is readable ---- */
static unsigned init_calls[2], enable_calls[2], address_calls[2];
static int init_rc[2], enable_rc[2], address_rc[2];

static unsigned which(const struct openboot_xhci *x) { return (u64)(uintptr_t)x->mmio == openboot_usb_ports[0].drd_base ? 0 : 1; }

int openboot_xhci_init(struct openboot_xhci *x)
{
    unsigned i = which(x);
    init_calls[i]++;
    x->operational = fake_op[i];
    return init_rc[i];
}
int openboot_xhci_enable_slot(struct openboot_xhci *x) { enable_calls[which(x)]++; return enable_rc[which(x)]; }
int openboot_xhci_address_device(struct openboot_xhci *x, uint32_t s, uint32_t m, uint32_t b) { (void)s; (void)m; (void)b; address_calls[which(x)]++; return address_rc[which(x)]; }
int openboot_xhci_get_device_descriptor(struct openboot_xhci *x, void *b, uint32_t n) { (void)x; memset(b, 0, n); return 0; }
static int media_ok[2]; /* the device on drd1 [0] / drd2 [1] is a mass-storage stick with BOOTAA64.EFI */
static const u8 bot_config[32] = {9, 2, 32, 0, 1, 1, 0, 0x80, 50,        /* configuration */
                                  9, 4, 0, 0, 2, 8, 6, 80, 0,            /* interface: mass storage, SCSI, BOT */
                                  7, 5, 0x81, 2, 0, 2, 0,                /* bulk IN 1 */
                                  7, 5, 0x02, 2, 0, 2, 0};               /* bulk OUT 2 */
int openboot_xhci_get_configuration_descriptor(struct openboot_xhci *x, void *b, uint32_t n)
{
    if (!media_ok[which(x)] || n > sizeof(bot_config))
        return OPENBOOT_XHCI_ERR_DEVICE;
    memcpy(b, bot_config, n);
    return 0;
}
int openboot_xhci_set_configuration(struct openboot_xhci *x, uint32_t c) { (void)c; return media_ok[which(x)] ? 0 : -1; }
int openboot_xhci_configure_bulk(struct openboot_xhci *x, uint32_t o, uint32_t i, uint32_t m) { (void)o; (void)i; (void)m; return media_ok[which(x)] ? 0 : -1; }
int openboot_xhci_bulk_read(void *c, void *b, size_t n, size_t *a) { (void)c; (void)b; (void)n; (void)a; return -1; }
int openboot_xhci_bulk_write(void *c, const void *b, size_t n, size_t *a) { (void)c; (void)b; (void)n; (void)a; return -1; }
int openboot_usb_msc_init(struct openboot_usb_msc *m, void *c, openboot_usb_bulk_read_fn r, openboot_usb_bulk_write_fn w)
{
    (void)r; (void)w;
    if (!media_ok[which(c)])
        return -1;
    m->block_size = 512;
    m->last_lba = 999;
    return 0;
}
int openboot_usb_msc_read_bytes(void *c, uint64_t o, void *b, size_t n) { (void)c; (void)o; (void)b; (void)n; return -1; }
int openboot_block_reader_read(void *c, uint64_t o, void *b, size_t n) { (void)c; (void)o; (void)b; (void)n; return -1; }
static unsigned volume_port(const struct openboot_uefi_volume *v) { return v == &hosts[0].volume ? 0 : 1; }
int openboot_media_find_boot(struct openboot_uefi_volume *v, struct openboot_media_reader *r, void *d, openboot_storage_read_fn f, uint32_t bs, uint64_t bc, const char *p, struct openboot_media_boot *i) { (void)r; (void)d; (void)f; (void)bs; (void)bc; (void)p; (void)i; return media_ok[volume_port(v)] ? 0 : -1; }
int openboot_media_describe(struct openboot_uefi_volume *v, const struct openboot_media_boot *i, struct openboot_media_description *d)
{
    (void)i;
    if (!media_ok[volume_port(v)])
        return -1;
    snprintf(d->volume, sizeof(d->volume), "VOL%u", volume_port(v) + 1);
    snprintf(d->fs, sizeof(d->fs), "FAT32");
    snprintf(d->payload, sizeof(d->payload), "PAYLOAD%u", volume_port(v) + 1);
    memset(d->esp, 0xA0 + (int)volume_port(v) + 1, sizeof d->esp); /* each port's medium has its own partition GUID */
    return 0;
}

/* ---- scenario plumbing ---- */
#define PORTSC_HS 0x400
#define PLUGGED 0xe03u /* CCS | PED | speed 3 */

static void port_plug(unsigned i, int plugged) { fake_op[i][PORTSC_HS / 4] = plugged ? PLUGGED : 0; }

static void world(void)
{
    memset(regs, 0, sizeof(regs));
    memset(fake_op, 0, sizeof(fake_op));
    memset(hosts, 0, sizeof(hosts));
    memset(init_calls, 0, sizeof(init_calls));
    memset(enable_calls, 0, sizeof(enable_calls));
    memset(address_calls, 0, sizeof(address_calls));
    memset(init_rc, 0, sizeof(init_rc));
    memset(enable_rc, 0, sizeof(enable_rc));
    memset(address_rc, 0, sizeof(address_rc));
    memset(phy_calls, 0, sizeof(phy_calls));
    memset(logbuf, 0, sizeof(logbuf));
    memset(media_ok, 0, sizeof(media_ok));
    memset(announce_ms, 0, sizeof(announce_ms));
    memset(work_ms, 0, sizeof(work_ms));
    memset(work_seen, 0, sizeof(work_seen));
    test_now = cur_step = early_touch = auto_timing = 0;
    win_enabled = -1;
    win_name[0] = win_sub[0] = 0;
    memset(win_esp, 0, sizeof win_esp);
    reg_count = log_len = 0;
    drd0_touches = drd2_writes = drd2_reads = drd1_writes = drd0_power_paths = drd2_portsc_reads = 0;
    adt_drd2_lookups = pmgr_drd2_paths = 0;
    watch_addr = watch_len = watch_hit = 0;
    delayed_ms = 0;
    phy_rc = 0;
    phy_makes_run = 0;
    for (unsigned i = 0; i < OPENBOOT_USB_PORT_COUNT; i++) {
        const struct openboot_usb_port *p = &openboot_usb_ports[i];
        regs[reg_find(p->power_base + 0x08)].value = 1; /* power_d0 sees the block come up */
        regs[reg_find(p->pipe_base + 0x0c)].value = 2;
        regs[reg_find(p->phy_base + PHY_USBCTL)].value = PHY_USBCTL_RUN;
        for (u32 k = 0; k < p->chain_count; k++)
            regs[reg_find(p->chain[k].ps)].value = PMGR_PS_ACTIVE << 4;
    }
}

static void run(u32 from, u32 to)
{
    for (u32 t = from; t < to; t++) {
        test_now = t;
        openboot_usb_tick(t);
    }
}

/* The fake clock goes on for ms more milliseconds, one tick each. */
static void advance(u32 ms)
{
    u32 from = test_now + 1;
    run(from, from + ms);
}

#define PARK_MSG "usb-drd2: xHCI does not complete commands, port parked until re-plug"

/* drd2 is ticked by hand: one "usb2 tick" is one manager stage, whatever the retry timer says. */
static void usb2_ticks(unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        openboot_usb2_tick();
}

/* Everything of drd2 that could touch the machine: the ADT, PMGR, a register, the PHY, the DART/xHCI init. */
static int drd2_untouched(void)
{
    CHECK(drd2_reads == 0 && drd2_writes == 0);
    CHECK(adt_drd2_lookups == 0 && pmgr_drd2_paths == 0 && phy_calls[2] == 0);
    CHECK(init_calls[1] == 0 && enable_calls[1] == 0 && address_calls[1] == 0);
    CHECK(count_log("usb-drd2") == 0);
    CHECK(!hosts[1].controller_up && hosts[1].step_no == 0);
    for (u32 k = 0; k < openboot_usb_ports[1].chain_count; k++)
        CHECK(regs[reg_find(openboot_usb_ports[1].chain[k].ps)].value == PMGR_PS_ACTIVE << 4); /* never rewritten */
    return 0;
}

/* Boot starts drd1 and leaves drd2 alone for the first 3 s, with or without a device on it. */
static int boot_leaves_drd2_alone_for_three_seconds(void)
{
    world();
    port_plug(0, 1);
    port_plug(1, 1);
    openboot_usb_start();
    CHECK(hosts[1].auto_state == AUTO_WAIT);
    run(0, 3000);
    CHECK(init_calls[0] == 1 && enable_calls[0] >= 2); /* drd1 runs as before */
    CHECK(count_log("usb-drd1: host port\n") == 1 && count_log("usb-drd1: checks passed\n") == 1);
    CHECK(count_log("step") == 0 && delayed_ms < 3000 * 2); /* drd1 has no step lines and no step delay */
    CHECK(drd0_touches == 0 && drd0_power_paths == 0 && phy_calls[0] == 0);
    CHECK(hosts[1].auto_state == AUTO_WAIT);
    return drd2_untouched();
}

/* drd1 keeps retrying a timed-out command every second exactly as before: it is the proven port. */
static int drd1_retries_unchanged(void)
{
    world();
    port_plug(0, 1);
    enable_rc[0] = OPENBOOT_XHCI_ERR_IO;
    openboot_usb_start();
    run(0, 3000);
    CHECK(init_calls[0] == 1 && enable_calls[0] >= 2);
    if (drd2_untouched())
        return 1;
    run(3000, 6500); /* drd2 starts by itself now, an empty port: drd1 does not notice */
    CHECK(init_calls[0] == 1);
    CHECK(enable_calls[0] >= 6);
    CHECK(!hosts[0].parked);
    CHECK(count_log("parked") == 0);
    CHECK(drd0_touches == 0 && drd0_power_paths == 0 && phy_calls[0] == 0);
    CHECK(count_log("usb-drd1: step") == 0);
    return 0;
}

static const char *const expected_steps[] = {
    "usb-drd2: step 1 ADT cross-check of the six bases (usb-drd2, dart-usb2, atc-phy2) ...\n",
    "usb-drd2: step 2 DART gate (dart-usb2: one mapper child, SID 1) ...\n",
    "usb-drd2: step 3 pmgr enable /arm-io/atc-phy2 ...\n",
    "usb-drd2: step 4 pmgr enable /arm-io/dart-usb2 ...\n",
    "usb-drd2: step 5 pmgr enable /arm-io/usb-drd2 ...\n",
    "usb-drd2: step 6 read PS ATC2_USB_AON id=0x10a at 0x288300178 ...\n",
    "usb-drd2: step 7 read PS ATC2_COMMON id=0x3d at 0x280600238 ...\n",
    "usb-drd2: step 8 read PS ATC2_PHYMXWRAP id=0x10c at 0x288300188 ...\n",
    "usb-drd2: step 9 read PS ATC2_USB id=0x10b at 0x288300180 ...\n",
    "usb-drd2: step 10 read atc-phy2 USBCTL at 0x382a90000 ...\n",
    "usb-drd2: step 11 DART tunable +0x20c (mask 0x80000121 value 0x80000121) ...\n",
    "usb-drd2: step 12 DART tunable +0x220 (mask 0x00000f0f value 0x00000f0f) ...\n",
    "usb-drd2: step 13 DART tunable +0x224 (mask 0x0000ffff value 0x00000909) ...\n",
    "usb-drd2: step 14 DART tunable +0x300 (mask 0x00001f31 value 0x00000001) ...\n",
    "usb-drd2: step 15 DART tunable +0x308 (mask 0x3ffffffc value 0x10000000) ...\n",
    "usb-drd2: step 16 DART tunable +0x310 (mask 0x3ffffffc value 0x3ffffffc) ...\n",
    "usb-drd2: step 17 DART write +0xc00 <- 2 at 0x382f80c00 ...\n",
    "usb-drd2: step 18 DART TTBR +0x1404 <- root table ",
    "usb-drd2: step 19 DART TCR +0x1004 <- 1 (enable translation) ...\n",
    "usb-drd2: step 20 DART TLB flush +0x80 <- 0x101 ...\n",
    "usb-drd2: step 21 DWC3 GCTL host mode at 0x38228c110 ...\n",
    "usb-drd2: step 22 power_d0 (pipe handler 0x382a84000, power block 0x382a80000) ...\n",
    "usb-drd2: step 23 DWC3 host tunables ...\n",
    "usb-drd2: step 24 xHCI init (DWC3 reset, halt, reset, rings, run) ...\n",
    "usb-drd2: step 25 port reset (waits up to 2 s for a device) ...\n",
};
#define EXPECTED_STEPS (sizeof(expected_steps) / sizeof(expected_steps[0]))

/* "usb2 start": every step line in this order, each announced before its result line, with a delay
 * after it, and the controller is up. */
static int usb2_start_steps_in_order(void)
{
    world();
    port_plug(1, 1);
    CHECK(openboot_usb2_start() == 0);
    CHECK(hosts[1].controller_up && !hosts[1].skipped);
    CHECK(hosts[1].step_no == EXPECTED_STEPS);
    const char *at = logbuf;
    for (unsigned i = 0; i < EXPECTED_STEPS; i++) {
        at = strstr(at, expected_steps[i]);
        if (!at) {
            fprintf(stderr, "missing or out of order: %s", expected_steps[i]);
            return 1;
        }
        at += strlen(expected_steps[i]);
    }
    CHECK(count_log("usb-drd2: step ") == EXPECTED_STEPS);
    CHECK(delayed_ms >= (u64)EXPECTED_STEPS * STEP_DELAY_MS);
    CHECK(count_log("usb-drd2: usb2 start: done rc=0 after 25 steps, controller up\n") == 1);
    CHECK(count_log("usb-drd1:") == 0);
    CHECK(init_calls[1] == 1 && phy_calls[2] == 0 && drd0_touches == 0 && drd0_power_paths == 0);
    CHECK(drd1_writes == 0 && init_calls[0] == 0);
    /* after the bring-up drd2 ticks like drd1: the next stage runs by itself, silently */
    CHECK(!hosts[1].stepping);
    run(0, 3000);
    CHECK(enable_calls[1] >= 1);
    CHECK(count_log("usb-drd2: step ") == EXPECTED_STEPS);
    return 0;
}

/* The step line is in the log before the first access of the register it announces. */
static int step_line_comes_before_the_register(void)
{
    const struct openboot_usb_port *p = &openboot_usb_ports[1];
    struct { u64 addr; const char *step; } cases[] = {
        {p->chain[1].ps, "step 7 read PS ATC2_COMMON"},
        {p->phy_base + PHY_USBCTL, "step 10 read atc-phy2 USBCTL"},
        {p->dart_base + 0x20c, "step 11 DART tunable +0x20c"},
        {p->dart_base + 0xc00, "step 17 DART write +0xc00"},
        {p->dart_base + 0x1404, "step 18 DART TTBR"},
        {p->dart_base + 0x80, "step 20 DART TLB flush"},
        {p->drd_base + 0xc110, "step 21 DWC3 GCTL host mode"},
        {p->pipe_base + 0x1c, "step 22 power_d0"},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        world();
        port_plug(1, 1);
        watch_addr = cases[i].addr;
        CHECK(openboot_usb2_start() == 0 && watch_hit);
        const char *step = strstr(logbuf, cases[i].step);
        if (!step || (unsigned)(step - logbuf) >= watch_len) {
            fprintf(stderr, "step line not before %#lx: %s\n", (unsigned long)cases[i].addr, cases[i].step);
            return 1;
        }
    }
    return 0;
}

/* A failed check stops the bring-up where it failed: no DART, no xHCI, no tick. */
static int usb2_start_skip_message_is_accurate(void)
{
    world();
    port_plug(0, 0);
    regs[reg_find(openboot_usb_ports[1].phy_base + PHY_USBCTL)].value = 0; /* PHY session not up */
    openboot_usb_start();
    CHECK(openboot_usb2_start() == -33); /* takes over from the automatic bring-up that was still waiting */
    CHECK(count_log("usb-drd2: automatic bring-up cancelled, usb2 start takes over\n") == 1);
    CHECK(hosts[1].auto_state == AUTO_DONE);
    CHECK(hosts[1].skipped && !hosts[1].controller_up);
    CHECK(phy_calls[2] == 1);
    CHECK(count_log("usb-drd2: step 11 usb_phy_bringup(2), the USB2 session is not running ...\n") == 1);
    CHECK(count_log("usb-drd2: SKIPPED rc=-33, DART and xHCI controller left untouched "
                    "(PHY/power set up by usb_init and the start-up checks only)\n") == 1);
    CHECK(count_log("usb-drd2: usb2 start: done rc=-33 after 11 steps, controller not started\n") == 1);
    CHECK(count_log("DART tunable") == 0);
    CHECK(openboot_usb2_tick() == -1);
    run(0, 6000); /* the cancelled automatic start does not come back at 3 s */
    CHECK(init_calls[1] == 0 && enable_calls[1] == 0);
    CHECK(count_log("auto bring-up") == 0);
    CHECK(drd2_writes == 0); /* the stub bring-up writes nothing: the host stack itself wrote no drd2 register */
    CHECK(!hosts[0].skipped && init_calls[0] == 1);
    return 0;
}

/* The xHCI did not start: usb2 start says so and usb2 tick will not enumerate on it. */
static int usb2_tick_needs_a_started_controller(void)
{
    world();
    port_plug(1, 1);
    CHECK(openboot_usb2_tick() == -1); /* before usb2 start: nothing touched */
    CHECK(drd2_reads == 0 && drd2_writes == 0 && adt_drd2_lookups == 0 && pmgr_drd2_paths == 0);
    init_rc[1] = -5;
    CHECK(openboot_usb2_start() == -5);
    CHECK(!hosts[1].controller_up);
    CHECK(count_log("usb-drd2: usb2 start: done rc=-5 after 24 steps, controller not started\n") == 1);
    CHECK(openboot_usb2_tick() == -1);
    CHECK(enable_calls[1] == 0);
    return 0;
}

/* No device on the port: the bring-up is done, the controller is up, the tick idles. */
static int usb2_start_without_a_device(void)
{
    world();
    CHECK(openboot_usb2_start() == 0);
    CHECK(hosts[1].controller_up);
    CHECK(count_log("usb-drd2: init: port reset rc=-50\n") == 1);
    CHECK(openboot_usb2_tick() == OPENBOOT_USB_ABSENT);
    CHECK(enable_calls[1] == 0);
    return 0;
}

/* drd2: a controller that never completes Enable Slot is tried once, then left alone until re-plug. */
static int drd2_enable_slot_timeout_parks(void)
{
    world();
    port_plug(1, 1);
    enable_rc[1] = OPENBOOT_XHCI_ERR_IO;
    CHECK(openboot_usb2_start() == 0);
    usb2_ticks(10);
    CHECK(init_calls[1] == 1);
    CHECK(enable_calls[1] == 1);
    CHECK(hosts[1].parked);
    CHECK(count_log(PARK_MSG) == 1);
    CHECK(hosts[1].manager.state == OPENBOOT_USB_ABSENT);

    /* unplug clears the park; the re-plug re-initialises the xHCI (paced, the controller was used) and gets one more try */
    port_plug(1, 0);
    advance(1500);
    CHECK(!hosts[1].parked);
    port_plug(1, 1);
    advance(4000);
    CHECK(count_log("usb-drd2: re-plug init: start, DWC3 host tunables, xHCI init, port reset (the xHCI was used)") == 1);
    CHECK(init_calls[1] == 2);
    CHECK(enable_calls[1] == 2);
    CHECK(hosts[1].parked);
    CHECK(count_log(PARK_MSG) == 2);

    /* the controller works after the re-plug: no park, the next stages run */
    port_plug(1, 0);
    advance(1500);
    enable_rc[1] = 0;
    media_ok[1] = 1;
    port_plug(1, 1);
    advance(4000);
    CHECK(!hosts[1].parked);
    CHECK(init_calls[1] == 3 && enable_calls[1] == 3 && address_calls[1] == 1 && hosts[1].ready);
    CHECK(count_log("usb-drd2: re-plug init: done rc=0 after 3 steps, controller up\n") == 2);
    CHECK(drd0_touches == 0 && drd0_power_paths == 0 && phy_calls[0] == 0);
    return 0;
}

static int drd2_address_device_timeout_parks(void)
{
    world();
    port_plug(1, 1);
    address_rc[1] = OPENBOOT_XHCI_ERR_IO;
    CHECK(openboot_usb2_start() == 0);
    usb2_ticks(8);
    CHECK(enable_calls[1] == 1 && address_calls[1] == 1);
    CHECK(hosts[1].parked);
    CHECK(count_log(PARK_MSG) == 1);
    return 0;
}

/* A device error is the device's fault, not the controller's: drd2 retries it like drd1 does. */
static int drd2_device_error_is_not_parked(void)
{
    world();
    port_plug(1, 1);
    enable_rc[1] = OPENBOOT_XHCI_ERR_DEVICE;
    CHECK(openboot_usb2_start() == 0);
    usb2_ticks(12);
    CHECK(enable_calls[1] >= 5);
    CHECK(!hosts[1].parked);
    CHECK(count_log("parked") == 0);
    return 0;
}

/* Both ports at once: drd2 parked does not stop drd1 from being ticked and retried. */
static int parked_drd2_leaves_drd1_alone(void)
{
    world();
    port_plug(0, 1);
    port_plug(1, 1);
    enable_rc[0] = OPENBOOT_XHCI_ERR_DEVICE;
    enable_rc[1] = OPENBOOT_XHCI_ERR_IO;
    openboot_usb_start();
    CHECK(openboot_usb2_start() == 0);
    usb2_ticks(6);
    run(0, 6500);
    usb2_ticks(6);
    CHECK(enable_calls[1] == 1 && hosts[1].parked);
    CHECK(enable_calls[0] >= 6 && !hosts[0].parked);
    CHECK(count_log("usb-drd1: step") == 0);
    return 0;
}

/* ---- the automatic bring-up: from the tick, 3 s after openboot_usb_start(), one step per tick ---- */

static unsigned step_lines(void) { return count_log("usb-drd2: step "); }
/* the crumbs inside the long steps (CRUMB in openboot_usb_raw.c) are the only mdelay of a paced run: CRUMB_DELAY_MS each */
static unsigned crumb_lines(void) { return count_log("usb-drd2: .. step "); }

/* Steps 1..25 in order, one line or one step per tick, a step's registers 100 ms after its line, the 3 s rule, no
 * pacing delay between the steps, and the port is a normal drd1-style port afterwards. */
static int auto_one_step_per_tick(void)
{
    world();
    port_plug(1, 1);
    auto_timing = 1;
    openboot_usb_start();
    unsigned lines = 0;
    u32 first_line = 0, done_at = 0;
    u64 delayed_before = 0, delayed_at_done = 0; /* drd1's own first init (its 2 s port wait) is not drd2's */
    unsigned crumbs_at_done = 0;
    for (u32 t = 0; t < 12000; t++) {
        unsigned before_lines = step_lines(), before_accesses = drd2_reads + drd2_writes;
        run(t, t + 1);
        unsigned new_lines = step_lines() - before_lines, new_accesses = drd2_reads + drd2_writes - before_accesses;
        CHECK(new_lines <= 1);                         /* one step line per tick ... */
        CHECK(!(new_lines && new_accesses));           /* ... and a tick that announces touches nothing */
        if (new_lines && !first_line)
            first_line = t;
        if (t == 2999)
            delayed_before = delayed_ms;
        if (!done_at && hosts[1].auto_state == AUTO_DONE) {
            done_at = t;
            delayed_at_done = delayed_ms;
            crumbs_at_done = crumb_lines();
        }
        lines += new_lines;
        if (t < 3000)
            CHECK(drd2_untouched() == 0 && count_log("usb-drd2") == 0);
    }
    CHECK(first_line == 3000);                         /* not before 3 s */
    CHECK(early_touch == 0);                           /* a step's registers come >= 100 ms after its line */
    CHECK(lines == EXPECTED_STEPS && hosts[1].step_no == EXPECTED_STEPS);
    CHECK(done_at > first_line + 24 * STEP_DELAY_MS);  /* 25 steps, each 100 ms after its line */
    for (unsigned n = 2; n <= 25; n++)
        if (work_seen[n] && work_seen[n - 1])
            CHECK(work_ms[n] >= work_ms[n - 1] + STEP_DELAY_MS); /* >= 100 ms between two steps' registers */
    const char *at = logbuf;
    for (unsigned i = 0; i < EXPECTED_STEPS; i++) {
        at = strstr(at, expected_steps[i]);
        if (!at) {
            fprintf(stderr, "missing or out of order: %s", expected_steps[i]);
            return 1;
        }
        at += strlen(expected_steps[i]);
    }
    CHECK(count_log("usb-drd2: auto bring-up: start, one step per tick, 100 ms between a line and its step\n") == 1);
    CHECK(count_log("usb-drd2: auto bring-up: done rc=0 after 25 steps, controller up\n") == 1);
    CHECK(count_log("usb2 start") == 0);
    CHECK(crumbs_at_done > 0);
    CHECK(delayed_at_done - delayed_before == (u64)crumbs_at_done * CRUMB_DELAY_MS); /* no mdelay paces the sequence (the fake hardware answers at once): the crumbs' 3 ms only */
    CHECK(hosts[1].controller_up && !hosts[1].skipped && !hosts[1].stepping && !hosts[1].nonblock);
    CHECK(init_calls[1] == 1 && phy_calls[2] == 0 && drd0_touches == 0 && drd0_power_paths == 0);
    CHECK(init_calls[0] == 1); /* drd1 ran its own init at boot, once, before and apart from drd2 */
    /* then the manager ticks it like drd1, without step lines */
    CHECK(enable_calls[1] >= 1 && address_calls[1] >= 1);
    CHECK(count_log("usb-drd2: step ") == EXPECTED_STEPS);
    return 0;
}

/* No device on the port: the 2 s wait of the last step is polled one tick at a time, not slept. */
static int auto_port_wait_does_not_block(void)
{
    world();
    openboot_usb_start();
    u32 line25 = 0, done_at = 0;
    u64 delayed_before = 0;
    for (u32 t = 0; t < 15000; t++) {
        run(t, t + 1);
        if (t == 2999)
            delayed_before = delayed_ms; /* drd1's own first init (its 2 s port wait) is behind us */
        if (!line25 && cur_step == 25)
            line25 = t;
        if (!done_at && hosts[1].auto_state == AUTO_DONE)
            done_at = t;
    }
    CHECK(line25 && done_at >= line25 + PORT_WAIT_MS);
    CHECK(done_at <= line25 + PORT_WAIT_MS + 3 * STEP_DELAY_MS + STEP_DELAY_MS);
    CHECK(delayed_ms - delayed_before - (u64)crumb_lines() * CRUMB_DELAY_MS < 10); /* the one look port_reset() takes after the wait, not 2000 ms of mdelay */
    CHECK(count_log("usb-drd2: init: port reset rc=-50\n") == 1);
    CHECK(count_log("usb-drd2: auto bring-up: done rc=0 after 25 steps, controller up\n") == 1);
    CHECK(hosts[1].controller_up && enable_calls[1] == 0);
    return 0;
}

/* A device that shows up while the last step waits ends the wait at once. */
static int auto_device_plugged_late(void)
{
    world();
    openboot_usb_start();
    u32 line25 = 0;
    for (u32 t = 0; t < 15000; t++) {
        run(t, t + 1);
        if (!line25 && cur_step == 25) {
            line25 = t;
            continue;
        }
        if (line25 && t == line25 + 600)
            port_plug(1, 1);
    }
    CHECK(count_log("usb-drd2: init: port reset rc=0\n") == 1);
    CHECK(count_log("usb-drd2: auto bring-up: done rc=0 after 25 steps, controller up\n") == 1);
    CHECK(enable_calls[1] >= 1);
    return 0;
}

/* "usb2 start" and "usb2 tick" refuse while the automatic bring-up is running and touch nothing. */
static int auto_refuses_monitor_commands(void)
{
    world();
    port_plug(1, 1);
    openboot_usb_start();
    u32 t = 0;
    for (; t < 12000 && !(hosts[1].auto_state == AUTO_RUN && cur_step == 6 && hosts[1].announced); t++)
        run(t, t + 1);
    CHECK(hosts[1].auto_state == AUTO_RUN && hosts[1].step_no == 6);
    unsigned writes = drd2_writes, reads = drd2_reads, lines = step_lines();
    CHECK(openboot_usb2_start() == USB2_BUSY);
    CHECK(openboot_usb2_tick() == USB2_BUSY);
    CHECK(count_log("usb-drd2: usb2 start refused: the automatic bring-up is running (step 6)\n") == 1);
    CHECK(count_log("usb-drd2: usb2 tick refused: the automatic bring-up is running (step 6)\n") == 1);
    CHECK(drd2_writes == writes && drd2_reads == reads && step_lines() == lines && hosts[1].step_no == 6);
    CHECK(count_log("usb2 start: bring-up") == 0);
    for (; t < 15000; t++)
        run(t, t + 1);
    CHECK(hosts[1].auto_state == AUTO_DONE && hosts[1].controller_up && hosts[1].step_no == EXPECTED_STEPS);
    /* done: the commands work again for debugging, "usb2 start" redoes everything */
    CHECK(openboot_usb2_tick() >= 0);
    CHECK(openboot_usb2_start() == 0);
    CHECK(count_log("usb-drd2: usb2 start: done rc=0 after 25 steps, controller up\n") == 1);
    CHECK(init_calls[1] == 2);
    return 0;
}

/* A failed check skips the port in the automatic run too: nothing of the DART or xHCI, no manager tick, no retry. */
static int auto_skip_leaves_port_untouched(void)
{
    world();
    port_plug(1, 1);
    regs[reg_find(openboot_usb_ports[1].phy_base + PHY_USBCTL)].value = 0; /* PHY session not up */
    openboot_usb_start();
    run(0, 12000);
    CHECK(hosts[1].skipped && !hosts[1].controller_up && hosts[1].auto_state == AUTO_DONE);
    CHECK(phy_calls[2] == 1);
    CHECK(count_log("usb-drd2: SKIPPED rc=-33, DART and xHCI controller left untouched "
                    "(PHY/power set up by usb_init and the start-up checks only)\n") == 1);
    CHECK(count_log("usb-drd2: auto bring-up: done rc=-33 after 11 steps, controller not started\n") == 1);
    CHECK(count_log("DART tunable") == 0 && init_calls[1] == 0 && enable_calls[1] == 0);
    CHECK(!hosts[1].stepping && !hosts[1].nonblock);
    /* the monitor can retry once the automatic run is over */
    phy_makes_run = 1;
    CHECK(openboot_usb2_start() == 0 && hosts[1].controller_up);
    return 0;
}

/* After the bring-up drd2 follows the parking rule of a guarded port, the re-plug init is the paced run (with step
 * lines), and drd1 next to it keeps its own one-second retry and silent init. */
static int auto_manager_parks_like_manual(void)
{
    world();
    port_plug(0, 1);
    port_plug(1, 1);
    enable_rc[0] = OPENBOOT_XHCI_ERR_DEVICE;
    enable_rc[1] = OPENBOOT_XHCI_ERR_IO;
    openboot_usb_start();
    run(0, 12000);
    CHECK(hosts[1].auto_state == AUTO_DONE && hosts[1].controller_up);
    CHECK(init_calls[1] == 1 && enable_calls[1] == 1 && hosts[1].parked);
    CHECK(count_log(PARK_MSG) == 1);
    CHECK(enable_calls[0] >= 6 && !hosts[0].parked);
    port_plug(1, 0);
    run(12000, 12010);
    CHECK(!hosts[1].parked);
    port_plug(1, 1);
    run(12010, 16000);
    CHECK(init_calls[1] == 2 && enable_calls[1] == 2 && hosts[1].parked);
    CHECK(count_log(PARK_MSG) == 2);
    /* the re-init after the park is the paced run, not drd1's silent one: 3 more step lines */
    CHECK(count_log("usb-drd2: re-plug init: start") == 1);
    CHECK(count_log("usb-drd2: step ") == EXPECTED_STEPS + 3);
    CHECK(count_log("usb-drd1: step") == 0);
    return 0;
}

static int esp_is(int b)
{
    for (int i = 0; i < 16; i++)
        if (win_esp[i] != b)
            return 0;
    return 1;
}

/* UIB_USB: the first port with boot media shows (drd1 before drd2), it goes dark when neither has any. */
static int win_entry_follows_the_ports(void)
{
    world();
    media_ok[1] = 1;
    port_plug(1, 1);
    openboot_usb_start();
    run(0, 12000);                                  /* only drd2 has media: its volume is shown */
    CHECK(hosts[1].ready && !hosts[0].ready);
    CHECK(win_enabled == 1 && !strcmp(win_name, "USB: VOL2") && !strcmp(win_sub, "PAYLOAD2"));
    CHECK(esp_is(0xA2));                            /* the entry carries the shown medium's partition GUID, or D could never name it */
    CHECK(count_log("usb-drd2: boot media: block_size=512") == 1 && count_log("usb-drd2: boot media ready\n") == 1);

    media_ok[0] = 1;                                /* drd1 gets media too: drd1 before drd2 */
    port_plug(0, 1);
    run(12000, 20000);
    CHECK(hosts[0].ready && hosts[1].ready);
    CHECK(win_enabled == 1 && !strcmp(win_name, "USB: VOL1") && !strcmp(win_sub, "PAYLOAD1"));
    CHECK(esp_is(0xA1));

    port_plug(0, 0);                                /* drd1 detached: drd2's media stays in the entry */
    run(20000, 20010);
    CHECK(!hosts[0].ready && hosts[1].ready);
    CHECK(win_enabled == 1 && !strcmp(win_name, "USB: VOL2") && !strcmp(win_sub, "PAYLOAD2"));

    port_plug(1, 0);                                /* neither: the entry goes dark */
    run(20010, 20020);
    CHECK(!hosts[0].ready && !hosts[1].ready);
    CHECK(win_enabled == 0 && !strcmp(win_sub, "USB mass storage detached"));
    CHECK(esp_is(0));                               /* a gone medium leaves no GUID behind */
    CHECK(count_log("usb-drd2: boot media detached\n") == 1);

    port_plug(1, 1);                                /* the stick comes back on drd2 */
    run(20020, 26000);
    CHECK(hosts[1].ready && win_enabled == 1 && !strcmp(win_name, "USB: VOL2"));
    CHECK(esp_is(0xA2));
    return 0;
}

/* ---- the init after a plug on a brought-up drd2: paced, and the completed init is kept while the port is empty ---- */

/* Everything drd2 did that is a step's work, as one number: a register access, an xHCI init, the port reset. */
static unsigned drd2_work(void)
{
    return drd2_reads + drd2_writes + init_calls[1] + count_log("usb-drd2: port status ");
}

/* Ticks from..to-1 one by one and checks the pacing of the steps that run in them: at most one step line per tick, no
 * work in a tick that prints a line, the work of two steps at least STEP_DELAY_MS apart, no mdelay. Returns the tick
 * of the last work, 0 when the run broke a rule. */
static u32 paced_ticks(u32 from, u32 to, unsigned *steps_run)
{
    u32 last_work = 0;
    u64 delayed = delayed_ms;
    unsigned crumbs = crumb_lines();
    *steps_run = 0;
    for (u32 t = from; t < to; t++) {
        unsigned lines = step_lines(), work = drd2_work(), done = count_log("re-plug init: done");
        run(t, t + 1);
        unsigned new_lines = step_lines() - lines, new_work = drd2_work() - work;
        int finished = count_log("re-plug init: done") > done;
        if (new_lines > 1 || (new_lines && new_work))
            return 0;
        if (new_work) {
            if (last_work && t - last_work < STEP_DELAY_MS)
                return 0;
            last_work = t;
            (*steps_run)++;
        }
        if (finished && delayed_ms - delayed != (u64)(crumb_lines() - crumbs) * CRUMB_DELAY_MS)
            return 0; /* nothing but the steps themselves ran, and these have no mdelay on the fake hardware */
    }
    return last_work;
}

/* A stick that was used, unplugged and plugged again: while the port is empty drd2 keeps its controller and touches
 * no register but the PORTSC read of connected(); the plug runs host tunables, xHCI init and port reset as three paced steps (the xHCI was used, so it needs
 * a fresh init), never the back-to-back init, and the media is back. */
static int replug_is_paced_and_keeps_the_controller(void)
{
    world();
    media_ok[1] = 1;
    port_plug(1, 1);
    openboot_usb_start();
    run(0, 8000);
    CHECK(hosts[1].ready && init_calls[1] == 1 && hosts[1].step_no == EXPECTED_STEPS && hosts[1].xhci_used);
    CHECK(count_log("usb-drd2: re-plug init") == 0);

    port_plug(1, 0);
    unsigned reads = drd2_reads, writes = drd2_writes, lines = step_lines(), portsc_reads = drd2_portsc_reads;
    run(8000, 11000);
    CHECK(!hosts[1].ready && hosts[1].controller_up && hosts[1].auto_state == AUTO_DONE);
    CHECK(init_calls[1] == 1 && drd2_reads == reads && drd2_writes == writes && step_lines() == lines);
    CHECK(drd2_portsc_reads > portsc_reads); /* the empty port is still looked at: PORTSC, every tick, read only */

    port_plug(1, 1);
    unsigned dart_lines = count_log("DART") + count_log("dart "), writes_before_plug = drd2_writes;
    unsigned steps_run;
    CHECK(paced_ticks(11000, 15000, &steps_run) != 0);
    CHECK(steps_run == 3 && hosts[1].auto_state == AUTO_DONE && hosts[1].replug); /* host tunables, xHCI init, port reset */
    CHECK(drd2_writes > writes_before_plug); /* the host tunables */
    const char *at = logbuf;
    static const char *const replug_lines[] = {
        ("usb-drd2: re-plug init: start, DWC3 host tunables, xHCI init, port reset (the xHCI was used), one step per "
         "tick, 100 ms between a line and its step\n"),
        "usb-drd2: step 1 DWC3 host tunables ...\n",
        "usb-drd2: step 2 xHCI init (DWC3 reset, halt, reset, rings, run) ...\n",
        "usb-drd2: init: xhci start rc=0\n",
        "usb-drd2: step 3 port reset (waits up to 2 s for a device) ...\n",
        "usb-drd2: init: port reset rc=0\n",
        "usb-drd2: re-plug init: done rc=0 after 3 steps, controller up\n",
    };
    for (unsigned i = 0; i < sizeof(replug_lines) / sizeof(replug_lines[0]); i++) {
        at = strstr(at, replug_lines[i]);
        if (!at) {
            fprintf(stderr, "re-plug log: missing or out of order: %s", replug_lines[i]);
            return 1;
        }
        at += strlen(replug_lines[i]);
    }
    CHECK(step_lines() == lines + 3);
    CHECK(count_log("DART") + count_log("dart ") == dart_lines); /* the DART is not programmed again */
    CHECK(init_calls[1] == 2 && hosts[1].controller_up);
    CHECK(hosts[1].ready && enable_calls[1] == 2);
    CHECK(count_log("usb-drd2: boot media ready\n") == 2 && count_log("usb-drd2: boot media detached\n") == 1);
    CHECK(count_log("usb-drd1: step") == 0);
    return 0;
}

/* A re-plug init whose xHCI init fails (a controller that does not come back from the reset) must not leave drd2 dead:
 * the controller stays "up" and parked, an unplug lifts the park, and the next plug runs the init again. */
static int replug_xhci_init_failure_parks_and_the_next_plug_retries(void)
{
    world();
    media_ok[1] = 1;
    port_plug(1, 1);
    openboot_usb_start();
    run(0, 8000);
    CHECK(hosts[1].ready && init_calls[1] == 1 && hosts[1].xhci_used);

    port_plug(1, 0);
    run(8000, 11000);
    init_rc[1] = OPENBOOT_XHCI_ERR_IO;
    port_plug(1, 1);
    run(11000, 15000);
    CHECK(init_calls[1] == 2);
    CHECK(count_log("usb-drd2: re-plug init: done rc=-1 after 2 steps, controller parked\n") == 1);
    CHECK(count_log("usb-drd2: xHCI init failed in the re-plug init (rc=-1), port parked until re-plug\n") == 1);
    CHECK(hosts[1].auto_state == AUTO_DONE && hosts[1].controller_up && hosts[1].parked && !hosts[1].ready);
    CHECK(hosts[1].xhci_used); /* the next plug redoes host tunables and the xHCI init */

    unsigned lines = step_lines();
    run(15000, 20000); /* the device stays plugged: the parked port is left alone */
    CHECK(init_calls[1] == 2 && step_lines() == lines && hosts[1].parked);

    port_plug(1, 0);
    run(20000, 21500);
    CHECK(!hosts[1].parked && hosts[1].controller_up);
    init_rc[1] = 0;
    port_plug(1, 1);
    run(21500, 26000);
    CHECK(init_calls[1] == 3 && !hosts[1].parked && hosts[1].controller_up);
    CHECK(count_log("usb-drd2: re-plug init: done rc=0 after 3 steps, controller up\n") == 1);
    CHECK(hosts[1].ready && enable_calls[1] == 2);

    /* and a failure again parks again, the unplug after it still lifts the park */
    port_plug(1, 0);
    run(26000, 29000);
    init_rc[1] = OPENBOOT_XHCI_ERR_IO;
    port_plug(1, 1);
    run(29000, 33000);
    CHECK(init_calls[1] == 4 && hosts[1].parked && hosts[1].controller_up);
    port_plug(1, 0);
    run(33000, 34500);
    init_rc[1] = 0;
    port_plug(1, 1);
    run(34500, 39000);
    CHECK(init_calls[1] == 5 && hosts[1].ready && !hosts[1].parked);
    return 0;
}

/* The first plug into an empty drd2: nothing was enumerated, the xHCI is fresh, so the plug is only the port reset
 * (one paced step), the controller is not initialised again. */
static int first_plug_into_an_empty_drd2_is_only_a_port_reset(void)
{
    world();
    media_ok[1] = 1;
    openboot_usb_start();
    run(0, 9000);
    CHECK(hosts[1].auto_state == AUTO_DONE && hosts[1].controller_up && !hosts[1].xhci_used);
    CHECK(count_log("usb-drd2: init: port reset rc=-50\n") == 1 && init_calls[1] == 1 && enable_calls[1] == 0);
    unsigned lines = step_lines(), writes = drd2_writes, reads = drd2_reads;
    run(9000, 12000);
    CHECK(step_lines() == lines && drd2_writes == writes && drd2_reads == reads);

    port_plug(1, 1);
    unsigned steps_run;
    u32 last = paced_ticks(12000, 16000, &steps_run);
    CHECK(last != 0 && steps_run == 1);
    CHECK(count_log("usb-drd2: re-plug init: start, port reset (the xHCI is fresh), one step per tick, 100 ms between "
                    "a line and its step\n") == 1);
    CHECK(step_lines() == lines + 1);
    CHECK(count_log("usb-drd2: step 1 port reset (waits up to 2 s for a device) ...\n") == 1);
    CHECK(count_log("usb-drd2: step 1 ") == 2); /* the bring-up's step 1 and this run's step 1 */
    CHECK(count_log("usb-drd2: init: port reset rc=0\n") == 1);
    CHECK(count_log("usb-drd2: re-plug init: done rc=0 after 1 steps, controller up\n") == 1);
    CHECK(init_calls[1] == 1 && drd2_writes == writes); /* no xHCI init, not a single register written */
    CHECK(enable_calls[1] == 1 && hosts[1].ready);
    return 0;
}

/* The port reset step of the re-plug init runs STEP_DELAY_MS after its line, as in the bring-up. */
static int replug_step_runs_100_ms_after_its_line(void)
{
    world();
    openboot_usb_start();
    run(0, 9000);
    CHECK(hosts[1].auto_state == AUTO_DONE);
    port_plug(1, 1);
    u32 line_at = 0, run_at = 0;
    for (u32 t = 9000; t < 14000; t++) {
        unsigned lines = step_lines(), resets = count_log("usb-drd2: init: port reset rc=0\n");
        run(t, t + 1);
        if (step_lines() > lines)
            line_at = t;
        if (count_log("usb-drd2: init: port reset rc=0\n") > resets)
            run_at = t;
    }
    CHECK(line_at && run_at >= line_at + STEP_DELAY_MS);
    return 0;
}

/* "usb2 tick" that finds a plug starts the paced init and the monitor commands are refused until it is done. */
static int usb2_tick_plug_starts_the_paced_init(void)
{
    world();
    media_ok[1] = 1;
    port_plug(1, 1);
    CHECK(openboot_usb2_start() == 0);
    usb2_ticks(3);
    CHECK(hosts[1].manager.state == OPENBOOT_USB_READY && hosts[1].ready);
    port_plug(1, 0);
    CHECK(openboot_usb2_tick() == OPENBOOT_USB_ABSENT && !hosts[1].ready);
    port_plug(1, 1);
    unsigned work = drd2_work();
    CHECK(openboot_usb2_tick() == OPENBOOT_USB_ABSENT); /* the manager asked for init: the paced run starts */
    CHECK(hosts[1].auto_state == AUTO_RUN && hosts[1].replug && hosts[1].stepping && hosts[1].nonblock);
    CHECK(drd2_work() == work); /* the tick itself ran no step */
    CHECK(openboot_usb2_tick() == USB2_BUSY && openboot_usb2_start() == USB2_BUSY);
    CHECK(count_log("usb-drd2: usb2 tick refused: the re-plug init is running (step 0)\n") == 1);
    CHECK(count_log("usb-drd2: usb2 start refused: the re-plug init is running (step 0)\n") == 1);
    advance(2500);
    CHECK(hosts[1].auto_state == AUTO_DONE && !hosts[1].stepping && !hosts[1].nonblock);
    CHECK(count_log("usb-drd2: re-plug init: done rc=0 after 3 steps, controller up\n") == 1);
    CHECK(hosts[1].ready && init_calls[1] == 2);
    return 0;
}

/* The real step 22 of the hardware: the power block's +0x08 bit 0 never sets (drd1 and drd2 both). drd2 says so with
 * the polled value, goes on, and spends the 200 ms of the poll; drd1 prints nothing new. */
static u64 bring_up_delay_with_power_block(u32 value, const char *expected_line)
{
    world();
    port_plug(0, 1);
    port_plug(1, 1);
    for (unsigned i = 0; i < OPENBOOT_USB_PORT_COUNT; i++)
        regs[reg_find(openboot_usb_ports[i].power_base + 0x08)].value = value;
    openboot_usb_start();
    run(0, 3000);
    u64 before = delayed_ms;
    run(3000, 12000);
    if (hosts[1].auto_state != AUTO_DONE || !hosts[1].controller_up || init_calls[1] != 1 || enable_calls[1] < 1) {
        fprintf(stderr, "power block 0x%x: bring-up did not complete\n", value);
        return ~0ULL;
    }
    char line[160];
    snprintf(line, sizeof(line), "usb-drd2: init: power_d0 rc=%d (DRD at %#lx)\n", value & 1 ? 0 : -1,
             (unsigned long)openboot_usb_ports[1].drd_base);
    if (count_log(line) != 1 || count_log("usb-drd2: auto bring-up: done rc=0 after 25 steps, controller up\n") != 1 ||
        count_log("usb-drd1: power_d0:") != 0 || count_log("bit 0 never set") != (expected_line ? 1u : 0u))
        return ~0ULL;
    if (expected_line) {
        const char *never = strstr(logbuf, expected_line);
        const char *step22 = strstr(logbuf, "usb-drd2: step 22 power_d0");
        const char *step23 = strstr(logbuf, "usb-drd2: step 23 DWC3 host tunables");
        if (!never || !step22 || !step23 || never < step22 || never > step23)
            return ~0ULL;
    }
    if (count_log("usb-drd1: init: power_d0 rc=") != 1)
        return ~0ULL;
    return delayed_ms - before;
}

static int power_d0_never_set_is_logged_and_survived(void)
{
    u64 up = bring_up_delay_with_power_block(1, 0);
    CHECK(up != ~0ULL);
    u64 down = bring_up_delay_with_power_block(
        0, "usb-drd2: power_d0: power block +0x08 = 0x00000000 after 200 ms, bit 0 never set\n");
    CHECK(down != ~0ULL);
    CHECK(down >= up + 200 && down <= up + 205); /* the wait_mask poll of power_d0, nothing else */
    u64 stale = bring_up_delay_with_power_block(
        0x1e, "usb-drd2: power_d0: power block +0x08 = 0x0000001e after 200 ms, bit 0 never set\n");
    CHECK(stale != ~0ULL && stale == down);
    return 0;
}

/* ---- the hand-over to UEFI ---- */

#define DART_TCR 0x1004
#define DART_TTBR 0x1404

static u32 reg_value(u64 addr) { return regs[reg_find(addr)].value; }

/* drd1 through its init, the xHCI running: Run/Stop set, HCHalted not yet. */
static int drd1_running(void)
{
    world();
    port_plug(0, 1);
    openboot_usb_start();
    run(0, 1500);
    CHECK(hosts[0].controller_up);
    CHECK(reg_value(openboot_usb_ports[0].dart_base + DART_TCR) == 1);
    fake_op[0][0] = 1;
    return 0;
}

/* drd1 is quiet and instant: no step lines, no pause. Its tick is over for good. */
static int handover_halts_drd1_clears_its_dart_and_ends_its_tick(void)
{
    const u64 dart = openboot_usb_ports[0].dart_base;
    if (drd1_running())
        return 1;
    u64 delayed = delayed_ms;
    fake_op[0][1] = 1; /* HCHalted, as the hardware reports it once Run/Stop is clear */
    CHECK(usb_raw_prepare_for_uefi(1) == 0);
    CHECK(!(fake_op[0][0] & 1));
    CHECK(reg_value(dart + DART_TCR) == 0 && reg_value(dart + DART_TTBR) == 0 && reg_value(dart + 0x80) == 0x101);
    CHECK(delayed_ms == delayed && count_log("usb-drd1: step") == 0);
    CHECK(hosts[0].handed_to_uefi);
    port_plug(0, 0);
    run(1500, 1700);
    CHECK(count_log("usb-drd1: port empty") == 0);
    return 0;
}

static int handover_halt_timeout_leaves_the_dart_alone(void)
{
    if (drd1_running())
        return 1;
    u64 delayed = delayed_ms;
    CHECK(usb_raw_prepare_for_uefi(1) == OPENBOOT_USB_HANDOVER_HALT);
    CHECK(delayed_ms - delayed >= 100 && delayed_ms - delayed <= 105);
    CHECK(reg_value(openboot_usb_ports[0].dart_base + DART_TCR) == 1);
    return 0;
}

/* drd2 gets the pacing of its bring-up: four announced steps, 100 ms apart, the line before the register. */
static int handover_paces_drd2(void)
{
    const u64 dart = openboot_usb_ports[1].dart_base;
    world();
    port_plug(1, 1);
    CHECK(openboot_usb2_start() == 0);
    fake_op[1][0] = 1;
    fake_op[1][1] = 1;
    u64 delayed = delayed_ms;
    unsigned lines = count_log("usb-drd2: step ");
    watch_addr = dart + DART_TCR;
    watch_hit = 0;
    CHECK(usb_raw_prepare_for_uefi(2) == 0);
    CHECK(!(fake_op[1][0] & 1));
    CHECK(reg_value(dart + DART_TCR) == 0 && reg_value(dart + DART_TTBR) == 0 && reg_value(dart + 0x80) == 0x101);
    CHECK(count_log("usb-drd2: step ") == lines + 4);
    CHECK(delayed_ms - delayed >= 4 * STEP_DELAY_MS);
    const char *step = strstr(logbuf, "DART stream 1 TCR");
    CHECK(watch_hit && step && (unsigned)(step - logbuf) < watch_len);
    CHECK(hosts[1].handed_to_uefi && drd1_writes == 0);
    return 0;
}

/* A port whose stack never ran gets the host role and nothing else. */
static int handover_sets_host_role_on_a_port_that_never_ran(void)
{
    const struct openboot_usb_port *p = &openboot_usb_ports[0];
    world();
    CHECK(usb_raw_prepare_for_uefi(1) == 0);
    CHECK(((reg_value(p->drd_base + DWC3_GCTL) >> 12) & 3) == DWC3_GCTL_PRTCAP_HOST);
    CHECK(reg_value(p->pipe_base + 0x1c) & 1); /* power_d0 */
    CHECK(reg_value(p->pipe_base + 0x44) & 4); /* host tunables */
    CHECK(init_calls[0] == 0);
    for (unsigned i = 0; i < reg_count; i++)
        CHECK(regs[i].addr < p->dart_base || regs[i].addr >= p->dart_base + 0x4000);
    return 0;
}

/* The debug port is no host port, and a guarded port that is not up is not touched: UEFI does not get either. */
static int handover_refuses_the_debug_port_and_a_port_that_is_not_up(void)
{
    world();
    openboot_usb_start();
    CHECK(usb_raw_prepare_for_uefi(0) == OPENBOOT_USB_HANDOVER_NO_PORT);
    CHECK(drd0_touches == 0);
    CHECK(usb_raw_prepare_for_uefi(2) == OPENBOOT_USB_HANDOVER_NOT_UP);
    CHECK(drd2_reads == 0 && drd2_writes == 0);
    CHECK(!hosts[1].handed_to_uefi && hosts[1].auto_state == AUTO_WAIT);
    return 0;
}

/* The sideload gate's question (sideload_gate.h): unsettled from the first tick of the automatic bring-up until the port has been looked at, "no device" after. */
static int settled_follows_the_automatic_bring_up(void)
{
    const char *state = 0;
    unsigned running_ticks = 0;

    world();
    CHECK(openboot_usb_settled(&state) && strcmp(state, "not started") == 0); /* nothing attached before openboot_usb_start */
    CHECK(!openboot_usb_bringup_running());
    openboot_usb_start();
    CHECK(!openboot_usb_settled(&state)); /* drd1 has not been looked at, drd2 waits for its 3 s */
    for (u32 t = 0; t < 15000; t++) {
        run(t, t + 1);
        if (hosts[1].auto_state == AUTO_RUN) {
            running_ticks++;
            CHECK(!openboot_usb_settled(&state));
            CHECK(openboot_usb_bringup_running());
            CHECK(strcmp(state, "bring-up running") == 0);
        }
    }
    CHECK(running_ticks > 20); /* 25 steps, a line and a step each */
    CHECK(hosts[1].auto_state == AUTO_DONE && hosts[1].controller_up);
    CHECK(openboot_usb_settled(&state) && strcmp(state, "no device") == 0);
    CHECK(!openboot_usb_bringup_running());
    return 0;
}

/* A bring-up that fails or skips the port is an end state too: nothing more will run there. */
static int settled_names_a_skipped_port(void)
{
    const char *state = 0;

    world();
    regs[reg_find(openboot_usb_ports[1].phy_base + PHY_USBCTL)].value = 0; /* PHY session not up: the guarded checks skip the port */
    openboot_usb_start();
    run(0, 12000);
    CHECK(hosts[1].skipped && hosts[1].auto_state == AUTO_DONE);
    CHECK(openboot_usb_settled(&state) && strcmp(state, "skipped") == 0);
    return 0;
}

/* A stick on the port: not settled while the manager enumerates and discovers it, settled with the boot media ready. */
static int settled_waits_for_a_plugged_stick(void)
{
    const char *state = 0;
    unsigned unsettled_after_bring_up = 0;

    world();
    port_plug(1, 1);
    media_ok[1] = 1;
    openboot_usb_start();
    for (u32 t = 0; t < 15000; t++) {
        run(t, t + 1);
        if (hosts[1].auto_state == AUTO_DONE && !openboot_usb_settled(&state))
            unsettled_after_bring_up++;
    }
    CHECK(unsettled_after_bring_up > 0 && unsettled_after_bring_up < 2000); /* the bring-up is through, the manager's look at the stick is not, for a while only */
    CHECK(hosts[1].ready);
    CHECK(openboot_usb_settled(&state) && strcmp(state, "boot media ready") == 0);
    return 0;
}

/* A normal boot (the switch is off): the milestones are there, the step, ADT and per-step result lines are not; a failure names the step it stopped at. */
static int quiet_boot_prints_milestones_and_failures_only(void)
{
    log_verbose_mask = 0;
    world();
    port_plug(1, 1);
    openboot_usb_start();
    run(0, 12000);
    CHECK(hosts[1].controller_up && !hosts[1].skipped);
    CHECK(count_log("usb-drd2: auto bring-up: start, one step per tick, 100 ms between a line and its step\n") == 1);
    CHECK(count_log("usb-drd2: auto bring-up: done rc=0 after 25 steps, controller up\n") == 1);
    CHECK(count_log("usb-drd2: step ") == EXPECTED_STEPS); /* the automatic bring-up always prints its step lines (h->crumbs), and the crumbs inside */
    CHECK(crumb_lines() > 0 && count_log("usb-drd2: power guard, raw PS: ATC2_USB_AON=0x000000f0") == 1);
    CHECK(count_log("usb-drd2: ADT ") == 0 && count_log("dart tunable") == 0 && count_log("usb-drd2: power:") == 0);
    CHECK(count_log("usb-drd2: init: dart programmed") == 0 && count_log("usb-drd2: checks passed") == 0 && count_log("usb-drd2: host port") == 0);
    CHECK(count_log("stopped at step") == 0);
    /* the PHY session is not up: the skip and the step it stopped at are printed, the other steps are not */
    world();
    port_plug(1, 1);
    regs[reg_find(openboot_usb_ports[1].phy_base + PHY_USBCTL)].value = 0;
    openboot_usb_start();
    run(0, 12000);
    CHECK(hosts[1].skipped && !hosts[1].controller_up);
    CHECK(count_log("usb-drd2: SKIPPED rc=-33") == 1);
    CHECK(count_log("usb-drd2: auto bring-up: done rc=-33 after 11 steps, controller not started\n") == 1);
    CHECK(count_log("usb-drd2: stopped at step 11: usb_phy_bringup(2), the USB2 session is not running\n") == 1);
    CHECK(count_log("usb-drd2: step ") == 11); /* the run's own steps, 1..11 */
    CHECK(count_log("usb-drd2: phy: atc-phy2 USBCTL=") == 1); /* the session that is not running is an anomaly: its read-back is kept */
    /* a monitor command is a request for the steps */
    phy_makes_run = 1;
    unsigned before_start = count_log("usb-drd2: step ");
    CHECK(openboot_usb2_start() == 0 && hosts[1].controller_up);
    CHECK(hosts[1].step_no > 0 && count_log("usb-drd2: step ") - before_start == hosts[1].step_no);
    log_verbose_mask = LV_USB;
    return 0;
}

/* A PS register of the K49 chain that stops reading ACTIVE before a step that touches the controller ends the bring-up there: no DWC3 register, no xHCI
 * init, "done rc=-32" and the step named. Runs c-h2-g1u-nowin / d-bu-s2-4 hung on the bus in exactly such steps. */
static int power_guard_ends_the_bring_up_before_the_controller(void)
{
    const struct openboot_usb_port *p = &openboot_usb_ports[1];

    world();
    port_plug(1, 1);
    openboot_usb_start();
    u32 t = 0;
    for (; t < 12000 && cur_step < 21; t++)
        run(t, t + 1);
    CHECK(cur_step == 21 && !hosts[1].controller_up);
    regs[reg_find(p->chain[3].ps)].value = 0; /* ATC2_USB lost its power after the DART steps */
    run(t, 12000);
    CHECK(hosts[1].power_lost && hosts[1].auto_state == AUTO_DONE && !hosts[1].controller_up);
    CHECK(init_calls[1] == 0);
    CHECK(regs[reg_find(p->drd_base + 0xc110)].value == 0); /* the GCTL step of the announced line never wrote */
    CHECK(regs[reg_find(p->pipe_base + 0x1c)].value == 0);
    CHECK(count_log("usb-drd2: power guard: ATC2_USB id=0x10b ps=0x288300180 reg=0x00000000 actual=0x0 is not ACTIVE before step 21 (DWC3 GCTL host mode") == 1);
    CHECK(count_log("usb-drd2: auto bring-up: done rc=-32 after 21 steps, controller not started\n") == 1);
    CHECK(count_log("usb-drd2: stopped at step 21: DWC3 GCTL host mode") == 1);
    CHECK(!hosts[1].crumbs);
    const char *state;
    CHECK(openboot_usb_settled(&state) && strcmp(state, "failed") == 0); /* the main loop's idle is not held back */
    return 0;
}

/* The chain is checked while the port idles too: a controller whose block lost its power is never read again (connected() reads no PORTSC). */
static int power_guard_stops_the_idle_port(void)
{
    const struct openboot_usb_port *p = &openboot_usb_ports[1];

    world();
    port_plug(1, 1);
    openboot_usb_start();
    run(0, 8000);
    CHECK(hosts[1].controller_up && !hosts[1].power_lost);
    regs[reg_find(p->chain[1].ps)].value = 0x30; /* ATC2_COMMON clock-gated */
    unsigned portsc = drd2_portsc_reads;
    run(8000, 8010);
    CHECK(hosts[1].power_lost && hosts[1].parked);
    CHECK(count_log("usb-drd2: power guard: ATC2_COMMON") == 1 && count_log("while the port idles") == 1);
    run(8010, 12000);
    CHECK(drd2_portsc_reads - portsc <= 1); /* at most the read of the tick that noticed */
    CHECK(count_log("usb-drd2: power guard: ATC2_COMMON") == 1);
    return 0;
}

/* A run that is still going after USB2_BRINGUP_LIMIT_MS ends with USB2_TIMEOUT at the step it stands in. */
static int bring_up_limit_ends_a_stuck_run(void)
{
    CHECK(!bringup_expired(1000, 1000 + USB2_BRINGUP_LIMIT_MS - 1, USB2_BRINGUP_LIMIT_MS));
    CHECK(bringup_expired(1000, 1000 + USB2_BRINGUP_LIMIT_MS, USB2_BRINGUP_LIMIT_MS));
    CHECK(!bringup_expired(0xfffffff0u, 0x10u, USB2_BRINGUP_LIMIT_MS) && bringup_expired(0xfffffff0u, 0x10u + USB2_BRINGUP_LIMIT_MS, USB2_BRINGUP_LIMIT_MS)); /* wraps */

    world();
    openboot_usb_start();
    run(0, 3500);
    CHECK(hosts[1].auto_state == AUTO_RUN);
    hosts[1].bringup_start_ms -= USB2_BRINGUP_LIMIT_MS; /* the run has been going for the limit */
    run(3500, 3700);
    CHECK(hosts[1].auto_state == AUTO_DONE && hosts[1].seq_rc == USB2_TIMEOUT);
    CHECK(count_log("usb-drd2: bring-up still at step ") == 1);
    CHECK(count_log("usb-drd2: auto bring-up: done rc=-34 after ") == 1 && count_log("usb-drd2: stopped at step ") == 1);
    const char *state;
    CHECK(openboot_usb_settled(&state) && strcmp(state, "failed") == 0);
    return 0;
}

int main(void)
{
    static const char *const names[] = {"boot_leaves_drd2_alone_for_three_seconds", "drd1_retries_unchanged",
                                        "usb2_start_steps_in_order", "step_line_comes_before_the_register",
                                        "usb2_start_skip_message_is_accurate",
                                        "usb2_tick_needs_a_started_controller", "usb2_start_without_a_device",
                                        "drd2_enable_slot_timeout_parks", "drd2_address_device_timeout_parks",
                                        "drd2_device_error_is_not_parked", "parked_drd2_leaves_drd1_alone",
                                        "auto_one_step_per_tick", "auto_port_wait_does_not_block",
                                        "auto_refuses_monitor_commands", "auto_skip_leaves_port_untouched",
                                        "auto_manager_parks_like_manual", "win_entry_follows_the_ports",
                                        "auto_device_plugged_late", "replug_is_paced_and_keeps_the_controller",
                                        "replug_xhci_init_failure_parks_and_the_next_plug_retries",
                                        "first_plug_into_an_empty_drd2_is_only_a_port_reset",
                                        "replug_step_runs_100_ms_after_its_line",
                                        "usb2_tick_plug_starts_the_paced_init",
                                        "power_d0_never_set_is_logged_and_survived",
                                        "handover_halts_drd1_clears_its_dart_and_ends_its_tick",
                                        "handover_halt_timeout_leaves_the_dart_alone", "handover_paces_drd2",
                                        "handover_sets_host_role_on_a_port_that_never_ran",
                                        "handover_refuses_the_debug_port_and_a_port_that_is_not_up",
                                        "settled_follows_the_automatic_bring_up", "settled_names_a_skipped_port",
                                        "settled_waits_for_a_plugged_stick",
                                        "quiet_boot_prints_milestones_and_failures_only",
                                        "power_guard_ends_the_bring_up_before_the_controller",
                                        "power_guard_stops_the_idle_port", "bring_up_limit_ends_a_stuck_run"};
    int (*scenarios[])(void) = {boot_leaves_drd2_alone_for_three_seconds, drd1_retries_unchanged,
                                usb2_start_steps_in_order, step_line_comes_before_the_register,
                                usb2_start_skip_message_is_accurate,
                                usb2_tick_needs_a_started_controller, usb2_start_without_a_device,
                                drd2_enable_slot_timeout_parks, drd2_address_device_timeout_parks,
                                drd2_device_error_is_not_parked, parked_drd2_leaves_drd1_alone,
                                auto_one_step_per_tick, auto_port_wait_does_not_block,
                                auto_refuses_monitor_commands, auto_skip_leaves_port_untouched,
                                auto_manager_parks_like_manual, win_entry_follows_the_ports,
                                auto_device_plugged_late, replug_is_paced_and_keeps_the_controller,
                                replug_xhci_init_failure_parks_and_the_next_plug_retries,
                                first_plug_into_an_empty_drd2_is_only_a_port_reset,
                                replug_step_runs_100_ms_after_its_line,
                                usb2_tick_plug_starts_the_paced_init,
                                power_d0_never_set_is_logged_and_survived,
                                handover_halts_drd1_clears_its_dart_and_ends_its_tick,
                                handover_halt_timeout_leaves_the_dart_alone, handover_paces_drd2,
                                handover_sets_host_role_on_a_port_that_never_ran,
                                handover_refuses_the_debug_port_and_a_port_that_is_not_up,
                                settled_follows_the_automatic_bring_up, settled_names_a_skipped_port,
                                settled_waits_for_a_plugged_stick,
                                quiet_boot_prints_milestones_and_failures_only,
                                power_guard_ends_the_bring_up_before_the_controller,
                                power_guard_stops_the_idle_port, bring_up_limit_ends_a_stuck_run};
    int failed = 0;
    for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
        if (scenarios[i]()) {
            fprintf(stderr, "scenario %s failed\n", names[i]);
            failed++;
        }
    }
    if (failed)
        return 1;
    puts("usb_raw ok");
    return 0;
}
