/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#include "smp.h"
#include "smp_cfg.h"
#include "adt.h"
#include "aic.h"
#include "aic_regs.h"
#include "cpu_regs.h"
#include "devlayout.h"
#include "devtable.h"
#include "dbg/dbg_mode.h"
#include "dbg/dbg_park.h"
#include "memory.h"
#include "pmgr.h"
#include "psci.h"
#include "soc.h"
#include "spin_wait.h"
#include "string.h"
#include "types.h"
#include "utils.h"
#include "xnuboot.h"

#define CPU_START_OFF_S5L8960X 0x30000
#define CPU_START_OFF_S8000    0xd4000
#define CPU_START_OFF_T8103    0x54000
#define CPU_START_OFF_T8112    0x34000
#define CPU_START_OFF_T6020    0x28000
#define CPU_START_OFF_T6031    0x88000

#define CPU_REG_CORE    GENMASK(7, 0)
#define CPU_REG_CLUSTER GENMASK(10, 8)
#define CPU_REG_DIE     GENMASK(14, 11)

#define SMP_SHARED __attribute__((section(".data.smp_shared")))

#define RVBAR_LOCK BIT(0)
#define RVBAR_ADDR GENMASK(47, 12)

struct spin_table {
    u64 mpidr;
    u64 flag;
    u64 target;
    u64 args[4];
    u64 retval;
    u64 mmu_ready;
};

void *_reset_stack SMP_SHARED;
void *_reset_stack_el1 SMP_SHARED;

#define DUMMY_STACK_SIZE 0x1000
u8 dummy_stack[DUMMY_STACK_SIZE];     // Highest EL
u8 dummy_stack_el1[DUMMY_STACK_SIZE]; // EL1 stack if EL3 exists

u8 secondary_stacks[MAX_CPUS][SECONDARY_STACK_SIZE] ALIGNED(0x4000);
u8 secondary_stacks_el3[MAX_EL3_CPUS][SECONDARY_STACK_SIZE] ALIGNED(0x4000);

static bool wfe_mode SMP_SHARED = false;

static int target_cpu SMP_SHARED;

// debugging aid: start.S stores MPIDR here when a core reaches the reset vector
u64 smp_probe_mbox[64] SMP_SHARED;
static int cpu_nodes[MAX_CPUS];
static struct spin_table spin_table[MAX_CPUS] SMP_SHARED;

struct cpu_info {
    bool valid;
    u8 die;
    u8 cluster;
    u8 core;
    u64 impl_reg;
    bool reserved; // owned by the debug core: never started, never offered to the OS
};

static bool smp_initialized = false;
static u64 cpu_start_base;
static struct cpu_info cpu_info[MAX_CPUS];

// Used from start.S to find the correct stack after the first entry
struct smp_reset_stack {
    u64 mpidr;
    u64 stack;
};

struct smp_reset_stack smp_reset_stacks[MAX_CPUS] SMP_SHARED = {
    [0 ... MAX_CPUS - 1] = {.mpidr = ~0ULL, .stack = 0},
};

extern u8 _vectors_start[0];
extern u8 _stack_bot[0];
int boot_cpu_idx SMP_SHARED = -1;
u64 boot_cpu_mpidr SMP_SHARED = 0;

// Acknowledges the IPI that woke this core from its spin-table wait (the same steps the wait loop always took).
void smp_ipi_ack(void)
{
    if (cpu_features->fast_ipi) {
        msr(SYS_IMP_APL_IPI_SR_EL1, 1);
    } else {
        aic_ack(); // Actually read IPI reason
        aic_write(AIC_IPI_ACK, AIC_IPI_OTHER);
        aic_write(AIC_IPI_MASK_CLR, AIC_IPI_OTHER);
    }
}

void smp_secondary_entry(void)
{
    u64 mpidr = mrs(MPIDR_EL1) & 0xFFFFFF;
    int index = target_cpu;

    // target_cpu identifies us during the initial start handshake, but may
    // be stale on an RVBAR re-entry after deep wfi
    for (int i = 0; i < MAX_CPUS; i++) {
        if (smp_reset_stacks[i].mpidr == mpidr) {
            index = i;
            break;
        }
    }

    smp_reset_stacks[index].stack = (u64)secondary_stacks[index] + SECONDARY_STACK_SIZE;
    smp_reset_stacks[index].mpidr = mpidr;
    sysop("dsb sy");

    struct spin_table *me = &spin_table[index];

    if (in_el2())
        msr(TPIDR_EL2, index);
    else
        msr(TPIDR_EL1, index);

    printf("  Index: %d (table: %p)\n\n", index, me);

    me->mpidr = mpidr;
    if (!sptm_boot) {
        mmu_secondary_init();
        me->mmu_ready = 1;
    }

    sysop("dmb sy");
    me->flag++;
    sysop("dmb sy");
    u64 target;
    if (!cpu_features->fast_ipi)
        aic_write(AIC_IPI_MASK_SET, AIC_IPI_SELF); // we only use the "other" IPI

    while (1) {
        while (!(target = me->target)) {
            if (wfe_mode) {
                sysop("wfe");
            } else {
                deep_wfi();

                smp_ipi_ack();
            }
            sysop("isb");
        }
        sysop("dmb sy");
        me->flag++;
        sysop("dmb sy");
        me->retval = ((u64 (*)(u64 a, u64 b, u64 c, u64 d))target)(me->args[0], me->args[1],
                                                                   me->args[2], me->args[3]);
        sysop("dmb sy");
        me->target = 0;
        sysop("dmb sy");
    }
}

void smp_secondary_prep_el3(void)
{
    msr(TPIDR_EL3, target_cpu);
    return;
}

/* The start-mask stride (bits per cluster): read from the ADT /cpus topology once, in smp_init, and passed to cpu_mask_bit; not re-parsed per CPU. */
static u32 mask_stride = 4;

static u32 smp_mask_stride(void)
{
    // the device descriptor of this chip-id (T6050/T6051: clusters have six cores, not four) names the stride; the ADT /cpus topology wins when readable
    const struct devtable_entry *d = devtable_find_chip(chip_id);

    if (d && (d->have & DEVTABLE_HAVE_MASK_STRIDE)) {
        struct dl_topology t;

        if (adt && dl_cpu_topology(adt, &t) == DL_OK && t.max_cores_per_cluster)
            return t.max_cores_per_cluster;
        return d->mask_stride;
    }

    return 4;
}

static u32 cpu_mask_bit(const struct cpu_info *cpu, u32 stride)
{
    return 1 << (stride * cpu->cluster + cpu->core);
}

/* The previous image's debug core, parked in a slot of the DBG region (dbg_park.h) and restartable from there: the slot's address, 0 = none. */
static u64 parked_slot[MAX_CPUS];

void smp_set_parked(int cpu, u64 slot)
{
    if (cpu >= 0 && cpu < MAX_CPUS)
        parked_slot[cpu] = slot;
}

static void smp_start_cpu(int index, const struct cpu_info *cpu)
{
    int i;

    if (index >= MAX_CPUS)
        return;

    if (has_el3() && index >= MAX_EL3_CPUS)
        return;

    if (spin_table[index].flag)
        return;

    /* A cold start enters at RVBAR (smp_cfg.h smp_rvbar_plan). A core parked by the previous image does not: the go word names the entry. */
    enum smp_rvbar rv = parked_slot[index] ? SMP_RVBAR_MATCH : smp_rvbar_plan(read64(cpu->impl_reg), (u64)_vectors_start, cpu_features->apple_sysregs_unlocked);

    if (rv == SMP_RVBAR_REFUSE) {
        printf("CPU %d (%d:%d:%d) not started: its RVBAR 0x%lx is locked and is not this image's vectors 0x%lx (an image of another layout than the installed object)\n",
               index, cpu->die, cpu->cluster, cpu->core, read64(cpu->impl_reg), (u64)_vectors_start);
        return;
    }

    printf("Starting CPU %d (%d:%d:%d)... ", index, cpu->die, cpu->cluster, cpu->core);

    memset(&spin_table[index], 0, sizeof(struct spin_table));

    target_cpu = index;
    if (has_el3()) {
        _reset_stack = secondary_stacks_el3[index] + SECONDARY_STACK_SIZE; // EL3
        _reset_stack_el1 = secondary_stacks[index] + SECONDARY_STACK_SIZE; // EL1
    } else
        _reset_stack = secondary_stacks[index] + SECONDARY_STACK_SIZE;

    sysop("dsb sy");

    if (parked_slot[index]) {
        /* A core the previous image parked (it never stopped, so the PMGR has nothing to start): it waits in its slot for an entry address and jumps to it
         * as a reset vector, the same entry RVBAR gives a cold core. The slot is read with the MMU off, straight from memory: clean our line first. */
        if (cpu_features->apple_sysregs_unlocked) {
            /* Same write as the cold branch below: a core restarted from a slot still has the RVBAR
             * of whichever image cold-started it, and an RVBAR entry must land in this image's code. */
            write64(cpu->impl_reg, (u64)_vectors_start);
        }

        volatile u64 *go = (volatile u64 *)(parked_slot[index] + DBG_PARK_GO_OFF);

        *go = (u64)_vectors_start;
        dc_civac_range((void *)go, sizeof *go);
        sysop("dsb sy");
        sysop("sev");
    } else {
        if (rv == SMP_RVBAR_WRITE) {
            // This also clears RVBAR_LOCK, so that HV can set RVBAR later when the core is running. On M4 and later only an RVBAR iBoot left unlocked gets here.
            write64(cpu->impl_reg, (u64)_vectors_start);
            sysop("dsb sy");
        }

        u64 start_base = cpu_start_base + cpu->die * PMGR_DIE_OFFSET;

        // Some kind of system level startup/status bit
        // Without this, IRQs don't work
        write32(start_base + 0x4, cpu_mask_bit(cpu, mask_stride));

        // Actually start the core
        write32(start_base + 0x8 + 4 * cpu->cluster, 1 << cpu->core);
    }

    for (i = 0; i < 100; i++) {
        sysop("dmb ld");
        if (spin_table[index].flag)
            break;
        udelay(1000);
    }

    if (i >= 100)
        printf("Failed!\n");
    else {
        printf("  Started.\n");
        /* The core left its slot for the entry (its flag comes from code past the jump): the slot is free, and parked_slot says only where a core waits. A start that
         * failed keeps it: the core may still be there. */
        parked_slot[index] = 0;
    }

    _reset_stack = dummy_stack + DUMMY_STACK_SIZE;
    _reset_stack_el1 = dummy_stack_el1 + DUMMY_STACK_SIZE;
}

static int smp_stop_call(int index, bool deep_sleep)
{
    struct spin_table *target = &spin_table[index];
    u64 flag = target->flag;
    target->args[0] = deep_sleep;
    target->args[1] = 0;
    target->args[2] = 0;
    target->args[3] = 0;
    sysop("dmb sy");
    target->target = (u64)cpu_sleep;
    sysop("dsb sy");

    if (wfe_mode)
        sysop("sev");
    else
        smp_send_ipi(index);

    for (int i = 0; i < 100; i++) {
        sysop("dmb ld");
        if (target->flag != flag)
            return 0;
        udelay(1000);
    }

    target->target = 0;
    sysop("dsb sy");
    return -1;
}

/* The PMGR stop request of a core: what smp_stop_cpu writes before it asks the core to sleep. */
static void smp_stop_request(const struct cpu_info *cpu)
{
    u64 start_base = cpu_start_base + cpu->die * PMGR_DIE_OFFSET;

    write32(start_base + 0x0, cpu_mask_bit(cpu, mask_stride));
}

/* The status smp_stop_cpu polls: the core's run state in its implementation registers reads 0 once it is powered down. */
static bool smp_core_off(const struct cpu_info *cpu)
{
    return !(read64(cpu->impl_reg + 0x100) & 0xff);
}

static int smp_stop_cpu(int index, const struct cpu_info *cpu, bool deep_sleep)
{
    if (index >= MAX_CPUS)
        return 0;

    if (!spin_table[index].flag)
        return 0;

    printf("Stopping CPU %d (%d:%d:%d)... ", index, cpu->die, cpu->cluster, cpu->core);

    smp_stop_request(cpu);

    if (smp_stop_call(index, deep_sleep) < 0) {
        printf("Failed (sleep handshake)!\n");
        return -1;
    }

    int i;
    for (i = 0; i < 100; i++) {
        sysop("dmb ld");
        if (smp_core_off(cpu))
            break;
        udelay(1000);
    }

    if (i >= 100) {
        printf("Failed (still running)!\n");
        return -1;
    }

    printf("  Stopped.\n");
    memset(&spin_table[index], 0, sizeof(struct spin_table));
    sysop("dsb sy");
    return 0;
}

int smp_init(void)
{
    if (smp_initialized)
        return 0;

    mask_stride = smp_mask_stride();

    int pmgr_path[8];
    u64 pmgr_reg;
    u64 cpu_start_off;

    if (pmgr_adt_path_offset_trace(adt, pmgr_path) < 0) {
        printf("Error getting %s node\n", pmgr_name);
        return -1;
    }
    if (adt_get_reg(adt, pmgr_path, "reg", 0, &pmgr_reg, NULL) < 0) {
        printf("Error getting %s regs\n", pmgr_name);
        return -1;
    }

    int arm_io_node;
    if ((arm_io_node = adt_path_offset(adt, "/arm-io")) < 0) {
        printf("Error getting /arm-io node\n");
        return -1;
    }

    int node = adt_path_offset(adt, "/cpus");
    if (node < 0) {
        printf("Error getting /cpus node\n");
        return -1;
    }

    memset(cpu_nodes, 0, sizeof(cpu_nodes));
    memset(cpu_info, 0, sizeof(cpu_info));

    switch (chip_id) {
        case S5L8960X:
        case T7000:
        case T7001:
            cpu_start_off = CPU_START_OFF_S5L8960X;
            break;
        case S8000:
        case S8001:
        case S8003:
        case T8010:
        case T8011:
        case T8012:
        case T8015:
            cpu_start_off = CPU_START_OFF_S8000;
            break;
        case T8103:
        case T6000:
        case T6001:
        case T6002:
            cpu_start_off = CPU_START_OFF_T8103;
            break;
        case T8112:
        case T8122:
        case T8132:
        case T8140:
        case T8142:
        case T8152:
            cpu_start_off = CPU_START_OFF_T8112;
            break;
        case T6020:
        case T6021:
        case T6022:
            cpu_start_off = CPU_START_OFF_T6020;
            break;
        case T6030:
            cpu_start_off = CPU_START_OFF_T8112;
            break;
        case T6031:
        case T6032:
        case T6034:
        case T6040:
        case T6041:
        case T6050:
        case T6051:
            cpu_start_off = CPU_START_OFF_T6031;
            break;
        default:
            printf("CPU start offset is unknown for this SoC!\n");
            return -1;
    }

    ADT_FOREACH_CHILD(adt, node)
    {
        u32 cpu_id;

        if (ADT_GETPROP(adt, node, "cpu-id", &cpu_id) < 0)
            if (ADT_GETPROP(adt, node, "reg", &cpu_id) < 0)
                continue;

        if (cpu_id >= MAX_CPUS) {
            printf("cpu-id %d exceeds max CPU count %d: increase MAX_CPUS\n", cpu_id, MAX_CPUS);
            continue;
        }

        cpu_nodes[cpu_id] = node;
    }

    /* The boot cpu id never changes once set */
    if (boot_cpu_idx == -1) {
        /* Figure out which CPU we are on by seeing which CPU is running */

        /* This seems silly but it's what XNU does */
        for (int i = 0; i < MAX_CPUS; i++) {
            int cpu_node = cpu_nodes[i];
            if (!cpu_node)
                continue;
            const char *state = adt_getprop(adt, cpu_node, "state", NULL);
            if (!state)
                continue;
            if (strcmp(state, "running") == 0) {
                boot_cpu_idx = i;
                boot_cpu_mpidr = mrs(MPIDR_EL1);
                if (in_el2())
                    msr(TPIDR_EL2, boot_cpu_idx);
                else
                    msr(TPIDR_EL1, boot_cpu_idx);
                break;
            }
        }
    }

    if (boot_cpu_idx == -1) {
        printf(
            "Could not find currently running CPU in cpu table, can't start other processors!\n");
        return -1;
    }

    spin_table[boot_cpu_idx].mpidr = mrs(MPIDR_EL1) & 0xFFFFFF;
    smp_reset_stacks[boot_cpu_idx].stack = (u64)_stack_bot;
    smp_reset_stacks[boot_cpu_idx].mpidr = spin_table[boot_cpu_idx].mpidr;
    sysop("dsb sy");

    for (int i = 0; i < MAX_CPUS; i++) {
        int cpu_node = cpu_nodes[i];

        if (!cpu_node)
            continue;

        u32 reg;
        u64 cpu_impl_reg[2];
        if (ADT_GETPROP(adt, cpu_node, "reg", &reg) < 0)
            continue;
        if (ADT_GETPROP_ARRAY(adt, cpu_node, "cpu-impl-reg", cpu_impl_reg) < 0) {
            u32 reg_len;
            const u64 *regs = adt_getprop(adt, arm_io_node, "reg", &reg_len);
            if (!regs)
                continue;
            u32 index = 2 * i + 2;
            if (reg_len < index)
                continue;
            memcpy(cpu_impl_reg, &regs[index], 16);
        }

        cpu_info[i].valid = true;
        cpu_info[i].core = FIELD_GET(CPU_REG_CORE, reg);
        cpu_info[i].cluster = FIELD_GET(CPU_REG_CLUSTER, reg);
        cpu_info[i].die = FIELD_GET(CPU_REG_DIE, reg);
        cpu_info[i].impl_reg = cpu_impl_reg[0];
    }

    if (dbg_mode == DBG_MODE_ON) {
        // the debug core is the last ADT node (DC-3), so the OS-visible CPU list loses its tail only;
        // produce_smp in edk2_handoff.c enforces it
        int ncpus = 0;
        for (int i = 0; i < MAX_CPUS; i++)
            if (cpu_info[i].valid)
                ncpus = i + 1;

        int dbg_cpu = dbg_pick_cpu(ncpus, boot_cpu_idx);
        if (dbg_cpu >= 0) {
            cpu_info[dbg_cpu].reserved = true;
            printf("CPU %d is reserved for the debug core\n", dbg_cpu);
        }
    }

    cpu_start_base = pmgr_reg + cpu_start_off;

    smp_initialized = true;

    return 0;
}

void smp_start_secondaries(void)
{
    printf("Starting secondary CPUs...\n");

    if (!smp_initialized)
        return;

    for (int i = 0; i < MAX_CPUS; i++) {
        struct cpu_info *cpu = &cpu_info[i];

#ifdef EL2_SMP_DIAG
        if (i != 1)
            continue;
#endif

        if (!cpu->valid || cpu->reserved)
            continue;

        if (i == boot_cpu_idx) {
            // Check if already locked
            if (FIELD_GET(RVBAR_LOCK, read64(cpu->impl_reg)))
                continue;

            // Unlocked, write _vectors_start into boot CPU's rvbar
            write64(cpu->impl_reg, (u64)_vectors_start);
            sysop("dmb sy");

            continue;
        }

        smp_start_cpu(i, cpu);
    }
}

int smp_stop_secondaries(bool deep_sleep)
{
    printf("Stopping secondary CPUs...\n");

    if (!smp_initialized)
        return 0;

    smp_set_wfe_mode(true);
    int ret = 0;

    for (int i = 0; i < MAX_CPUS; i++) {
        struct cpu_info *cpu = &cpu_info[i];

        if (!cpu->valid || i == boot_cpu_idx)
            continue;

        if (smp_stop_cpu(i, cpu, deep_sleep) < 0)
            ret = -1;
    }

    return ret;
}

void smp_send_ipi(int cpu)
{
    if (cpu >= MAX_CPUS)
        return;

    u64 mpidr = spin_table[cpu].mpidr;
    if (cpu_features->fast_ipi) {
        msr(SYS_IMP_APL_IPI_RR_GLOBAL_EL1, (mpidr & 0xff) | ((mpidr & 0xff00) << 8));
    } else {
        aic_write(AIC_IPI_SEND, AIC_IPI_SEND_CPU(cpu));
    }
}

void smp_call4(int cpu, void *func, u64 arg0, u64 arg1, u64 arg2, u64 arg3)
{
    if (cpu >= MAX_CPUS)
        return;

    struct spin_table *target = &spin_table[cpu];

    if (cpu == boot_cpu_idx)
        return;

    u64 flag = target->flag;
    target->args[0] = arg0;
    target->args[1] = arg1;
    target->args[2] = arg2;
    target->args[3] = arg3;
    sysop("dmb sy");
    target->target = (u64)func;
    sysop("dsb sy");

    if (wfe_mode)
        sysop("sev");
    else
        smp_send_ipi(cpu);

    while (target->flag == flag)
        sysop("dmb sy");
}

// Posts func(arg0, arg1, 0, 0) to a core that waits in its spin loop (the secondary entry loop or the PSCI park loop) and returns at
// once: no flag wait, so a function that never returns (el2_vcpu_boot) cannot hang the caller. The core must be alive.
void smp_post(int cpu, void *func, u64 arg0, u64 arg1)
{
    struct spin_table *target;

    if (cpu < 0 || cpu >= MAX_CPUS || cpu == boot_cpu_idx)
        return;
    target = &spin_table[cpu];
    target->args[0] = arg0;
    target->args[1] = arg1;
    target->args[2] = 0;
    target->args[3] = 0;
    sysop("dmb sy");
    target->target = (u64)func;
    sysop("dsb sy");
    smp_send_ipi(cpu);
    sysop("sev");
}

// Frees the calling core's spin-table slot, for a function posted with smp_post that does not return: the wait loops clear it
// themselves only when the function comes back, and a stale target would be run again from the park loop.
void smp_target_done(void)
{
    spin_table[mrs(TPIDR_EL2)].target = 0;
    sysop("dmb sy");
}

u64 smp_wait(int cpu)
{
    if (cpu >= MAX_CPUS)
        return 0;

    struct spin_table *target = &spin_table[cpu];

    while (target->target)
        sysop("dmb sy");

    return target->retval;
}

void smp_set_wfe_mode(bool new_mode)
{
    wfe_mode = new_mode;
    sysop("dsb sy");

    for (int cpu = 0; cpu < MAX_CPUS; cpu++)
        if (cpu != boot_cpu_idx && smp_is_alive(cpu))
            smp_send_ipi(cpu);

    sysop("sev");
}

bool smp_is_alive(int cpu)
{
    if (cpu < 0 || cpu >= MAX_CPUS)
        return false;

    return spin_table[cpu].flag;
}

bool smp_cpu_mmu_ready(int cpu)
{
    if (cpu < 0 || cpu >= MAX_CPUS)
        return false;
    if (cpu == boot_cpu_idx)
        return mmu_active();
    if (!smp_is_alive(cpu))
        return false;
    return spin_table[cpu].mmu_ready;
}

u32 smp_cpu_count(void)
{
    u32 count = 0;
    for (int cpu = 0; cpu < MAX_CPUS; cpu++)
        count += cpu_info[cpu].valid;
    return count;
}

u32 smp_online_count(void)
{
    u32 count = boot_cpu_idx >= 0;
    for (int cpu = 0; cpu < MAX_CPUS; cpu++)
        if (cpu != boot_cpu_idx && smp_cpu_mmu_ready(cpu))
            count++;
    return count;
}

uint64_t smp_get_mpidr(int cpu)
{
    if (cpu >= MAX_CPUS)
        return 0;

    return spin_table[cpu].mpidr;
}

u64 smp_get_release_addr(int cpu)
{
    struct spin_table *target = &spin_table[cpu];

    if (cpu >= MAX_CPUS)
        return 0;

    target->args[0] = 0;
    target->args[1] = 0;
    target->args[2] = 0;
    target->args[3] = 0;
    return (u64)&target->target;
}

bool smp_cpu_valid(int cpu)
{
    if (cpu < 0 || cpu >= MAX_CPUS)
        return false;
    return cpu_info[cpu].valid;
}

bool smp_cpu_reserved(int cpu)
{
    if (cpu < 0 || cpu >= MAX_CPUS)
        return false;
    return cpu_info[cpu].reserved;
}

int smp_dbg_cpu(void)
{
    for (int cpu = 0; cpu < MAX_CPUS; cpu++)
        if (cpu_info[cpu].reserved)
            return cpu;
    return -1;
}

static int released_dbg = -1;

int smp_release_dbg(void)
{
    int cpu = smp_dbg_cpu();
    u64 mpidr;

    if (cpu < 0 || parked_slot[cpu])
        return -1;
    cpu_info[cpu].reserved = false;
    released_dbg = cpu;
    mpidr = smp_cpu_mpidr(cpu);
    if (psci_register_cpu(cpu, mpidr))
        printf("PSCI: failed to register released CPU %d (mpidr 0x%lx)\n", cpu, mpidr);
    return cpu;
}

int smp_released_dbg(void)
{
    return released_dbg;
}

bool smp_dbg_core_startable(void)
{
    int cpu = smp_dbg_cpu();

    if (cpu >= 0) /* still reserved (DBG_CORE=keep: dbg_prepare's dark branch leaves it in reset): startable unless it waits in a park slot or was started */
        return !parked_slot[cpu] && !spin_table[cpu].flag;
    cpu = released_dbg;
    return cpu >= 0 && cpu < MAX_CPUS && !parked_slot[cpu] && !spin_table[cpu].flag;
}

int smp_reclaim_dbg(void)
{
    int cpu;

    if (!smp_dbg_core_startable())
        return -1;
    cpu = smp_dbg_cpu();
    if (cpu >= 0)
        return cpu;
    cpu = released_dbg;
    cpu_info[cpu].reserved = true;
    released_dbg = -1;
    psci_unregister_cpu(cpu);
    return cpu;
}

bool smp_dbg_in_slot(int cpu)
{
    return cpu >= 0 && cpu < MAX_CPUS && parked_slot[cpu];
}

int smp_start_released(int cpu)
{
    if (cpu < 0 || cpu >= MAX_CPUS || cpu != released_dbg)
        return -1;
    /* The debug core that ran here is parked (the caller saw its magic): its start flag and mmu_ready belong to a run that is over, and smp_start_cpu does not start a core
     * whose flag is up. The flag is what smp_is_alive reads, so a core in the slot is not alive until the entry has run again. */
    spin_table[cpu].flag = 0;
    spin_table[cpu].mmu_ready = 0;
    sysop("dsb sy");
    smp_start_cpu(cpu, &cpu_info[cpu]);
    return spin_table[cpu].flag ? 0 : -1;
}

// Everything a cold core touches before it has its MMU and caches on is read from DRAM: the file-backed image (vectors, text, rodata, data, the shared SMP words) and the
// probe table. An image that was copied into place by a stage that cleaned only to the point of unification (m1n1's chainload stub: dc cvau) may still have dirty lines in this
// core's caches; iBoot's own load leaves none. Clean and invalidate them to the point of coherency first (a few ms for the 2.7 MB), then drop our copy of the probe table so the
// failure line reads what the other core wrote.
void smp_image_to_poc(void)
{
    extern char _low_end[];

    dc_civac_range(_base, (size_t)(_low_end - _base));
    dc_civac_range(smp_probe_mbox, sizeof smp_probe_mbox);
    sysop("dsb sy");
    sysop("isb");
}

// The only way to start the reserved core, for dbg_prepare. smp_start_secondaries skips it.
int smp_start_reserved(int cpu)
{
    if (!smp_cpu_reserved(cpu))
        return -1;
    smp_image_to_poc();

    smp_start_cpu(cpu, &cpu_info[cpu]);
    return spin_table[cpu].flag ? 0 : -1;
}

// The reserved core's PMGR status word (the register smp_stop_cpu polls, its low byte read as the run state), for the console and the screen only: a core
// the PMGR had stopped read 0x5580804aef20d900 where a cold one reads 0x558040000000d800, and nothing in the tree names the fields beyond the low byte.
u64 smp_reserved_status(int cpu)
{
    if (!smp_cpu_reserved(cpu))
        return ~0ULL;
    return read64(cpu_info[cpu].impl_reg + 0x100);
}

// The reserved core's RVBAR word (cpu-impl-reg + 0: bits 47:12 the reset vector, bit 0 the lock), for the console and the screen only. iBoot sets and locks it before
// the first instruction of this image; this image never writes it on M4 and later (apple_sysregs_unlocked is false). A raw object reads its load base here; a
// kernel-collection object (kmutil configure-boot without --raw) reads the page of its entry point, its __TEXT_EXEC (hardware runs kc-plain2, tso-actlr-try).
u64 smp_reserved_rvbar(int cpu)
{
    if (!smp_cpu_reserved(cpu))
        return ~0ULL;
    return read64(cpu_info[cpu].impl_reg);
}

// True when a core other than the boot core and the reserved one has been started: the handover of a new image refuses then (a running
// secondary would execute the image that is about to be overwritten).
bool smp_secondaries_alive(void)
{
    for (int cpu = 0; cpu < MAX_CPUS; cpu++)
        if (cpu != boot_cpu_idx && !cpu_info[cpu].reserved && spin_table[cpu].flag)
            return true;
    return false;
}

// The debug core sets its start flag through this; smp_start_cpu has zeroed the whole u64 before.
u32 *smp_spin_flag_ptr(int cpu)
{
    return (u32 *)&spin_table[cpu].flag;
}

// Same for mmu_ready, which smp_online_count needs before it counts a core.
u64 *smp_mmu_ready_ptr(int cpu)
{
    return &spin_table[cpu].mmu_ready;
}

// MPIDR_EL1 & 0xFFFFFF from the ADT reg: AFF0=core, AFF1=cluster, AFF2=die (K13).
u64 smp_cpu_mpidr(int cpu)
{
    const struct cpu_info *c = &cpu_info[cpu];

    return (u64)c->core | ((u64)c->cluster << 8) | ((u64)c->die << 16);
}

// Register every ADT CPU with the PSCI core, under its smp_cpu_mpidr.
void smp_psci_register_all(void)
{
    int registered = 0;

    for (int i = 0; i < MAX_CPUS; i++) {
        const struct cpu_info *cpu = &cpu_info[i];
        if (!cpu->valid || cpu->reserved)
            continue;
        u64 mpidr = smp_cpu_mpidr(i);
        if (psci_register_cpu(i, mpidr))
            printf("PSCI: failed to register CPU %d (mpidr 0x%lx)\n", i, mpidr);
        else
            registered++;
    }
    if (smp_dbg_cpu() >= 0)
        printf("PSCI: %d CPUs registered, CPU %d reserved for the debug core\n", registered,
               smp_dbg_cpu());
    else
        printf("PSCI: %d CPUs registered\n", registered);
    if (boot_cpu_idx >= 0 && psci_set_boot_cpu(boot_cpu_idx))
        printf("PSCI: failed to mark boot CPU %d\n", boot_cpu_idx);
}

// The guest's PSCI table: forget the ADT-formula CPUs and register vCPU i < guest_cpus under the real MPIDR the started core reads
// (spin table, MPIDR_EL1 & 0xFFFFFF), the value the MADT publishes. The boot vCPU is cpu 0. A held core (debug, service) is not
// registered, so CPU_ON for it is INVALID_PARAMETERS.
void smp_psci_register_guest(int guest_cpus)
{
    psci_clear_cpus();
    for (int i = 0; i < guest_cpus && i < MAX_CPUS; i++) {
        u64 mpidr = smp_get_mpidr(i);

        if (!mpidr || psci_register_cpu(i, mpidr))
            printf("PSCI: failed to register guest CPU %d (mpidr 0x%lx)\n", i, mpidr);
    }
    if (psci_set_boot_cpu(0))
        printf("PSCI: failed to mark guest boot CPU 0\n");
}

// PSCI CPU_ON glue: start the core if it has never booted, then redirect the
// (spin-table or parked) CPU to entry with x0 = context_id.
int smp_psci_cpu_on(int index, u64 entry, u64 context_id)
{
    struct spin_table *target;

    if (index < 0 || index >= MAX_CPUS)
        return -1;
    if (!cpu_info[index].valid)
        return -1;
    if (!entry)
        return -1;

    if (!spin_table[index].flag) {
        smp_start_cpu(index, &cpu_info[index]);
        if (!spin_table[index].flag)
            return -1;
    }

    target = &spin_table[index];
    target->args[0] = context_id;
    target->args[1] = 0;
    target->args[2] = 0;
    target->args[3] = 0;
    sysop("dmb sy");
    target->target = entry;
    sysop("dsb sy");

    smp_send_ipi(index);
    sysop("sev");
    return 0;
}

// PSCI CPU_OFF glue: park the calling CPU at EL2 until a later CPU_ON
// re-targets it. Entered from the HVC dispatcher with ELR_EL2/SPSR_EL2
// already redirected here; never returns.
void smp_psci_park_this_cpu(void)
{
    int index = (int)mrs(TPIDR_EL2);
    struct spin_table *me;

    if (index < 0 || index >= MAX_CPUS)
        reboot();

    me = &spin_table[index];

    for (;;) {
        u64 target;
        while (!(target = me->target)) {
            sysop("wfe");
            sysop("isb");
        }
        sysop("dmb sy");
        me->flag++;
        sysop("dmb sy");
        me->retval = ((u64 (*)(u64 a, u64 b, u64 c, u64 d))target)(me->args[0], me->args[1],
                                                                   me->args[2], me->args[3]);
        sysop("dmb sy");
        me->target = 0;
        sysop("dmb sy");
    }
}

static u64 smp_cntpct(void)
{
    sysop("dmb sy");
    return mrs(CNTPCT_EL0);
}

bool smp_cpu_idle(int cpu)
{
    if (cpu < 0 || cpu >= MAX_CPUS)
        return false;
    return spin_table[cpu].target == 0;
}

bool smp_posted(int cpu, u64 *func, u64 *a0, u64 *a1)
{
    struct spin_table *t;
    u64 f;

    if (cpu < 0 || cpu >= MAX_CPUS)
        return false;
    t = &spin_table[cpu];
    f = __atomic_load_n(&t->target, __ATOMIC_ACQUIRE);
    if (!f)
        return false;
    *func = f;
    *a0 = t->args[0];
    *a1 = t->args[1];
    return true;
}

bool smp_call4_bounded(int cpu, void *func, u64 a0, u64 a1, u64 a2, u64 a3, u32 timeout_ms)
{
    struct spin_table *target;
    u64 flag;

    if (cpu < 0 || cpu >= MAX_CPUS || cpu == boot_cpu_idx)
        return false;

    target = &spin_table[cpu];
    flag = target->flag;
    target->args[0] = a0;
    target->args[1] = a1;
    target->args[2] = a2;
    target->args[3] = a3;
    sysop("dmb sy");
    target->target = (u64)func;
    sysop("dsb sy");

    if (wfe_mode)
        sysop("sev");
    else
        smp_send_ipi(cpu);

    return spin_wait_change(&target->flag, flag, (u64)timeout_ms * mrs(CNTFRQ_EL0) / 1000, smp_cntpct);
}
