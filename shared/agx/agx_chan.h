// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host->firmware command rings: DataMaster (CL/3D/TA) and device-control. Entry layouts, the
 * shared ring header and the producer rules come from the observation;
 * the kick is a mailbox word, not an MMIO doorbell, so this module
 * only builds the word and hands it to the transport agx_chan_init installs from the RTKit layer
 * (agx_rtkit_send_kick, endpoint 0x21). */
#ifndef AGX_CHAN_H
#define AGX_CHAN_H

#include <stdbool.h>
#include "agx.h"
#include "agx_fwinit.h"
#include "agx_mm.h"

/* AGFIAcceleratorCommandType; also the cmdType bits 1:0 of the DataMaster kick word.
 * [PROVEN] */
enum agx_dm_type {
    AGX_DM_TA = 0,
    AGX_DM_3D = 1,
    AGX_DM_CL = 2,
};
#define AGX_DM_TYPES 3

/* One ring object per (type, k): TA at fw+0x3a8, 3D at fw+0x448, CL at fw+0x4e8, stride 0x28
 *. The 0xa0 gap between the bases holds 4 ring objects; the 3D selector
 * is a bool, so 3D uses 2 of its 4. 4 per type is derived here from that layout [INFERRED]. */
#define AGX_CHAN_DM_RINGS_PER_TYPE 4
#define AGX_CHAN_DM_RINGS (AGX_DM_TYPES * AGX_CHAN_DM_RINGS_PER_TYPE)
/* flat ring ids: DataMaster rings first, then the two device-control rings (one per firmware role) */
#define AGX_CHAN_RING_DM(type, k) ((unsigned)(type) * AGX_CHAN_DM_RINGS_PER_TYPE + (unsigned)(k))
#define AGX_CHAN_RING_DEVCTL(role) (AGX_CHAN_DM_RINGS + (unsigned)(role))
#define AGX_CHAN_RINGS (AGX_CHAN_DM_RINGS + 2)

/* every ring has 256 slots and u8 indices */
#define AGX_CHAN_SLOTS 256

/* DataMaster entry, 24 bytes, as the encoder writes it */
AGX_PACKED_BEGIN
typedef struct AGX_PACKED agx_dm_entry {
    uint64_t unk0;      /* +0x00 not written by the host; writer/reader UNRESOLVED */
    uint64_t channel;   /* +0x08 FW VA of the channel's 0x80-byte _AGFIChannelState element P, which the firmware reads
                         * (VR S4 [PROVEN] FW 0xfffffc0000026cbc-0x26cf0). Kext writer: channel+0x80 =
                         * vt+0x158(block owner) + 0x80*(idx mod count) (VR2 Q6 [PROVEN] AGXChannel::init
                         * kext code). That the value is a FW VA is INFERRED. The block owner class and its
                         * vt+0x158 (FW VA base) are UNRESOLVED. */
    uint32_t type;      /* +0x10 enum agx_dm_type; the firmware requires it to equal the sub-ring j, else the entry is
                         * consumed without dispatch (VR S4 [PROVEN] FW 0xfffffc000001385c-0x13990) */
    uint16_t stamp;     /* +0x14 end index into the channel's record ring, < header +0x60 (VR S4 [PROVEN]) */
    uint8_t slot;       /* +0x16 channel slot (VR S4 [PROVEN]) */
    uint8_t flags;      /* +0x17 nonzero: firmware cleans the channel struct first (VR S4 [PROVEN]) */
} agx_dm_entry;
AGX_PACKED_END
_Static_assert(sizeof(agx_dm_entry) == 24, "DataMaster entry is 24 bytes");

/* Device-control opcodes and messages.tsv; names are the observed behaviour's suggestions.
 * 0x3d..0x3f exist only as case labels, no builder: role UNRESOLVED. */
enum agx_devctl_op {
    AGX_DC_PM_MEMORY_GRANT_REPLY = 0x08,
    AGX_DC_GPU_IDLE_POWER_OFF = 0x0a,
    AGX_DC_HOTSPOT_SENSOR_OFFSETS = 0x0b,
    AGX_DC_KERNEL_COMMAND = 0x0e,
    AGX_DC_SET_CDM_WORKLOAD_DIST = 0x0f,
    AGX_DC_RESET_CDM_WORKLOAD_DIST = 0x10,
    AGX_DC_SET_VKS_CDM_WORKLOAD_DIST = 0x11,
    AGX_DC_RESET_VKS_CDM_WORKLOAD_DIST = 0x12,
    AGX_DC_RELEASE_RESOURCE = 0x13,
    AGX_DC_DEPRIORITIZE_DSID = 0x14,
    AGX_DC_FORCE_CONFIG_SNAPSHOT_1 = 0x15,
    AGX_DC_SET_DEFAULT_QOS_TARGETS = 0x16,
    AGX_DC_SET_DEFAULT_QOS_THRESHOLDS = 0x17,
    AGX_DC_CONFIGURE_FRG_POWER_NAP = 0x18,
    AGX_DC_GIFAF_BULK_STREAMING_HINT = 0x19,
    AGX_DC_DM_CTX_SWITCH_HISTOGRAM = 0x1a,
    AGX_DC_QUERY_SFE_THM_COUNT = 0x1b,
    AGX_DC_GVDM_MODE = 0x1c,
    AGX_DC_SET_APP_GPU_ROLE = 0x1f,
    AGX_DC_DISPLAY_POWER_MGMT_PARAMS = 0x22,
    AGX_DC_SET_AFR_PERF_STATE = 0x24,
    AGX_DC_SET_QOS_KNOB = 0x25,
    AGX_DC_PROCESS_EXIT_TIMEOUT = 0x29,
    AGX_DC_FORCE_CONFIG_SNAPSHOT_2 = 0x2a,
    AGX_DC_KSM_POWER_GATING_OVERRIDES = 0x2b,
    AGX_DC_EXTERNAL_KILL_OR_CS_REQUEST = 0x2c,
    AGX_DC_UPDATE_LUD_HINTS = 0x2d,
    AGX_DC_COMPLETE_REQUEST = 0x2e,
    AGX_DC_UPDATE_UMA_RECALL = 0x30,
    AGX_DC_MGPU_AVMR_LOOP_OVERRIDE = 0x31,
    AGX_DC_GATHER_POWER_COUNTER_DATA = 0x32,
    AGX_DC_INVALIDATE_ICACHE = 0x33,
    AGX_DC_RIARTU_LEVELS_DISABLE_MASK = 0x34,
    AGX_DC_RIARTT_DISABLED = 0x35,
    AGX_DC_POWER_COUNTER_SELECTION_LIST = 0x38,
    AGX_DC_REMOTE_IOP_POWER_STATE = 0x3b,
    AGX_DC_RING_PRESSURE_KICK = 0x3c,
};
#define AGX_DC_OP_ROLE_TABLE_LAST 0x3c  /* last opcode with a role in AGXK_CMD_TYPE_TO_FW_ROLE */
#define AGX_DC_OP_MAX 0x3f              /* table has 64 entries */

/* Device-control entry, 64 bytes: word 0 = opcode, bytes +4..+0x3f payload copied verbatim; payload
 * fields are packed and often start at +4 */
AGX_PACKED_BEGIN
typedef struct AGX_PACKED agx_devctl_entry {
    uint32_t opcode;
    uint8_t payload[60];
} agx_devctl_entry;
AGX_PACKED_END
_Static_assert(sizeof(agx_devctl_entry) == 64, "device-control entry is 64 bytes");

/* Shared ring header: read index (firmware-written on host->firmware rings) @+0x00, cfi @+0x10,
 * write index (host-written) @+0x20; indices are u8 values in u32 words
 *. The stride between the kext's 24 consecutive headers is not in the observation
 * (UNRESOLVED / initFirmwareData<kext address> would settle it). Each ring
 * here gets its own header allocation, so the padding after the write word is not load-bearing. */
AGX_PACKED_BEGIN
typedef struct AGX_PACKED agx_chan_record {
    uint32_t read;
    uint8_t pad0[0xc];
    uint32_t cfi;
    uint8_t pad1[0xc];
    uint32_t write;
    uint8_t pad2[0xc];
} agx_chan_record;
AGX_PACKED_END
_Static_assert(sizeof(agx_chan_record) == 0x30, "ring header covers read/cfi/write at 0x00/0x10/0x20");

struct agx_chan_ring {
    agx_chan_record *hdr;
    uint64_t hdr_pa;
    uint8_t *entries;
    uint64_t entries_pa;
    /* GPU VAs (== firmware VAs, observation:672 [PROVEN]) of the header and the entries; set only by agx_chan_init_fw, 0 for a ring
     * agx_chan_init allocated (not GPU-mapped) */
    uint64_t hdr_gpu, entries_gpu;
    /* 1 = allocated by agx_chan_init and freed by agx_chan_fini; 0 = bound into the fwinit tables (agx_chan_init_fw), whose
     * memory belongs to agx_fwinit_free */
    _Bool owned;
    size_t entries_bytes;
    uint32_t entry_size;      /* 24 or 64 */
    uint32_t role;            /* firmware role the kick word goes to: 0 GFX, 1 GFX1 */
    /* last entry pushed: the kick word is built from it */
    uint8_t last_slot;
    uint8_t last_type;
    uint32_t last_opcode;
};

struct agx_chans {
    struct agx_chan_ring ring[AGX_CHAN_RINGS];
    /* accel+0x662 bit 0: kick words must not be sent while clear */
    _Bool submission_enabled;
    /* transport of a kick word to the role object's mailbox endpoint: role slot +0x8a8 = sendAsyncNoteToFirmware
     * (the observed behaviour:214-216 [PROVEN slot names]), which sends on wire
     * endpoint 0x21, never 0x20 (same page :689, :754 [PROVEN code]). agx_chan_init installs agx_rtkit_send_kick; NULL (a caller cleared
     * it) makes agx_chan_kick return AGX_EUNRESOLVED. */
    agx_status (*send_kick)(agx_dev *dev, unsigned role, uint64_t word);
};

/* ---- the ring table inside the role-0 state block ----
 * Init qword 3 is the GPU VA of the 0x4c0-byte per-role state block (agx_fwinit table 1 entry 21); the firmware's ring
 * table lives INSIDE it at +0x1a0..+0x1c8, there is no separate table pointer ( [PROVEN armfw side,
 * INFERRED for armfw1], 22.6 closes the 17.4 conflict). The writer is host code, AGXFirmware::initFirmwareData
 * <kext address>, on every init (gap G-2 sec 1, sec 3.2 [PROVEN]; this corrects observation / D:2202-2208, whose
 * "writer not found" searched only the Arm variant). The six slots (G-2 sec 2 [PROVEN]; slot values are FW VA == GPU VA):
 *   +0x1a0 consumer = GPU VA of the role-0 devctl ring header +0x00 (read; the firmware advances it, +1 per entry)
 *   +0x1a8 cfi      = GPU VA of that header +0x10 (the firmware's fetch frontier; NOT a "producer", G-2 sec 4 item 2)
 *   +0x1b0 tail     = GPU VA of that header +0x20 (write; host-written, the submitted target)
 *   +0x1b8 records  = GPU VA of the devctl records (table 1 entry 22, 256 x 0x40)
 *   +0x1c0 event header  = GPU VA of table 2 entry 16 (0x30 B; read at +0x00 host-acked, write at +0x20 firmware-written)
 *   +0x1c8 event records = GPU VA of table 2 entry 20 (256 x 0x48, firmware-written)
 * The ring headers and record areas ARE the fwinit table entries; agx_chan_init_fw binds the rings to them and
 * agx_chan_ringtab_from_fw computes the six values from the same entries. The block's other fields that §24.3 gives values
 * for (first qword = the config pointer, :1848, the table-entry pointers, +0x3e0) are written by agx_fwinit_init_data.
 * The log, trace and statistics slots at state +0x1d0..+0x1f8 are the agx_chan_auxtab_* section below (AU1-2 review F-3).
 * The DataMaster descriptors at state +0x20..+0x19f are agx_chan_dm_desc_* below (VR 2 T-2 [PROVEN], closes U-12). Not covered
 * here: the U-1..U-5 items of G-2 sec 5 (publish-time index width, runtime class behind convertGPUVAToFWVA, later host writes to
 * read/cfi, resync trigger) which do not change the slot values. */
#define AGX_CHAN_RINGTAB_MAPPING_PROVEN 1 /* G-2 sec 1 */
#define AGX_CHAN_STATE_BLOCK_BYTES 0x4c0
#define AGX_CHAN_RINGTAB_CONSUMER_PTR 0x1a0
#define AGX_CHAN_RINGTAB_CFI_PTR 0x1a8
#define AGX_CHAN_RINGTAB_TAIL_PTR 0x1b0
#define AGX_CHAN_RINGTAB_CMD_BASE 0x1b8
#define AGX_CHAN_RINGTAB_EVENT_HDR 0x1c0
#define AGX_CHAN_RINGTAB_EVENT_BASE 0x1c8
#define AGX_CHAN_RINGTAB_QWORDS 6

/* fwinit table entries the rings live in (0-based, agx_fwinit.c tables) */
#define AGX_CHAN_T2_DEVCTL_HDR_ROLE0 12 /* cpu_slot 0xac0, 0x30 B  G-2 sec 2, 3.3 [PROVEN] */
#define AGX_CHAN_T1_DEVCTL_REC_ROLE0 22 /* cpu_slot 0xad0, 0x4000 B  G-2 sec 2, 3.3 [PROVEN] */
#define AGX_CHAN_T2_DEVCTL_HDR_ROLE1 35 /* cpu_slot 0xbf0  [INFERRED: same cpu_slot rule, G-2 3.1 / D:302; the role-1 header is *(this+0xbf0), G-2 3.2 :181-187 PROVEN] */
#define AGX_CHAN_T1_DEVCTL_REC_ROLE1 24 /* cpu_slot 0xc00  [INFERRED, same rule] */
#define AGX_CHAN_T2_EVENT_HDR 16        /* cpu_slot 0xae0, 0x30 B  G-2 sec 3.3 [PROVEN] */
#define AGX_CHAN_T2_EVENT_REC 20        /* cpu_slot 0xb00, 0x4800 B  G-2 sec 3.3 [PROVEN] */

struct agx_chan_ringtab {
    uint64_t consumer_ptr;
    uint64_t cfi_ptr;
    uint64_t tail_ptr;
    uint64_t cmd_base;
    uint64_t event_hdr;
    uint64_t event_base;
};

/* Store the six slots at +0x1a0..+0x1c8 of the CPU mapping of the state block; every other byte is untouched.
 * All six values are GPU VAs the caller has UAT-mapped (the fwinit tables are, step 2). AGX_EINVAL for a NULL block. */
agx_status agx_chan_ringtab_write(void *state_block, const struct agx_chan_ringtab *t);
/* The six slot values from the fwinit GPU VAs (G-2 sec 6). AGX_EINVAL: NULL, or fw not allocated (agx_fwinit_alloc not done). */
agx_status agx_chan_ringtab_from_fw(const struct agx_fwinit *fw, struct agx_chan_ringtab *t);

/* ---- the 12 DataMaster descriptors inside the role-0 state block (VR 2 T-2 [PROVEN], closes U-12 and T4 review I-1) ----
 * AGX initFirmwareData <kext address> stores, at state +0x20 + 0x20*i with i = 3k + j (k = 0..3; j = 0 TA, 1 3D,
 * 2 CL), four qwords for the DataMaster ring object {0x3a8, 0x448, 0x4e8}[j] + 0x28k (the ring AGX_CHAN_RING_DM(j, k)): the GPU VA
 * (== FW VA) of the header's read word (+0x00), cfi word (+0x10) and write word (+0x20), and of the 0x18-byte entries. They end at
 * +0x19f, directly below the devctl slots at +0x1a0. The firmware dereferences all twelve read and write pointers in its scheduler
 * pre-loop (FW FUN_7d9c, called at 0xfffffc000002975c) right after the ready word, so they must be in memory before the ASC starts.
 * Every init also does read := write, then cfi := write on all twelve rings (:160-180; agx_chan_dm_reset). The DataMaster rings stay
 * empty: agx_submit_dm is still AGX_EUNRESOLVED (U-4). */
#define AGX_CHAN_DM_DESC_BASE 0x20u   /* state block offset of descriptor 0 */
#define AGX_CHAN_DM_DESC_STRIDE 0x20u
#define AGX_CHAN_DM_DESC_COUNT 12u    /* i = 3k + j, ends at +0x19f */

struct agx_chan_dm_desc {
    uint64_t read_ptr;  /* +0x00 header + 0x00 */
    uint64_t cfi_ptr;   /* +0x08 header + 0x10 */
    uint64_t write_ptr; /* +0x10 header + 0x20 */
    uint64_t entries;   /* +0x18 the 0x18-byte entries */
};

/* The twelve descriptors from the rings agx_chan_init_fw bound (hdr_gpu, entries_gpu); d[3k + j] is the ring AGX_CHAN_RING_DM(j, k).
 * AGX_EINVAL: NULL, or a DataMaster ring with hdr_gpu == 0 or entries_gpu == 0 (not bound into the GPU-mapped tables); d is then untouched. */
agx_status agx_chan_dm_desc_from_chans(const struct agx_chans *chans, struct agx_chan_dm_desc d[AGX_CHAN_DM_DESC_COUNT]);
/* Store the 48 qwords at +0x20..+0x19f of the CPU mapping of the state block; every other byte is untouched. AGX_EINVAL: NULL. */
agx_status agx_chan_dm_desc_write(void *state_block, const struct agx_chan_dm_desc d[AGX_CHAN_DM_DESC_COUNT]);
/* read := write, then cfi := write, on the 12 DataMaster ring headers (CPU side; the write word is the reference and is not changed).
 * Rings without a header (closed) are skipped; NULL is a no-op. It may run only before agx_asc_start / while fw_live == 0: the firmware advances
 * the read index, and rewinding it under a running firmware is wrong (AU1-1 review L-b). */
void agx_chan_dm_reset(struct agx_chans *chans);

/* ---- log, trace and statistics ring slots at state +0x1d0..+0x1f8 (VR 2 T-3 [PROVEN], closes T4 review I-2) ----
 * AGX initFirmwareData <kext address> stores at state +0x1c0 + 8n the FW VAs of the GPU-out slots 0xb20, 0xb40, 0xb28, 0xb48,
 * 0xb30, 0xb50, 0xb38, 0xb58 = table 2 entries 16, 20, 17, 21, 18, 23, 19, 24. +0x1c0/+0x1c8 (entries 16, 20) are the event ring
 * (agx_chan_ringtab_write); these six are new: log headers (e17, 0x1b0 B), log records (e21, 0x28800 B), trace header (e18, 0x30 B), trace
 * records (e23, 0x9000 B), statistics header (e19, 0x30 B), statistics records (e24, 0x4800 B). */
#define AGX_CHAN_AUXTAB_BASE 0x1d0u
#define AGX_CHAN_AUXTAB_QWORDS 6u

struct agx_chan_auxtab {
    uint64_t log_hdr, log_rec, trace_hdr, trace_rec, stat_hdr, stat_rec;
};

/* The six values from the fwinit GPU VAs (table 2 entries 17, 21, 18, 23, 19, 24). AGX_EINVAL: NULL, or fw not allocated; *a is then untouched. */
agx_status agx_chan_auxtab_from_fw(const struct agx_fwinit *fw, struct agx_chan_auxtab *a);
/* Store the six qwords at +0x1d0..+0x1ff of the CPU mapping of the state block; every other byte is untouched. AGX_EINVAL: NULL. */
agx_status agx_chan_auxtab_write(void *state_block, const struct agx_chan_auxtab *a);
/* The same twelve slots for the role-1 state block (table 1 entry 23; fw->params.fw1_present), kext 363.3.1 AGXFirmware::initFirmwareData
 * kext [PROVEN]: the role-1 devctl ring object fw+0xbf0 (header = table 2 entry 35 at +0/+0x10/+0x20), its records
 * fw+0xc10 (table 1 entry 24), then the GPU-out slots 0xc58, 0xc78, 0xc60, 0xc80, 0xc68, 0xc88, 0xc70, 0xc90 = table 2 entries 26 (event
 * header), 30 (event records), 27, 31 (log), 28, 33 (trace), 29, 34 (statistics). Write them with agx_chan_ringtab_write /
 * agx_chan_auxtab_write into the role-1 state block. AGX_EINVAL: NULL, or fw not allocated. */
#define AGX_CHAN_T2_EVENT_HDR_ROLE1 26
#define AGX_CHAN_T2_EVENT_REC_ROLE1 30
agx_status agx_chan_ringtab_from_fw1(const struct agx_fwinit *fw, struct agx_chan_ringtab *t);
agx_status agx_chan_auxtab_from_fw1(const struct agx_fwinit *fw, struct agx_chan_auxtab *a);

/* Allocating variant: every ring gets its own coherent header and entries (owned = 1); not GPU-mapped, so they cannot be
 * the firmware's rings. Kept for host tests of the push/kick logic. */
agx_status agx_chan_init(agx_dev *dev, struct agx_chans *chans);
/* Bind every ring to its fwinit table entry (no allocation, owned = 0, hdr_gpu/entries_gpu set). Needs agx_fwinit_alloc done.
 * Zeroes *chans first (like agx_chan_init, so call it on a chans not holding owned rings) and installs agx_rtkit_send_kick.
 * DataMaster ring (type, k): object = {0x3a8, 0x448, 0x4e8}[type] + 0x28*k (D:302 [PROVEN]); its header is the table-2 entry whose
 * cpu_slot == obj + 8 and its records the table-1 entry whose cpu_slot == obj + 0x18 [INFERRED: G-2 3.1 accessor layout applied
 * to D:302]. Devctl role 0: table 2 entry 12 / table 1 entry 22 [PROVEN]; role 1: entries 35 / 24 [INFERRED]. The role-0 event
 * ring (table 2 entries 16/20) is not a host->firmware ring: it has no agx_chan_ring, its slot values come from
 * agx_chan_ringtab_from_fw and its CPU side is bound by agx_fwring_bind.
 * AGX_EINVAL: NULL or fw not allocated; AGX_EIO: a cpu_slot lookup found no table entry (chans is cleared again). */
agx_status agx_chan_init_fw(agx_dev *dev, struct agx_chans *chans, const struct agx_fwinit *fw);
/* fresh_boot: write := 0 on both devctl rings (AGX initFirmwareData :85); always: read := cfi := write on both (:181-187), so
 * the ring starts empty on every init (G-2 sec 3.2, 6 [PROVEN]). The DataMaster and event headers are not touched here
 * (the DataMaster read/cfi := write step is :160-175, the event header zeroing :113-115; fresh tables are already zero). */
void agx_chan_devctl_reset(struct agx_chans *chans, _Bool fresh_boot);
void agx_chan_fini(agx_dev *dev, struct agx_chans *chans);
/* ring is AGX_CHAN_RING_DM(type, k); AGX_EIO when the ring is full ((write+1) & 0xff == read) */
agx_status agx_chan_push_dm(struct agx_chans *chans, unsigned ring, const agx_dm_entry *e);
/* role from the opcode (AGXK_CMD_TYPE_TO_FW_ROLE); AGX_EUNRESOLVED for 0x3d..0x3f */
agx_status agx_chan_push_devctl(struct agx_chans *chans, const agx_devctl_entry *e);
int agx_chan_devctl_role(uint32_t opcode); /* 0 or 1 per AGXK_CMD_TYPE_TO_FW_ROLE, -1 = no role known (> 0x3c) */
agx_status agx_chan_kick(agx_dev *dev, unsigned ring);
/* AGX_OK when e can be consumed on sub-ring j: e->type == j, j < 3, e->channel != 0, n != 0 and e->stamp < n (n = channel header +0x60).
 * AGX_EINVAL otherwise. Pure; does not make agx_submit_dm usable (still AGX_EUNRESOLVED "dm-record").
 * VR S4 [PROVEN] FW 0xfffffc0000026cbc-0x26cf0, 0xfffffc000001385c-0x13990, 0xfffffc00000253c4-0x254ec. */
agx_status agx_dm_entry_check(const agx_dm_entry *e, unsigned j, uint32_t n);

/* ---- DataMaster channel state P and header H as the kext writes them (VR2 Q6 [PROVEN]: AGX resetChannelState kext code,
 * writeChannelCommandPointer kext code, AGXChannel::init kext code, allocFirmwareData kext code,
 * PI_300 configureDevice kext code; firmware FUN_1385c:19-75, FUN_12450:47-88) ----
 * The DataMaster entry's channel field (agx_dm_entry.channel) points at P, a 0x80-byte _AGFIChannelState element (stride 0x80). Words are u32
 * unless noted; every P byte not listed is 0.
 *   P+0x00 u64 FW VA of H            P+0x08 u64 FW VA of the cached record-pointer array (the firmware reads *(P+8))
 *   P+0x10 u64 creation parameter    P+0x18 0   P+0x1c last end (firmware writes)   P+0x20 0
 *   P+0x24 0xffffffff   P+0x28 4 (priority)   P+0x40 0xffffffff   P+0x44 pid   P+0x58 0   P+0x70 u64 parameter
 *   H+0x00 head (firmware)   +0x10 0   +0x20 0   +0x30 last applied end (firmware)   +0x40 host producer index   +0x50 0xffffffff   +0x60 N
 * N = 16 * min(X, 0x80), X per channel type UNRESOLVED (writer of the WorkQueue +0x54 field); the caller passes N. H and the array element size
 * is (V << 7) | 0x70. V = accel+0x12f00 if nonzero, else accel+0x6f8 = 0x50 [PROVEN] (allocFirmwareData.c:171-175); accel+0x12f00 has no writer in the
 * static analysis set (INFERRED 0), so V = 0x50 and the element size 0x2870 are INFERRED. What a record holds, the producer of the entry's end index (stamp < N) and the DM
 * sub-ring/channel a submit uses are UNRESOLVED (U-4): agx_submit_dm stays AGX_EUNRESOLVED "dm-record". These helpers write no hardware. */
#define AGX_CHAN_STATE_BYTES 0x80u
#define AGX_CHAN_HDR_N       0x60u   /* H offset of N */
#define AGX_CHAN_ELEM_V_G17X 0x50u   /* accel+0x6f8 [PROVEN], used when accel+0x12f00 is 0 [INFERRED]; element (V << 7) | 0x70 = 0x2870 [INFERRED] */
#define AGX_CHAN_ELEM_BYTES_G17X ((AGX_CHAN_ELEM_V_G17X << 7) | 0x70u)
#define AGX_CHAN_N_MAX       0x800u  /* 16 * 0x80 */
/* Writes P (all 0x80 bytes) and the seven H words as resetChannelState does; every other H byte is not touched (the allocation is expected zeroed).
 * AGX_EINVAL (nothing written): NULL, n == 0, n > AGX_CHAN_N_MAX, n * 8 > the element size, or hdr_fwva/array_fwva == 0. */
agx_status agx_chan_dm_state_init(void *p, void *h, uint64_t hdr_fwva, uint64_t array_fwva, uint64_t param10, uint64_t param70, uint32_t pid, uint32_t n);
/* One record pointer, as writeChannelCommandPointer. n is the host-private N the caller passed to agx_chan_dm_state_init (the kext's ch+0x54,
 * writeChannelCommandPointer.c:29); H+0x60 lives in firmware-visible memory and is only cross-checked. AGX_EINVAL (nothing written) for NULL,
 * rec_fwva == 0, n == 0, n * 8 > AGX_CHAN_ELEM_BYTES_G17X, H+0x60 != n, or H+0x40 >= n or H+0x00 >= n (the last two are driver policy, fail closed).
 * AGX_EAGAIN (nothing written) when full, (H+0x40 + 1) % n == H+0x00 (the kext spins; the driver never does). Otherwise array[slot] = rec_fwva,
 * dmb ish, H+0x40 = (slot + 1) % n. The caller serialises pushes on one channel (single producer; AU2-6 review L-1). */
agx_status agx_chan_dm_push(void *h, uint64_t *array, uint32_t n, uint64_t rec_fwva);
/* Firmware cache-op size of a record type, the first size loaded in each target of the FUN_12450 jump table (table 0xfffffc0000013810, 19 entries
 * relative to 0xfffffc00000124ec, br x16 at 0xfffffc00000124f4 [PROVEN]; static analysis FUN_12450.c:127-155, :165, :179, :193, :684, :705):
 * 0: 0x9a0  1: 0x2240  2: 0x9e0  3: 0x1040  4: 0x48  5: 0x18  7: 0x60  9: 0x88  0xc: 0x18  0xe: 0x18  0xf: 0x88  0x10: 0x18  0x12: 0x48.
 * 0 for 6 (fatal path 0xfffffc00000137b0, PMRebuild must not be received) and for 8, 0xa, 0xb, 0xd, 0x11 and every type > 0x12 (fatal path 0x137cc,
 * "Invalid command type"). */
uint32_t agx_chan_dm_record_bytes(uint32_t type);

/* ---- Type-4 barrier record (VR3 Q5 [PROVEN]: AGX setupBarrierCommand <kext address>-0xb50ce8, getStampOffset = slot << 2 (IOGPUFamily
 * kext code), accel+0x588 source bytes 0 at <kext address>; firmware case 4 0xfffffc00000126c4-0x12770, 0x12ad8-0x12af8, 0x1361c-0x1362c,
 * FUN_1f6f8 0x1f708-0x1f710). Record (little endian): +0x00 u32 4; +0x04 u64 stamp-word FW VA = stamp base + 4 * slot;
 * (+0x04..+0x0b is one u64: kext `stur x9,[x24,#0x4]` <kext address>, firmware `ldur x9,[x19,#0x4]` 0xfffffc00000126d4 [PROVEN]; recon-unk-Q5-r3.md:27
 * and the plan's "+0x08..+0x0b not written" are wrong; stamp base = vt+0x158 result of the kAGXHostMemoryTimestamp resource + u32 accel+0x588 (= 0 [PROVEN]);
 * that it is the FW VA of the stamp page is INFERRED, and the producer of the record memory is UNRESOLVED (VR3 Q5));
 * +0x0c u64 KSM timestamp;
 * +0x14 u32 queue id; +0x18 u32 value; +0x24 u32 slot; +0x28 u32 X; +0x2c u64 parameter; +0x34 u32 1; +0x3c u32 0; +0x40 u32 0. Bytes
 * +0x1c..+0x23, +0x38..+0x3b, +0x44..+0x47 are not written by the kext; the driver writes 0 there (driver policy, INFERRED harmless: case 4 does not
 * read them). The 0x48 size is the firmware cache-op size of type 4 (agx_chan_dm_record_bytes). Pure: no hardware, no kick. agx_submit_dm stays
 * AGX_EUNRESOLVED "dm-record" (U-4c): on the G17X (SKSM channel classes) the KSM kick-queue entries, the DataMaster entry, its end index and the
 * sub-ring are UNRESOLVED (Q-AG5-1, Q-AG5-2, Q-AG3-2). */
#define AGX_CHAN_REC_BARRIER   4u
#define AGX_CHAN_BARRIER_BYTES 0x48u
struct agx_chan_barrier_in { uint64_t stamp_base_fwva, ksm_ts, param; uint32_t queue_id, value, slot, x; };
/* AGX_EINVAL (nothing written): NULL in or rec, stamp_base_fwva == 0, or slot >= 0x20000000 (as u32). For 0x20000000..0xdfffffff the kext traps
 * because 4 * (int32)slot does not fit an int32 (setupBarrierCommand <kext address>-0xb50bf8 [PROVEN]); for 0xe0000000..0xffffffff (negative
 * int32) the kext does not trap and would write base + (uint32_t)(slot << 2) (<kext address> [PROVEN]), but the driver refuses them as policy
 * (fail-closed: the firmware uses +0x24 as an unbounded C index). slot is not checked against numStamps (UNRESOLVED, same question as
 * agx_fwring.h:49-50): a future caller must bound slot against numStamps before any record reaches a ring. Otherwise writes all 0x48 bytes of rec. */
agx_status agx_chan_barrier_build(const struct agx_chan_barrier_in *in, void *rec);

/* ---- G17X SKSM kick queues (VR4 Q5 [PROVEN], design round-4 A.5; recon-unk-Q5-r4.md sections 1-3). Pure builders: no call site, no hardware access,
 * agx_submit_dm stays AGX_EUNRESOLVED "dm-record". Which records a submit sends, the mode bit (accel+0x11669), the writers of K+0x1c and K+0x20, the
 * encoder's return value (the record-0xe value) and the producer-count carrier (PIO 0x21168 + 8q) are UNRESOLVED (Q-AG5-4, Q-AG5-5): x, dm, the mode
 * decision and the 0xe value are inputs here, never defaults.
 * K = the kext's AGXKSMKickQueue object: K+0xc = q (queue id), K+0x1c = x, K+0x20 = dm (DataMaster), K+0x44 = inflight, K+0x48 = prod,
 * K+0x80 = k80 (queue address in the doorbell word and in record 0xf +0x08), K+0x88 = k88 (FW VA of the queue, record 0xf +0x10). */
#define AGX_KSM_ENTRY_BYTES 0x200u   /* K+0x14 = accel+0x11644 = 0x200 [PROVEN] */
#define AGX_KSM_N           0x100u   /* K+0x10 = accel+0x11648 = 0x100, kext __TEXT file 0x4998 `0001000000020000` [PROVEN] */
#define AGX_KSM_NQ          128u     /* queues 0..127 (createKSMKickQueues, key walk vendor function q 0..127) [PROVEN] */
/* configureHardware (kext code) [PROVEN]: word A at accel+0x348 + 0x4090, word B at + 0x4098 (0x4000 / 0x4008 + 9 * 0x10, bytes
 * `0040000008400000` at kext __TEXT file 0x49a8, accel+0x11638 = 0x10); kick "pulse" (INFERRED, recon-unk-Q5-r4 2.3; not PROVEN as a pulse): the kext clears bit (q & 63) in word q >> 6 of PIO 0x21078/0x21080 only if K+0xa8 bit 0
 * is set, i.e. after an earlier configureHardware of that queue (kext code; K+0xa8 := 0, then := 1 after the set), then sets it in
 * 0x21068/0x21070. The clear (0x21078/0x21080) and the set (0x21068/0x21070) of the kick vector are each bracketed by the lock pair (vt+0x58 / vt+0x50
 * of accel+0x598+0x210) when accel+0x6b3 bit 4 is set (kext code, kext code); the word A / word B stores (+0x4090/+0x4098) are
 * bracketed by that pair when bit 3 is set (kext code, recon-unk-Q5-r4 2.3 row (c)) [PROVEN, kext asm]. On the bit-3 path the kext re-reads
 * K+0xa8 bit 0 after the unlock and skips the set and K+0xa8 := 1 if it is set (kext code-5b8) [PROVEN]. That the first configure of a queue
 * does not clear is INFERRED (initial K+0xa8 = 0 not shown). The offsets are constants for the future caller; this module issues no MMIO. */
#define AGX_KSM_DOORBELL_A_OFF   0x4090u
#define AGX_KSM_DOORBELL_B_OFF   0x4098u
#define AGX_KSM_PIO_KICK_SET     0x21068u   /* 0x21068 (queues 0..63), 0x21070 (64..127) */
#define AGX_KSM_PIO_KICK_CLEAR   0x21078u   /* 0x21078, 0x21080 */
#define AGX_KSM_REC_CFG          0xfu       /* record 0xf, 0x88 bytes (agx_chan_dm_record_bytes) */
#define AGX_KSM_REC_COUNT        0xeu       /* record 0xe, 0x18 bytes */
struct agx_ksm_q { uint32_t q, x, dm; uint64_t prod; uint32_t inflight; uint64_t k80, k88; };
struct agx_ksm_kick_in { uint64_t rec_fwva, chan_p_fwva; uint32_t mcache_count, m8; uint64_t m0; bool sig_flag, flag61, flag63; };
/* encodeKickEntry (kext code, asm 0xbbb9e0-0xbbba2c) [PROVEN]. Slot (0x200 bytes, the caller passes K+0x78 + (prod & 0xff) * 0x200): zeroed, then
 * word 0 = sig_flag << 1 | (prod & (2^40 - 1)) << 2 | (q & 0x7f) << 42 | (mcache_count != 0) << 58 | (x & 3) << 59 | flag61 << 61 | flag63 << 63;
 * word 1 (+0x08, only when mcache_count != 0) = (m8 & 0x3f) | ((m0 >> 5) & (2^38 - 1)) << 6 | ((mcache_count - 1) & 0x3f) << 54; +0x10 = rec_fwva;
 * +0x18 = chan_p_fwva. The dependency part (+0x20 mask/QOS, +0x28 + 8i parents, +0x128..+0x16f, +0x178, +0x180) is out of scope and stays 0.
 * Then advance as the kext (fn:94-107): idx = (prod & 0xff) + 1, at AGX_KSM_N idx = 0 and the wrap counter (bits 8..39) += 0x100; inflight += 1.
 * AGX_EINVAL (nothing written, k unchanged): NULL, q > 127, x > 3, prod bits 40..63 set, rec_fwva == 0. Driver policy beyond the kext (Rulings
 * task-AU4-5-impl): mcache_count > 64 (the kext masks (c - 1) & 0x3f, so 65 would alias 1; domain not PROVEN), inflight > AGX_KSM_N, and a wrap that
 * would carry the counter into bit 40. AGX_EAGAIN (nothing written): inflight == AGX_KSM_N (the kext panics "KSM Queue %u : Added kicks when queue is
 * FULL"). The kext's dmb (2,3) between the entry stores and the K+0x48 store is not issued here: nothing in the firmware reads K+0x48 (recon-unk-Q5-r4
 * 2.2), the future caller orders the doorbell after the slot. The builder is an unsynchronised read-modify-write of k->inflight and k->prod: the caller
 * serialises it with every inflight update (the kext uses LOAcquire/LORelease on K+0x44 and completion paths decrement it from other contexts). */
agx_status agx_ksm_kick_encode(struct agx_ksm_q *k, const struct agx_ksm_kick_in *in, void *slot);
/* configureHardware words (kext code) [PROVEN]: A = (u64)q << 44 | 0x20080000021008;
 * B = (((u64)dm << 60) + (1ull << 60)) | (k80 & 0x7ffffffffe0) | (u64)(((4 - x) * 3 + 0x3fe) & 0x3ff) << 54 (x = 0..3 gives 10, 7, 4, 1 at bits 54..57).
 * AGX_EINVAL (outputs untouched): NULL, dm > 2 (the kext panics "Invalid DataMaster %u"), x > 3 (driver policy, the kext masks & 3 elsewhere), q > 127 and
 * a k80 whose doorbell field (k80 & 0x7ffffffffe0) is 0, which includes k80 == 0 (driver policy, AU4-5 review L-2; the kext only masks). */
agx_status agx_ksm_doorbell_words(const struct agx_ksm_q *k, uint64_t *word_a, uint64_t *word_b);
/* Record 0xf, initKSMKickQueueConfigUpdateCommand (kext code), 0x88 bytes [PROVEN]: +0x00 u64 0xf; +0x08 k80; +0x10 k88; +0x18 u16 q;
 * +0x1a u32 in_191 & 1; +0x1e u32 x; +0x22 u32 v190; +0x26 u32 0; +0x2a u64 0; +0x32 u32 v154; +0x36 u64 0; +0x3e u64 ~0; +0x46 u32 ~0; +0x4a, +0x52,
 * +0x5a u64 0; +0x62 u32 in_190 & 1; +0x66 u32 v1e0; +0x6a u32 0; +0x6e u64 0; +0x76 u64 ~0; +0x7e u64 ~0; +0x86..+0x87 are not written by the kext, the driver
 * writes 0 (policy). Firmware consumer vendor function case 0xf (:194-233): B94C0[q] = +0x10, B94C8[q] = +0x08, B94D4 = (4 - x) * 3 - 2 from +0x1e.
 * AGX_EINVAL (nothing written): NULL, q > 127, x > 3, k80 == 0 or k88 == 0 (driver policy). v190, v154, v1e0, in_190/in_191 are caller inputs (UNRESOLVED
 * sources: vt+0x190, this+0x154, this+0x1e0, this+0x190/0x191 of the command). */
agx_status agx_ksm_cfg_record(const struct agx_ksm_q *k, uint32_t in_191, uint32_t v190, uint32_t v154, uint32_t in_190, uint32_t v1e0, void *rec88);
/* Record 0xe, submitSharedEventSignal (kext code), 0x18 bytes [PROVEN]: +0x00 u32 0xe; +0x04 u16 q; +0x06 u16 count; +0x08 u8 x; +0x09 u64
 * value (the encoder's return value, UNRESOLVED, an input); +0x11 u32 v190; +0x15..+0x17 0 (policy). Firmware case 0xe (:179-192): PIO 0x103a8 = q,
 * PIO 0x21018 = count. AGX_EINVAL (nothing written): NULL, q > 127, x > 3 (driver policy). */
agx_status agx_ksm_count_record(uint16_t q, uint16_t count, uint8_t x, uint64_t value, uint32_t v190, void *rec18);

/* ---- G17X minimal job path: NOP record, NOP kick entry, addKicks and the KSM resource set (WORK-SUBMISSION-RE.md 2026-11-17, kext 363.3.1 +
 * firmware RTKit 3514.60.8; written from static RE, since run on hardware through the EL2 monitor: compute kernels and the render TA/3D kicks through this kick-queue path pass byte-exact (gpudb #1408, #1416, #1458)). A job is a 0x200-byte entry in a per-queue kick queue kicked by MMIO,
 * not a channel record; the DataMaster ring carries only housekeeping records (0xf here). ---- */
#define AGX_KSM_REC_NOP     0x11u   /* AGFIChannelCommandNop; legal only behind a kick entry, never in the channel ring */
#define AGX_KSM_NOP_BYTES   0x28u   /* firmware cache-op size F:0xfffffc000000bfd8 */
/* AGXChannel::submitNop kext [PROVEN]: +0 u32 0x11; +4 u64 stamp word A FW VA; +0xc u64 stamp word B FW VA; +0x14 u32 value;
 * +0x18 u32 stamp index (== queue id); +0x1c u32 channel+0x38 (meaning UNKNOWN, caller input); +0x20 u32 1; +0x24 not written (0 here). The
 * firmware reads +0, +4, +0x14, +0x18: *(u32 *)(+4) = +0x14, then a type-1 event with bit +0x18. AGX_EINVAL (nothing written): NULL,
 * stamp_a == 0, index >= AGX_KSM_NQ. */
agx_status agx_ksm_nop_record(uint64_t stamp_a, uint64_t stamp_b, uint32_t value, uint32_t index, uint32_t chan38, void *rec28);
/* KSMKickQueue::encodeNOPKickEntry kext + dependency part kext [PROVEN]: the 0x200-byte slot (TS & 0xff of the
 * queue buffer) zeroed, then +0x00 = 2 | TS << 2 | (q & 0x7f) << 42 | (x & 3) << 59; +0x10 record FW VA; +0x18 channel state P FW VA; +0x20 = 1
 * (one parent); +0x28 = prev_ts | (q & 0x7f) << 40; +0x180 = 1 (dependency type 1). The +0x128..+0x147 event mask is 0 for a NOP. prev_ts of a
 * queue's first entry = initial TS - 1 = 0 is INFERRED. AGX_EINVAL (nothing written): NULL, q >= 128, x > 3, rec_fwva == 0, ts or prev_ts not
 * below 2^40 (policy: the fields would overlap q). Pure: the caller advances its TS. */
agx_status agx_ksm_nop_kick(uint64_t ts, uint64_t prev_ts, uint32_t q, uint32_t x, uint64_t rec_fwva, uint64_t p_fwva, void *slot200);
/* addKicks kext [PROVEN]: [AGX_KSM_DOORBELL_A_OFF] = (u64)q << 44 | 0x20080000021018, then [AGX_KSM_DOORBELL_B_OFF] = count (a
 * u32 store); once per new TS with count 1, before the ring entry (AGXFirmware::submitCLChannel kext). AGX_EINVAL: NULL,
 * q >= 128, count == 0. */
agx_status agx_ksm_addkicks_words(uint32_t q, uint32_t count, uint64_t *word_a, uint32_t *word_b);
/* mode-1 wake-up kick sent after every submit (AGXAccelerator::submitCLChannel kext [PROVEN]) */
#define AGX_KICK_KSM_WAKE 0x0083000000000010ULL

/* The KSM resources one queue needs, all from agx_alloc_coherent (zeroed), each with a firmware VA in slot 2 (agx_mm_map band FW9, class
 * SHARED_RW: the class is a GUESS, the kext's FW mapping option 0x800000084 is not decoded). The completion queues and the kick queue also get
 * a GPU VA "in the kernel GPU-task context": the kext maps them with option 0x600000085 through IOGPU::getGPUTask(); the context, VA range and
 * class are UNKNOWN, so this driver GUESSES UAT ctx 0 bank 0, band SEGMENT (agx_mm_map, class SHARED_RW). Settle on hardware.
 * Record page layout (driver placement, firmware reads all of it through the FW VA): P (channel state, 0x80) at +0, H (header) at +0x80, the
 * record-pointer array (AGX_KSM_CHAN_N entries) at +0x100, record 0xf at +0x200, the NOP record at +0x300. Stamp page: word A of index i at
 * +4i, word B (not read by the firmware) at +0x2000 + 4i. */
enum { AGX_KSM_B_CQ0, AGX_KSM_B_QUEUE = AGX_FWINIT_KSM_CQS, AGX_KSM_B_SHARED, AGX_KSM_B_STAMP, AGX_KSM_B_REC, AGX_KSM_B_QOS, AGX_KSM_B_CL, AGX_KSM_B_CTX, AGX_KSM_B_HWM, AGX_KSM_B_CS, AGX_KSM_B_UMA, AGX_KSM_B_UMAL, AGX_KSM_B_UMAB, AGX_KSM_B_OUT, AGX_KSM_B_SCR, AGX_KSM_B_ABI, AGX_KSM_B_Z58, AGX_KSM_B_HEAP, AGX_KSM_B_BIG, AGX_KSM_B_PBD, AGX_KSM_BUFS };
/* AGX_KSM_B_SCR: 64 KiB zero scratch at the macOS user VA 0x100000e0000 (capture: the pool page of user word 0xb, 0xc000 bytes, all zero after the kernel). The store kernel's
 * state block holds an absolute pointer into it (m3c16: fault VA 0x100000e1b00); GPU_RW. */
#define AGX_KSM_SCR_VA 0x100000e0000ull
#define AGX_KSM_SCR_BYTES 0x10000u
/* AGX_KSM_B_OUT: the buffer the store kernel writes, at the macOS user VA 0x10000030000 (the macOS capture's out buffer; the state block reaches it only through the pointer-table slot, so any VA works), GPU_RW. */
#define AGX_KSM_OUT_VA 0x10000030000ull
/* AGX_KSM_B_BIG: the 4 MiB output of the benchmark replays (c_bench_alu / c_bench_int at the macOS grid: 1M threads x 4 bytes), mapped at AGX_KSM_B_OUT.gpu + AGX_KSM_BIG_OFF so the
 * replay relocations (out_gpu + offset) reach it with an offset >= AGX_KSM_BIG_OFF; the host pointer is agx_rp2_set_big() (fill and check of sparse entries). */
#define AGX_KSM_BIG_BYTES 0x400000u
#define AGX_KSM_BIG_OFF 0x1000000u
#define AGX_KSM_OUT_BYTES 0x20000u /* the whole macOS resource (out word, descriptor sub-buffers at +0x1000.., see agx_store_mirror.h) */
/* Mirror of the other macOS user-VA resources of the store capture (M3C-18; the replayed block holds macOS absolute pointers that must resolve to the right contents):
 * AGX_KSM_B_ABI 0x10000018000 64 KiB (driver table, first 0x250 bytes nonzero), AGX_KSM_B_Z58 0x10000058000 128 KiB (all zero; descriptors at 0x10000031000.. point to it),
 * AGX_KSM_B_HEAP 0x10000000000 64 KiB shader heap page (USC helper programs at +0x200..+0x800 incl. the macOS store shader at +0x6c0; rest zero). All GPU_RW. */
#define AGX_KSM_ABI_VA 0x10000018000ull
#define AGX_KSM_ABI_BYTES 0x10000u
#define AGX_KSM_Z58_VA 0x10000058000ull
#define AGX_KSM_Z58_BYTES 0x20000u
#define AGX_KSM_HEAP_VA 0x10000000000ull
#define AGX_KSM_HEAP_BYTES 0x10000u
/* user pool 0x100000e0000: the macOS driver keeps the buffer-pointer table at pool+0x1ba0 (qword 0 = out VA); user words 0xe..0x11 (slots) at +0x1b80..+0x1b98 */
#define AGX_KSM_SCR_TABLE 0x1ba0u
/* Own layout (gen_layout, M3C-19): the same buffers at VAs we choose, inside the macOS user window 0x10000000000.. (bit 40 set: the pair encoder needs a bit >= 39, and
 * every VA the hardware fetched successfully so far was in that window). Table 64 KiB, pool page 64 KiB with the pointer-table slot at
 * +0x40 (macOS: +0x1ba0), out 128 KiB, zero 128 KiB, heap 64 KiB (unused, mapped so the buffer set is the same). */
#define AGX_KSM_GEN_BASE 0x10040000000ull
#define AGX_KSM_GEN_ABI_VA (AGX_KSM_GEN_BASE + 0x00000)
#define AGX_KSM_GEN_SCR_VA (AGX_KSM_GEN_BASE + 0x10000)
#define AGX_KSM_GEN_OUT_VA (AGX_KSM_GEN_BASE + 0x20000)
#define AGX_KSM_GEN_Z58_VA (AGX_KSM_GEN_BASE + 0x40000)
#define AGX_KSM_GEN_HEAP_VA (AGX_KSM_GEN_BASE + 0x60000)
#define AGX_KSM_GEN_SCR_TABLE 0x40u
/* Own layout with the driver's VA allocator (gen_valloc, M3C-WIN2): the same five buffers, but each takes the next free range of a window of the macOS user VA space instead
 * of its AGX_KSM_GEN_* constant. A bump cursor starts at AGX_KSM_VAWIN_BASE and walks up in buffer order (OUT, SCR, ABI, Z58, HEAP); every range is AGX_KSM_VA_ALIGN aligned
 * and followed by an AGX_KSM_VA_GUARD gap that stays unmapped (a stray access past a buffer faults instead of landing in its neighbour). Nothing else knows the VAs: the
 * state block's two pairs, the pointer-table slot, the descriptors and the check take them from struct agx_ksm_buf.gpu. The window is bit 40 (the pair encoder needs a bit
 * >= 39 in the high half and every VA the hardware fetched successfully so far was in that window); AGX_KSM_VAWIN_BYTES is one UAT leaf table (32 MiB). */
#define AGX_KSM_VAWIN_BASE  AGX_KSM_GEN_BASE
#define AGX_KSM_VAWIN_BYTES 0x2000000ull
#define AGX_KSM_VA_ALIGN    0x10000ull
#define AGX_KSM_VA_GUARD    0x10000ull
/* AGX_KSM_B_UMA: the UMA page-pool descriptor table (AGXAccelerator::allocUMAPagePoolDescriptorTable kext via createHardwareMappings
 * kext: size (page + 0x3fff) & -page = 0x4000 = 256 entries of 0x40 bytes; kernel GPU task, option 0x600000087; FW mapping option
 * 0x800000084). Its GPU VA goes into state block +0x2e8 (role 0 and role 1) and its FW VA into role 0's +0x2f0 (kext); GFX1 writes
 * GPU VA & 0x7ffffffffc0 to register 0x14000 and 0x1f to 0x14010 (F1:0x9c7c:1485-1514), role 0 reads/writes entries through DAT_a3b0 = state+0x2f0 and
 * flushes the hardware's descriptor cache of a slot with PIO 0x14008 = slot << 8 | 1 (F0:0x1d184, 0x1de14). AGX_KSM_B_UMAL: the two pool list pages one
 * entry points at (page list and free list, two AGX_UAT_PAGE pages); all zero = an empty pool. Both GPU views in range 6 class GPU_RW. */
/* AGX_KSM_B_PBD: the parameter-buffer (tiler heap) descriptor table, "PBDescriptorTable" (ta-zero-report.md). AGXAccelerator::allocPBDescriptor kext via
 * createHardwareMappings kext (vt+0xf50, size (page + 0xfff) & -page = one 16 KiB page; GPU-task mapping option 0x600000087, FW mapping 0x800000084).
 * initFirmwareData kext puts its GPU VA into state block +0x2d8 (both roles) and its FW VA into role 0's +0x2e0; GFX1 writes
 * +0x2d8 & 0x7ffffffffff to register 0x10218 at power-up (F1:0x9c7c:1147-1170), role 0 reads/writes entries through a vendor constant = +0x2e0 (F0:0x1fc94, 0x2098c, 0x20dc4).
 * One 16-byte entry per hardware-buffer ID (TA reg 0x1c830): halLoadPBDesc kext (agx_rnd_pbd_entry). Without it register 0x10218 is 0 and the tiling
 * engine reads its descriptor at VA 0 (render-2: Page Invalid, requestor 0x6 TE0, va 0x0). Build flag AGX_PBD_TABLE=0 leaves the buffer out (old state block). */
#ifndef AGX_PBD_TABLE
#define AGX_PBD_TABLE 1
#endif
#define AGX_PBD_TABLE_BYTES 0x4000u
/* AGX_KSM_B_CS: one page, the compute control stream of a run job (user word 0 = register 0x1a420), GPU view in range 6 (context 0's tables; a user context
 * that shares them, agx_uat_attach(ctx), sees it too: the IOUAT TTBAT pair is the same format for every id, the analysis notes). */
/* AGX_KSM_B_CTX: the CL channel context buffer (section F: [0,S) chan+0x180, [S,2S) chan+0x178, then N*0x800 chan+0x188, then 0x400 chan+0x190);
 * AGX_KSM_B_HWM: the HW-metrics buffer. Both GPU views in range 6 class GPU_RW (needs gpu_r6), no job reads them yet. */
/* readChipInfo (the analysis notes): w2 = [GFX+0xd04010]; N = accel+0x4dc = ((w2>>16)&0xf) * ((w2>>8)&0xff), X = accel+0x4f4 = w2 & 0xff, M = accel+0x4a8 = N*X.
 * agx_ksm_alloc computes them from the register when the inputs are 0; the M5 Pro (w2 0x0011020a) gives 2/10/20. Defaults when the register reads 0: */
/* GUESSES for the empty UMA pool (agx_uma_state_empty): accel+0x190 (blk) and accel+0x170 >> 12 (list B size in 4 KiB pages) are not settled; blk = the block size
 * constant of generation 0x1a, halGetUMABlockSize 0x1000000 (kext[2]) in 16 KiB pages */
#define AGX_KSM_UMA_BLK 0x400u
#define AGX_KSM_UMA_LISTB_PAGES 4u
/* The filled pool (9-answer.md section 2): one block of halGetUMABlockSize = 0x400000 bytes for this chip (kext[0]) in AGX_KSM_B_UMAB; the page list
 * (AGX_KSM_B_UMAL first 8 KiB, one qword = GPU VA per 4 KiB page, 1024 entries) and the block list (AGX_KSM_B_UMAL + AGX_UAT_PAGE, one qword = block GPU VA) are
 * filled the way AGXUSCPrivMemFList::prepareBufferResources kext does before the first job. */
#define AGX_KSM_UMA_BLOCK_BYTES 0x400000u
/* mem-pagelist-report.md: build flag AGX_UMA_BLOCKS = blocks in the filled pool (1..8, default 4 since ta-zero-report.md; 1 = the old single block). The page list (one qword per 4 KiB page) takes
 * AGX_KSM_UMAL_LIST_BYTES at the start of AGX_KSM_B_UMAL, the block list (one qword per block) the page after it. The EL2 pool grows by the extra blocks (agx_fwboot_hw.c). */
#ifdef AGX_UMA_BLOCKS
#define AGX_KSM_UMA_BLOCKS ((uint32_t)(AGX_UMA_BLOCKS))
#else
#define AGX_KSM_UMA_BLOCKS 32u /* default 32 since uma-ring-default-report.md (the Makefile passes it too); uma-pool-hw-report.md: 1 block hangs kern 241/244/245, 2..8 blocks pass (11 runs, 112 jobs with 4 and 8); AGX_UMA_BLOCKS=1 restores the old pool */
#endif
#if !defined(__cplusplus) && defined(AGX_UMA_BLOCKS)
_Static_assert(AGX_UMA_BLOCKS >= 1 && AGX_UMA_BLOCKS <= 32, "AGX_UMA_BLOCKS 1..32");
#endif
/* the analysis notes (not published) (gate 25): a ray-tracing job asks for far more USC private memory than a plain one. Its UMA descriptor (compute user[0x2a..0x32], AGXUMADescRec) has
 * word 6 = 0x400000327 and word 7 = 0x40740000000e: AGXUSCPrivMemPoolUMA::getRequiredRTSize kext = u32 at +0x3c << 12 = 0x4074 pages (64.45 MiB) = 20 cores *
 * (0x327 + 4 + 0xe) pages, and the minimum pool word 0 = 0x5128000 = the plain 0x10b4000 + 0x4074000 (capture scenes3/r_rt, 2nd compute segment). The kext grows the pool to that
 * before the kick (prepareLocked kext); a pool of 4 blocks cannot back it. AGX_UMA_BLOCKS up to 32 (128 MiB = the job's ideal size 0x7b08000 rounded up).
 * AGX_UMA_RING=1: the page list is the ring macOS gives the hardware: populateInitialFirmwareState kext puts the ring capacity AGXUSCPrivMemFList+0x78 =
 * pool+0x190 = the entries of the page list sized for the pool's MAXIMUM (computeAndSetUMAPoolVariables kext) into state +0x1c, and pages % capacity into +0x24
 * (the tail). The trunk put the block size (0x400 pages) there, so the hardware's cursor wrapped at 0x400 whatever the pool size (uma-pool-hw-report.md section 3): only the
 * first 4 MiB of the pool were ever handed out. With 1 the capacity is twice the pool (entries past the pool's pages are zero until the hardware returns pages there). */
#ifndef AGX_UMA_RING
#define AGX_UMA_RING 1 /* default since uma-ring-default-report.md; -DAGX_UMA_RING=0 = the old 0x400-entry form */
#endif
#define AGX_KSM_UMA_PAGES (AGX_KSM_UMA_BLOCKS * (AGX_KSM_UMA_BLOCK_BYTES >> 12))
#define AGX_KSM_UMA_RING_ENTRIES ((AGX_UMA_RING) ? 2u * AGX_KSM_UMA_PAGES : AGX_KSM_UMA_PAGES)
#define AGX_KSM_UMAL_LIST_BYTES ((AGX_KSM_UMA_RING_ENTRIES * 8u + AGX_UAT_PAGE - 1) & ~(uint32_t)(AGX_UAT_PAGE - 1))
/* A pool of more than 8 blocks would run into AGX_RND_R6_BASE (64 MiB into range 6), so its GPU view sits 1 GiB into range 6 (kext gart range 6 = [0x7200000000, +0x2000000000)) */
#define AGX_KSM_UMAB_FAR_VA (AGX_KSM_GPU_R6_BASE + 0x40000000ull)
#define AGX_KSM_CL_N_DEFAULT 2u
#define AGX_KSM_CL_X_DEFAULT 10u
#define AGX_KSM_CL_M_DEFAULT 20u
#define AGX_GFX_CORE_CFG 0xd04010u
/* AGX_KSM_B_QOS: one zero page for the 0x2850 block's +0x27d8 (the kext's AGXQOSManager buffer, agx_fwinit.h qos_fwva) */
#define AGX_KSM_CQ_BYTES     0x20000u /* allocKSMCompletionQueues kext: 0x800 x 0x40 */
#define AGX_KSM_QUEUE_BYTES  0x20000u /* (0x100 + 0x200 * 0x100 - 1) & ~0xff */
#define AGX_KSM_SHARED_BYTES 0x2000u  /* fKSMKickQueueSharedState, 0x40 per queue */
#define AGX_KSM_PG_P     0x000u
#define AGX_KSM_PG_H     0x080u
#define AGX_KSM_PG_ARRAY 0x100u
#define AGX_KSM_PG_CFG   0x200u
#define AGX_KSM_PG_NOP   0x300u
#define AGX_KSM_STAMP_B  0x2000u
/* AGX_KSM_B_CL, one page for the type-3 (CL) record and what its completion needs (the analysis notes): */
#define AGX_KSM_CL_REC      0x0000u /* AGFIChannelCommandCL, 0x1040 bytes */
#define AGX_KSM_CL_NOTIFIER 0x1100u /* command-buffer stage notifier, 0x100-byte slot (200 bytes used) */
#define AGX_KSM_CL_THRESH   0x1200u /* its u32 threshold word (submitted kicks) */
#define AGX_KSM_CL_TSQ      0x1240u /* _AGFITimeStampQueue: +0 u64 0, +8 u64 own FW VA, +0x10 u32 update mode, +0x14 u32 fault count */
#define AGX_KSM_REC_CL      3u
#define AGX_KSM_CL_BYTES    0x1040u
#define AGX_KSM_CHAN_N   16u      /* N of the channel header: 16 * min(X, 0x80) with X UNRESOLVED; 16 is the smallest legal value (GUESS) */
#define AGX_MM_OWNER_KSM 3u
#define AGX_KSM_CS_USER_VA 0x10000080000ull /* capture: state VA 0x10000090000, shader 0x100000006c0, slot pool 0x100000e0000 */
#define AGX_KSM_GPU_R6_BASE 0x7200000000ull /* kext gart range 6 [PROVEN gart_ranges <kext address>]; placement inside it is ours */
struct agx_ksm_buf { void *va; uint64_t pa, fwva, gpu; size_t bytes; };
struct agx_ksm {
    struct agx_ksm_buf b[AGX_KSM_BUFS]; /* va/fwva/gpu nonzero = allocated/mapped; agx_ksm_free undoes exactly those */
    /* input, kept by agx_ksm_alloc: map the GPU-side view of the kick and completion queues the way the kext does (static pass
     * 2026-11-17: getGPUTask() mappings with options 0x6000000xx = VA range 6, base 0x72_0000_0000, context 0, bank 0, leaf class
     * GPU_RW (flags 0x308 through the SPTM table; class FW was answered with "No Access", run gpu-real-m3e), instead of the first guess (band SEGMENT 0x10_0000_0000, SHARED_RW). */
    _Bool gpu_r6;
    _Bool cs_user; /* input, kept: probe knob (m3c13 fault: UL1C0 read VA 0x10000000200): map the compute-stream buffer at AGX_KSM_CS_USER_VA, the macOS user VA window (bit 40) instead of range 6 */
    uint32_t cl_n, cl_x, cl_m; /* input like gpu_r6, kept by agx_ksm_alloc: accel+0x4dc/+0x4f4/+0x4a8; 0 = the AGX_KSM_CL_*_DEFAULT guess */
    /* state of the one queue the driver itself drives (queue AGX_KSM_Q0: channel slot = stamp index = 0, priority 0, DataMaster CL) */
    _Bool hw;    /* configureHardware written (agx_ksm_hw_config) */
    uint64_t ts; /* next kick-queue TS; agx_ksm_alloc sets the initial 1 */
    uint32_t cl_state0; /* first word of the launch state block (0 or 0xe = empty ESL program), probe knob */
    uint32_t cl_scratch; /* probe knob: user words 0xb, 0x3f..0x44 = GPU VA of a zero scratch page in the CS buffer (bisect of the requestor 0xd9 VA-0 read) */
    uint32_t cl_zero;    /* probe knob: launch with all thread counts 0 (CDM walks the launch, nothing to run: splits the launch path from ESL/shader execution) */
    uint32_t cl_nbank;  /* experiment: 1..40 = own notifier slot of that number behind the time-stamp queue, 0 = the shared one */
    uint32_t cl_jobid;  /* experiment: register tag 0x1a540 low half of every job (0 = the stamp value) */
    void *low_va;       /* gate 25: the RT low-heap area (agx_rp2_low_map), 0 until first used */
    uint64_t low_pa;
    size_t low_bytes;
    void *rtb_va;       /* gate 25 (open3d): the RT scratch buffer mapped at AGX_RT_BUF_VA (AGX_RT_BUF_MB), 0 if none */
    uint64_t rtb_pa;
    size_t rtb_bytes;
    _Bool cl_fast;      /* experiment: table kernels skip the per-job zero/fill/clean of the data pages (repeat of the same kernel) */
    _Bool cl_tail;      /* probe knob: keep the 56-byte tail + relocated helper (m3c15a: faults). Default: no tail, end instruction right after the sizes (m3c15b: completes) */
    _Bool gen_layout;   /* input, kept: place the store-kernel resources (table, pool slot, out, zero) at AGX_KSM_GEN_* instead of the macOS mirror VAs, fill them with the generators (agxfw boot 64) */
    _Bool gen_valloc;   /* input, kept, needs gen_layout (else agx_ksm_alloc answers AGX_EINVAL): take those VAs from the driver's allocator in the AGX_KSM_VAWIN_* window instead of the AGX_KSM_GEN_* constants (agxsys; agxfw boot 128) */
    uint64_t va_next;   /* the allocator's cursor, set by agx_ksm_alloc (AGX_KSM_VAWIN_BASE at the start, past the last range and its guard afterwards) */
    uint32_t cl_usc, cl_code; /* table kernels: per-job state block / shader offset in the CS buffer (0 = AGX_CS_USC / AGX_CS_CODE); distinct VAs per job avoid stale USC cache lines (M3C-24) */
    uint32_t cl_tab;   /* the table kernel of cl_store 7 (agx_ktab_get) */
    uint32_t cl_store; /* probe knob: 1 = the macOS `store` kernel state block (out buffer at AGX_KSM_OUT_VA) with the four register moves, 2 = without the moves, 3 = iota, 4 = copy (M3C-20), 5 = addk (M3C-21), 6 = mulk (M3C-22), 7 = kernel cl_tab of the table (M3C-23); 3..7 need gen_layout */
    uint64_t cl_ubase;   /* probe knob: user word 0xb (register 0x1a510) = this value when nonzero (m3c13 fault VA = 0x10000000000 + 0x200) */
    _Bool uma_bind;      /* UMABIND (the research notes Q4), set by the KMD from the registry before the render queues / each prepare: agx_rnd binds a real pool state to the 3D / TA config records */
    uint32_t cl_uma;     /* probe knob: register 0x14028 value (UMA pool id, desc+0x7a8) */
    uint32_t cl_count; /* type-3 records sent (record +4, notifier id) */
    uint32_t user_off; /* SECS0 (registry KsmUserOff): bit AGX_KSM_B_x = that KSM buffer is NOT mapped by agx_ksm_uctx_create (see AGX_KSM_USER_OFF_VALID); set by the host before a context is created, 0 = today's set */
    uint32_t cl_ctx;   /* gate 7: user context id of the table-kernel jobs (agx_ksm_ktab_send); 0 = context 0, the default, byte-identical to before. Set by the host after agx_ksm_alloc */
    uint32_t cl_rpv;   /* replay variant (AGX_RPV_* mask, kern xp 24..55 = 24 + mask): applied to rp2 entries only */
    uint32_t cl_grp;   /* experiment (groups-capture-report.md): AGX_TAB_* flags for the table kernels' state blocks (kern xp 16..23) */
    void (*go_hook)(void *ctx); /* instrumentation (agxfw dvfs 10 wake trace): called by the kick right before its doorbell writes; NULL = none */
    void *go_ctx;
};
/* ---- gate 7: a user GPU context with its own page tables ----
 * agx_ksm_uctx_create builds u->uat (agx_uat_ctx_init over `base`, own bank-0 root) and maps into it, at the VAs k already uses in context 0 (b[].gpu), class GPU_RW:
 * always the five user-window buffers (ABI, SCR, Z58, HEAP: the same physical pages as context 0 and the other contexts; OUT: a private physical buffer u->out_*, zeroed,
 * the only buffer that differs between contexts) and the control-stream page (CS, state block, code); mirror >= 1 also UMA, UMAL, UMAB, CTX, HWM (what the hardware may
 * read through the job's context: UNKNOWN, answered by the fault VA), mirror >= 2 also the CL record page. no_out = the OUT VA stays unmapped in this context (isolation
 * fault test; the private buffer still exists as the CPU-side fill target). Needs gen_layout and gpu_r6 (every .gpu set). Installing the TTBAT record is agx_uat_ctx_install. */
struct agx_ksm_uctx {
    struct agx_uat uat;
    void *out_va;
    uint64_t out_pa;
    unsigned mirror;
    bool no_out, ready;
    bool parked; /* agx_gpu_ctx_park: the record is removed and the CPU TLBI ran, the tables and the private OUT buffer are kept for agx_gpu_ctx_unpark (ready is 0 meanwhile) */
};
agx_status agx_ksm_uctx_create(agx_dev *dev, struct agx_ksm *k, const struct agx_uat *base, struct agx_ksm_uctx *u, unsigned mirror, bool no_out);
/* SECS0: the KSM buffers of a user context the policy word KsmUserOff can switch: the five user-window buffers and the mirror-1 set (OUT and CL are not switchable) */
#define AGX_KSM_USER_OFF_VALID ((1u << AGX_KSM_B_ABI) | (1u << AGX_KSM_B_SCR) | (1u << AGX_KSM_B_Z58) | (1u << AGX_KSM_B_HEAP) | (1u << AGX_KSM_B_CS) | (1u << AGX_KSM_B_UMA) | (1u << AGX_KSM_B_UMAL) | \
                                (1u << AGX_KSM_B_UMAB) | (1u << AGX_KSM_B_CTX) | (1u << AGX_KSM_B_HWM) | (1u << AGX_KSM_B_PBD))
/* SECDEF: the code default of KsmUserOff = the set proven on hardware (SECTRIALS S4 / S5a / S5b): a registry value overrides it, 0 = the package-199 set. UMA, UMAL, UMAB, HWM stay (S6 / S8) */
#define AGX_KSM_USER_OFF_DEFAULT ((1u << AGX_KSM_B_ABI) | (1u << AGX_KSM_B_SCR) | (1u << AGX_KSM_B_Z58) | (1u << AGX_KSM_B_HEAP) | (1u << AGX_KSM_B_CS) | (1u << AGX_KSM_B_CTX) | (1u << AGX_KSM_B_PBD))
/* SECS0: bring an existing (created or adopted) user context in line with `off` (k->user_off form): a switchable buffer the policy keeps out is unmapped from u->uat (found by its actual leaf, so an
 * adopted context needs no record of the old policy), one it adds (and the context's mirror level allows) is mapped. Invalidates context `ctx` when anything changed. Returns the number of buffers
 * changed, or -1 on a map / unmap error. */
int agx_ksm_uctx_reconcile(agx_dev *dev, struct agx_ksm *k, struct agx_ksm_uctx *u, unsigned ctx, uint32_t off);
/* Exchanges k's OUT buffer (va, pa) with the private one of u: call before a job of that context (the fills and the check then use the private buffer) and again after. */
void agx_ksm_uctx_exchange_out(struct agx_ksm *k, struct agx_ksm_uctx *u);
#define AGX_KSM_Q0 0u
/* Allocate and map every buffer, then initialise P/H as resetChannelState does (agx_chan_dm_state_init, N = AGX_KSM_CHAN_N) and set
 * P+0x28 (priority k, the CL ring index) to 0: reset writes 4, which would index past the four CL rings; the value at first submit is NOT
 * determined (GUESS 0). Before agx_fwinit_init_data (the descriptors go into the 0x2850 block, agx_ksm_fwinit_in). AGX_EINVAL: NULL, or
 * a winram refusal; agx_mm_map's status otherwise (what was allocated stays in *k for agx_ksm_free). */
uint32_t agx_ksm_cl_ctx_s(uint32_t n, uint32_t x); /* S of section F */
agx_status agx_ksm_alloc(agx_dev *dev, struct agx_mm *mm, struct agx_ksm *k);
/* The 0x2850 block input from k (present = 1). */
void agx_ksm_fwinit_in(const struct agx_ksm *k, agx_fwinit_ksm_in *in);
/* ---- The first job path, proven on hardware (EL2 runs gpu-real-m3c .. -m3h2: four NOP jobs in a row complete in 1 ms each) ----
 * All four take the firmware ready and k from agx_ksm_alloc of this boot; none waits: the caller polls the outbox and drains the rings
 * (the type-1 event arrives there) and tests the _done predicates.
 * agx_ksm_queue_setup: record 0xf for queue AGX_KSM_Q0 into the channel (NOP-path values), one DataMaster ring entry of type etype (the
 * kext's value is AGX_DM_CL) on CL ring 0 and the type-3 kick. Done when the firmware walked the channel (agx_ksm_queue_setup_done). */
agx_status agx_ksm_queue_setup(agx_dev *dev, struct agx_chans *chans, struct agx_ksm *k, uint32_t etype);
bool agx_ksm_queue_setup_done(const struct agx_chans *chans, const struct agx_ksm *k);
/* configureHardware for queue AGX_KSM_Q0, once per boot (k->hw): the two port words, then both halves of the enable vector, high first. */
agx_status agx_ksm_hw_config(agx_dev *dev, struct agx_ksm *k);
/* FWREC.md: the host side of the firmware's "last submitted HW timestamp" table (table 1 entry 6, AGX_FWINIT_T1_LSUB; updateLastSubmittedHWTimestamp
 * kext). agx_ksm_lsub_note: queue q's entry := {valid 1, ts} and cleaned; called by every doorbell (addKicks) with the TS of the kick entry it
 * submits, so the table always names the last submitted entry of each queue. A host-requested recovery (the 0x86 stop) walks each queue's pending kicks from the
 * first uncompleted TS up to this TS (F:0xfc98); left 0, the walk runs past the written entries and the firmware data-aborts on a command pointer 0
 * (F:0xf9b8, agx-int-110). No-op without dev->fw or the table, or for q >= AGX_FWINIT_LSUB_QUEUES. agx_ksm_lsub_sync: clean the whole table (the kext's barrier
 * before the recovery ack). agx_ksm_lsub_get: read entry q back (valid, ts); 0 = no table or q out of range. */
void agx_ksm_lsub_note(agx_dev *dev, uint32_t q, uint64_t ts);
void agx_ksm_lsub_sync(agx_dev *dev);
int agx_ksm_lsub_get(const agx_dev *dev, uint32_t q, uint32_t *valid, uint64_t *ts);
/* One NOP job: record 0x11 (stamp word of AGX_KSM_Q0 := value), the kick entry at slot ts & 0xff, addKicks(1) through the port (64-bit
 * stores) and the mode-1 wake-up word. Calls agx_ksm_hw_config first. k->ts advances only when everything was sent. */
agx_status agx_ksm_nop_send(agx_dev *dev, struct agx_ksm *k, uint32_t value);
bool agx_ksm_nop_done(const struct agx_ksm *k, uint32_t value);
/* One-thread compute job (store = false: the empty `0e` kernel) or the macOS store kernel (store = true: out[0] = 0x12345678, out buffer sentinel 0xdeadbeef
 * until it runs); ctx 0, all probe knobs reset. Completion: agx_ksm_nop_done(k, value). agx_ksm_store_out: out[word], word < 4. Both need gpu_r6. */
agx_status agx_ksm_compute_send(agx_dev *dev, struct agx_ksm *k, uint32_t value, bool store);
uint32_t agx_ksm_store_out(const struct agx_ksm *k, unsigned word);
/* One CL job the hardware skips: the kext's "NOP'ed but prepared" form (kext: a full type-3 record behind a kick entry
 * whose word0 bits 1:0 = 2). Record: +0 = 3, +4 counter, +0xc ctx, +0x10 notifier FW VA, the stamp block at +0xf40 (A, B, value, index
 * AGX_KSM_Q0, +0xf58 = 0, +0xf5c = 0), +0xf60 = TS; no register list, every optional pointer 0. Notifier: +0 threshold-word FW VA, +8 id,
 * +0x10 limit 0x50; threshold word = 1 (one kick). P+0x10 names the time-stamp queue (set by agx_ksm_alloc). Kick entry as for NOP plus
 * +0x178 = 0x3fffffffffffff. Completion is the NOP's: stamp word == value (agx_ksm_nop_done) and a type-1 event. That the hardware
 * completes such an entry without reading register lists is INFERRED until run. ctx < 64 (the firmware stores it and uses it in its
 * stamp flush). */
agx_status agx_ksm_cl_skip_send(agx_dev *dev, struct agx_ksm *k, uint32_t value, uint32_t ctx);

/* Register lists of a type-3 (CL) record, the analysis notes (K: generateRegisterList <kext address>).
 * Entries are 12 bytes {u32 (reg & 0x3fff8) | flag, u64 value}. The values the kext takes from its accelerator object (accel+..) are inputs
 * here, set to GUESS 0 by the caller until settled; "user" words are the user-mode state block (all 0 for the first run). */
#define AGX_CL_LIST0_OFF   0x040u
#define AGX_CL_LIST0_MAX   0x700u
#define AGX_CL_LIST1_OFF   0x760u
#define AGX_CL_LIST0_ENTRIES 40u
#define AGX_CL_LIST1_ENTRIES 4u
struct agx_cl_regs_in {
    uint64_t user[0x48];       /* desc user words (user[0] = 0x1a420 compute control stream VA, ...); indexes used: 0,0xb,0xe..0x11,0x2f,0x3f..0x44 */
    uint64_t chan178, chan180, chan188, chan190; /* GPU VAs of the CL channel context buffer parts (section F) */
    uint64_t hwmetrics_gva;    /* GPU VA of the HW-metrics buffer + desc+0x7d0 */
    uint32_t ctx_id, flush_id; /* user context id 0..63; flush id (desc+0x630) */
    uint32_t uma_pool;         /* desc+0x7a8 */
    uint32_t ptc_max;          /* desc+0x558 = AGXUMADataRec+0x78 (AGXCLCommandDescriptor::prepare kext): the first 0xa598 entry = ptc_max << 32 | 0x400020; 0 = the default 0x60 */
    uint64_t job_id;           /* desc+0x100 */
    uint64_t accel_4a8;        /* accel+0x4a8 (per-core stride multiplier) */
    uint64_t dupm_min, dupm_max; /* halGetAgxCrUmaDefaultDupm{Min,Max}Count */
    uint64_t v_base;           /* register 0x1a440 value before bit 0; 0 = the kext's default 0x154004200 */
};
/* The compute control stream page of AGX_KSM_B_CS for one CDM Launch of a one-thread, one-workgroup shader (Mesa cmdbuf.xml / libagx_dgc.h agx_cdm_launch, G13-G15 layout,
 * G17X UNCONFIRMED): CDM stream at +0 (Launch word0/word1, global size 1x1x1, local size 1x1x1, Barrier, Stream Terminate), the USC state block at
 * AGX_CS_USC (Shared, Shader, Registers, No preshader; Shader code is the offset from the USC exec base = the page's GPU VA, user word 0xb), the
 * shader at AGX_CS_CODE. code/len = the shader bytes (len <= 0x100). Page is AGX_UAT_PAGE bytes, zeroed first. */
#define AGX_CS_USC  0x200u
#define AGX_CS_CODE 0x400u
#define AGX_CS_SLOTS 0x2000u /* four 8-byte slots for user words 0xe..0x11 (own page) */
#define AGX_CS_HELPER 0x800u /* the macOS USC helper program (capture cap-empty/d000/iokit-000105094000-10000.bin +0x200..0x300, 10-answer.md), 64-byte aligned */
#define AGX_CS_HELPER_BYTES 0x400u /* four copies of the 0x100-byte table: macOS maps it at 0x200..0x5ff (capture 2026-11-19 c_d1_64), the state-block tail jumps to base + 16 * SR_CLUSTER and SR_CLUSTER reads 0x10/0x11 here (run hwq4-grp1 207) */
#define AGX_CS_SCRATCH 0x3000u /* zero scratch page inside the 64 KiB CS buffer */
#define AGX_CS_N158  0u      /* launch word 1 bits 20:3 and word 0 bits 14:3: state sizes in words (meaning not determined) */
#define AGX_CS_N15C  0u
agx_status agx_cdm_build_launch(void *page, uint64_t gpu, const void *code, size_t len);
/* As above with the state block at usc_off and the shader at code_off (64-aligned, inside the 64 KiB CS buffer; bytes outside the first page are not zeroed). */
agx_status agx_cdm_build_launch_at(void *page, uint64_t gpu, const void *code, size_t len, uint32_t usc_off, uint32_t code_off);
/* The 32-byte minimal ESL state block of a kernel without arguments, local memory or compiler-reported sizes (the analysis notes, real
 * encoder output emulated, P; hardware acceptance G): SPECLM, LDSHDR with the shader VA S, LDSHDR sizes, end. S = absolute 48-bit shader VA, 64-byte aligned
 * (the encoder drops an unaligned address); cls = min(blob size >> 7, 3). AGX_EINVAL on NULL or S & 0x3f or S >= 2^48. */
#define AGX_ESL_MIN_BYTES 84u
agx_status agx_esl_min_block(uint8_t out[AGX_ESL_MIN_BYTES], uint64_t shader_va, size_t shader_bytes);
/* The tail of the block carries the absolute VA of the helper program in two LoadImmediate32 instructions, r0 = VA[31:0] at block+0x2c and r1 = VA[63:32] at block+0x40
 * (macOS: 0x10000000200). Re-encodes both immediates for helper_va (64-byte aligned, < 2^48) with the ldimm encoder of agx_esl_patch_va_pair; the earlier form wrote
 * VA >> 6 into the word at +0x30 / +0x44, which is the same bytes only for VAs below 0x800 (groups-capture-report.md). AGX_EINVAL otherwise. */
agx_status agx_esl_set_helper(uint8_t blk[AGX_ESL_MIN_BYTES], uint64_t helper_va);
/* Copy the macOS helper program (one 0x100-byte table: 10 per-cluster jumps to `setProfileCtl #2; ret`) four times to dst. */
void agx_esl_helper_copy(uint8_t dst[AGX_CS_HELPER_BYTES]);
/* The 16-byte absolute-VA immediate pair of an ESL state block (two LoadImmediate32 instructions, VA[31:0] then VA[63:32], scattered bit fields, see the encoder in
 * agx_chan.c). Patches bytes 1, 3, 4..7 and 9, 11, 12..15 of pair for va; the op bytes (registers) are kept. The long form needs a bit >= 7 in the low 32 bits and a bit
 * >= 39 (the macOS user window is bit 40), va < 2^48; AGX_EINVAL otherwise (a short form would change the block length). */
#define AGX_ESL_VA_PAIR_BYTES 16u
agx_status agx_esl_patch_va_pair(uint8_t pair[AGX_ESL_VA_PAIR_BYTES], uint64_t va);
/* The state block of macOS's `out[0] = 0x12345678` kernel (capture/cap-store), tail left out: 0x30 bytes of register loads (pair 0 = VA of the buffer-pointer table slot
 * whose qword is the out VA, pair 1 = abi_va + 0x20, two 8-byte loads through them, copied), SPECLM, LDSHDR, sizes, optionally the four register moves, end. The capture
 * has slot_va 0x100000e1ba0, abi_va 0x10000018000 (decode: NOTES in openboot-windows-drivers/tools/agxcap/esl_va.py). AGX_ESL_STORE_BYTES bytes. AGX_EINVAL on NULL, a shader VA that is not
 * 64-byte aligned or >= 2^48, or a slot/abi VA agx_esl_patch_va_pair refuses. */
#define AGX_ESL_STORE_BYTES 0x60u
agx_status agx_esl_store_block(uint8_t out[AGX_ESL_STORE_BYTES], uint64_t shader_va, size_t shader_bytes, uint64_t slot_va, uint64_t abi_va, _Bool moves);
/* The driver table (0x250 bytes, relocatable, zero-filled beyond the sparse constants) and the descriptor runs of the out resource (offsets 0x1000..0x2a10 of an area of
 * AGX_STORE_DESC_BYTES), byte for byte the macOS capture when zero_va = 0x10000058000. The ESL pair 1 reads 8 bytes at table + AGX_STORE_ABI_SLOT. */
#define AGX_STORE_ABI_BYTES 0x250u
#define AGX_STORE_ABI_SLOT 0x20u
#define AGX_STORE_DESC_BYTES 0x2a10u
void agx_store_abi_fill(uint8_t dst[AGX_STORE_ABI_BYTES]);
void agx_store_desc_fill(uint8_t *area, uint64_t zero_va);
/* The 20 shader bytes of that kernel (write 0x12345678 through the pointer). */
#define AGX_STORE_SHADER_BYTES 20u
void agx_store_shader_copy(uint8_t dst[AGX_STORE_SHADER_BYTES]);

/* ---- M3C-20: the macOS `iota` (out[tid] = tid) and `copy` (out[tid] = in[tid]) kernels, 64 threads in one threadgroup (captures m5-20261118/cap-iota, cap-copy,
 * diffed against cap-store; openboot-windows-drivers/tools/agxcap/gen_kernel_vectors.py prints the diff and writes the host-test vectors). What differs from the store job:
 *  - CDM launch: only words 4 and 7 (thread count x, local size x) = 64; Y and Z stay 1 (agx_cdm_set_dims).
 *  - the thread position is NOT in the launch or the state block: iota's state block, ABI table, pool and descriptors are byte-identical to the store job's; the thread id
 *    is read by the shader itself (first instruction, 4 bytes `0c a0 10 06`).
 *  - a second buffer binding = one more qword in the buffer-pointer table slot (qword n = the VA bound at index n: copy = [in, out]) and the first register load of the
 *    block loading 4 dwords (`e8 0c 00 40`, r10..r13) instead of 2; copy has NO pair 1 / second load (the driver table is not read).
 *  - the kernel's constant program (the bytes at S - 0x40 up to its `0e`; empty for store/iota, 8 bytes for copy) is inlined at the end of the state block, before the final 0e.
 * No tail, helper or ABI-table content beyond the store job's (same elisions as the proven store config). Both need gen_layout (the pool slot is where they put their VAs). */
/* M3C-21: `addk`, out[tid] = tid + AGX_KERNEL_ADDK_K, a kernel macOS never compiled: assembled by openboot-windows-drivers/tools/agx3asm (kernels/addk.s, 40 bytes) with the copy capture's rld and
 * store verbatim around an ldimm r2 (K / 16) and the captured ESL iadd32 form (adds 16 * its second source, observed on HW). Built like copy (two bindings [in, out], no pair 1, copy's constant program), the in words are
 * AGX_KERNEL_ADDK_IN + i and never read. AGX_KERNEL_N stays the number of CAPTURED kernels (agxsys chains exactly these); AGX_KERNEL_ALL counts addk too.
 * EL2 knob `agxfw nop 0x50400` (cl_store 5). */
/* M3C-22: `mulk`, out[tid] = tid * 3 + 7, assembled by openboot-windows-drivers/tools/agx3asm (kernels/mulk.s, 68 bytes) through Apple's own AGX3 MC layer: the copy capture's rld and store around two
 * 8-byte ldimm, a multiply form (imadd32, MC opcode 11758, INFERRED: operand roles not proven) and the PLAIN iadd32 (shift field 0). Same job configuration as addk; its in words are
 * AGX_KERNEL_MULK_IN + i and never read. EL2 knob `agxfw nop 0x60400` (cl_store 6). */
/* M3C-23: AGX_KERNEL_TAB = a kernel of the table below (agxfw kern), cl_store 7; which one is k->cl_tab. AGX_KERNEL_N and everything before it are unchanged. */
enum agx_kernel { AGX_KERNEL_STORE = 0, AGX_KERNEL_IOTA, AGX_KERNEL_COPY, AGX_KERNEL_N, AGX_KERNEL_ADDK = AGX_KERNEL_N, AGX_KERNEL_MULK, AGX_KERNEL_TAB, AGX_KERNEL_ALL };
#define AGX_KERNEL_ADDK_K 0x1000u
#define AGX_KERNEL_ADDK_IN 0xa5a50000u
#define AGX_KERNEL_MULK_A 3u
#define AGX_KERNEL_MULK_B 7u
#define AGX_KERNEL_MULK_IN 0xa6a60000u
#define AGX_KERNEL_THREADS 64u        /* iota and copy: one threadgroup of 64 threads (x only) */
#define AGX_KERNEL_WORDS 1024u        /* the macOS out buffer: 4096 bytes, sentinel-filled; the kernels write the first 64 */
#define AGX_KERNEL_IN_OFF 0x1000u     /* copy: the in buffer follows the out buffer inside the out resource (macOS: 0x19000 = out + 0x1000) */
#define AGX_KERNEL_SENTINEL 0xdeadbeefu
#define AGX_KERNEL_SHADER_MAX 80u
/* The shader bytes of a kernel incl. the end instruction and zero padding to 4 bytes (store 20, iota 16, copy 32, addk 40, mulk 68); returns the length, 0 for a bad kind. dst holds
 * AGX_KERNEL_SHADER_MAX bytes. agx_kernel_cprog: the constant program before its `0e` (0 bytes for store/iota, 8 for copy). */
unsigned agx_kernel_shader(enum agx_kernel kind, uint8_t dst[AGX_KERNEL_SHADER_MAX]);
unsigned agx_kernel_cprog(enum agx_kernel kind, uint8_t dst[8]);
/* Buffer bindings of the kernel (1, 1, 2, addk 2, mulk 2) and whether its state block reads the driver table (store, iota: yes; copy, addk, mulk: no). */
unsigned agx_kernel_nbuf(enum agx_kernel kind);
_Bool agx_kernel_uses_abi(enum agx_kernel kind);
/* The state block for kind (agx_esl_store_block is kind = AGX_KERNEL_STORE): pair 0 = slot_va (and pair 1 = abi_va + 0x20 when the kernel reads the table), the register
 * loads (dest r10, count 2 * nbuf; second load dest r12 count 2), SPECLM, LDSHDR, sizes, the four moves when `moves`, the constant program, end. Returns the same errors
 * as agx_esl_store_block; abi_va is ignored for copy; iota/copy refuse moves = 0 (no negative control for them). */
agx_status agx_esl_kernel_block(uint8_t out[AGX_ESL_STORE_BYTES], enum agx_kernel kind, uint64_t shader_va, size_t shader_bytes, uint64_t slot_va, uint64_t abi_va, _Bool moves);
/* One 8-byte register load through the absolute-VA pair in register pair_reg: dest register dest (< 16), count 1..4 dwords: {dest << 4 | 0xf, pair_reg << 1, 3, 0,
 * (count + 3) << 5 | 8, count == 1 ? 4 : 0xc, 0, 0x40} (the encoder's own output for count 1..4, openboot-windows-drivers/tools/agxcap/esl_va.py --check-rld). AGX_EINVAL on bad arguments. */
agx_status agx_esl_rld(uint8_t ins[8], unsigned dest, unsigned pair_reg, unsigned count);
agx_status agx_esl_rld_ex(uint8_t ins[8], unsigned dest, unsigned pair_reg, unsigned count); /* dest 0..31: bit 4 of dest is bit 6 of byte 2 (assembler: lddev.8 r18, [r6], 0xf -> 2f 0c 43 ..) */
/* Launch words 4..9 of a page built by agx_cdm_build_launch: thread counts = groups * local per axis, local sizes & 0x7ff (U:performEnqueueKernel, 5-answer.md). The
 * word-0 bits 19:17 (cleared by the encoder only when the Y and Z counts are < 2) are not decoded: AGX_EINVAL unless the Y and Z counts are 1; also on a zero or > 0x7ff
 * local size or a count overflowing 32 bits. */
agx_status agx_cdm_set_dims(void *page, const uint32_t groups[3], const uint32_t local[3]);
/* Write the kernel into a control-stream page built by agx_cdm_build_launch: the shader at AGX_CS_CODE and, for iota/copy, the macOS constant-program line at
 * AGX_CS_CODE - 0x40 (cprog, `0e 00 00 00`, `06 00` filler to S; the state block also holds the program inline, so this is a hedge). Store: shader only, bytes before
 * S untouched (the proven config). Returns the shader length. */
unsigned agx_kernel_place(uint8_t *cs_page, enum agx_kernel kind);
/* The data of a job in the out resource `area` (AGX_KSM_OUT_BYTES): the out buffer sentinel-filled (4 KiB at 0), the copy source in[i] = 0x1000 + i (4 KiB at
 * AGX_KERNEL_IN_OFF), the descriptor-run hedge at the macOS offset (store/iota 0x1000.., copy 0x2000..), and the pointer-table slot qwords at `slot` (store/iota
 * [out], copy [in, out]; area_gpu = the GPU VA of area). */
void agx_kernel_data_fill(enum agx_kernel kind, uint8_t *area, uint64_t area_gpu, uint64_t zero_va, uint8_t *slot);
/* Verdict of a finished job: number of the first 64 out words that are wrong (iota: out[i] != i, addk: out[i] != i + AGX_KERNEL_ADDK_K, mulk: out[i] != i * 3 + 7, copy: out[i] != in[i]; store: out[0] != 0x12345678), and the number of
 * words 64..1023 that are no longer the sentinel (stray writes; store: words 1..1023). */
uint32_t agx_kernel_check(enum agx_kernel kind, const uint8_t *area, uint32_t *stray);
/* As agx_ksm_compute_send for the iota, copy, addk or mulk job (value = stamp value): every probe knob reset, gen_layout required. agx_ksm_kernel_check = agx_kernel_check on the out
 * buffer of k (0xffffffff when there is none). */
agx_status agx_ksm_kernel_send(agx_dev *dev, struct agx_ksm *k, uint32_t value, enum agx_kernel kind);
uint32_t agx_ksm_kernel_check(const struct agx_ksm *k, enum agx_kernel kind, uint32_t *stray);

/* M3C-23: the op-semantics batch (openboot-windows-drivers/tools/agx3asm/gen_ktab.py writes agx_ktab_data.h): out[tid] = OP(in[tid], constants) for 64 threads, one table entry per kernel, run back to
 * back on one boot by `agxfw kern`. Same job configuration as copy / addk / mulk (two bindings, u0:u1 = in, u2:u3 = out). code = the shader bytes incl. end (4-byte aligned, <=
 * AGX_KTAB_CODE_MAX); in / exp = the 64 words of the in buffer and the 64 words the kernel is expected to write; fk = 1: float results (the verdict also counts the words
 * within 1 ulp of the expectation). opcode = the MC opcode id under test (0 for the proven controls). Entry 0 is `copy` (control). */
#define AGX_KTAB_CODE_MAX 512u /* 400 for the generated table (gen_ktab.py); the replayed macOS shader is 440 bytes */
/* Gate 3/5 kernels (M3C-25): an entry may carry a configuration. cfg == NULL is the proven shape: 64 threads in one group (64,1,1)/(64,1,1), pointer table [in, out], 64 expected
 * words, in buffer at area + AGX_KERNEL_IN_OFF. With a cfg the job is built from it:
 *   grid / local   thread counts of the dispatch (launch words 4..6) and threads per group (words 7..9); w0bits = launch word 0: bits 2:0 -> bits 19:17, bit 3 -> bit 23 (the occupancy tier the third-party M5 dump sets for heavy kernels); 0 = the proven word
 *   tgmem          threadgroup memory in bytes (0 = none: the proven SPECLM word 0x0c000007), tgslot = a zero qword follows the pointers (the tg base the compiler reads as U(2 * nbuf)/2)
 *   nbuf           pointer-table qwords (2..8): slot 0 = in (nin words at area + AGX_KTAB_X_IN), slot 1 = out (area + 0), slot k >= 2 = area + slot_off[k]; xin[k] != NULL: 64 words copied there
 *   nout / ninit   words of the out region the kernel is checked on (words nout.. AGX_KTAB_X_WORDS must stay sentinel) / leading out words set to init[] instead of the sentinel
 * The state block carries ceil((nbuf + tgslot) / 2) pointer loads (agx_esl_tab_block). */
#define AGX_KTAB_X_WORDS 4096u   /* out region of a cfg entry: 16 KiB */
#define AGX_KTAB_X_IN 0x4000u    /* in buffer of a cfg entry */
#define AGX_KTAB_X_HEDGE 0x14000u /* descriptor hedge of a cfg entry (as copy: the in buffer + 0x1000 ..) */
#define AGX_KTAB_MAXBUF 8u
struct agx_rp2;
struct agx_ktab_cfg {
    uint32_t grid[3], local[3];
    uint32_t tgmem;
    uint16_t w0bits, nbuf, nin, nout, ninit;
    uint8_t tgslot;
    uint32_t slot_off[AGX_KTAB_MAXBUF];
    const uint32_t *init;
    const uint32_t *xin[AGX_KTAB_MAXBUF];
    const struct agx_ktab_rp *rp; /* != NULL: byte-exact replay of a captured macOS kernel (agx_rp_state_block); code = Apple's shader, in / exp unused (agx_rp_expect) */
    uint32_t w1t;                 /* launch word 1 bits 21:0 (the program template; 0 = the proven word) */
    const struct agx_rp2 *rp2;    /* != NULL: byte-exact replay with its memory pages (agx_rp2_state_block / agx_rp2_fill, agx_replay2_data.h) */
    uint32_t w10x;                /* bits OR-ed into launch word 10 (0x1000 = a texture is written, captured 0x60001160) */
    uint16_t frame;               /* stack frame in 32-bit words per thread = specTPR fields A and B of the state block (agx_esl_tab_block_ex); 0 = no stack, the state block bytes are unchanged. Apple: 4 x roundup4(1 + slots) bytes, i.e. roundup4(1 + slots) words (loop_100 0x44, line_100 4). Slot w of op615 / op14982 = #2w. */
    uint8_t nxin;     /* words of every xin[] buffer (0 = 64) */
    uint8_t big;      /* code longer than AGX_KTAB_CODE_MAX: placed at AGX_KTAB_BIG_OFF (k6 kernels; the state-block cap stays 0x180) */
    uint16_t rawmask;             /* bit k (2 .. nbuf - 1): pointer-table slot k carries raw[k] as given, not a buffer address; the state block loads it into u(2k):u(2k+1) like a pointer, so U(2k)/4 = raw[k] low word, U(2k+1)/4 = high word */
    uint64_t raw[AGX_KTAB_MAXBUF];
    /* Q5: bytes of carried INPUT pages in the big buffer (replay image offsets >= AGX_KSM_BIG_OFF: rp2 map dst / chunk dst / Q64 sites there are written into AGX_KSM_B_BIG by agx_rp2_fill, the mapped pages
     * zeroed first; needs agx_rp2_set_big); 0 = none. Only the AGXRTQ01 loader sets it (designated initializers elsewhere). */
    uint32_t big_bytes;
};
/* The 8 bytes of pointer-table slot k of c (k < c->nbuf): in = area + AGX_KTAB_X_IN, out = area, raw slot = raw[k], other = area + slot_off[k]. */
uint64_t agx_ktab_slot_qword(const struct agx_ktab_cfg *c, unsigned k, uint64_t area_gpu);
/* Replay of a captured macOS state block (openboot-windows-drivers/tools/agx3asm/gen_replay.py, agx_replay_data.h): the bytes, and the offsets of the relocated instructions: off_args / off_drv =
 * LoadImmediate32 pairs (argument table, driver constant), off_ldshdr = LDSHDR (shader VA; its size class byte is kept), off_hlo / off_hhi = the two LoadImmediate32 of the
 * cluster-helper base (low / high half). drv_word = the 8 bytes the driver constant holds (Apple: 0xc0de0000, the kernel's 0xC0DE0000u literal). */
struct agx_ktab_rp {
    const uint8_t *st;
    uint16_t st_len, off_args, off_drv, off_ldshdr, off_hlo, off_hhi;
    uint64_t drv_word;
};
/* Table indexes of the replay entries (after the generated table, own range so the generated indexes keep their meaning; built when KT_ON(index)):
 * 240 rp_d1_64 (1 x 64, control), 241 rp_d1_64x4 (the captured scene), 242 rp_d1_3x64, 243 rp_d1_3x1, 244 rp_d1_tg1 (16 x 1), 245 rp_d1_768, 246 rp_d1_1024. */
#define AGX_RP_BASE 240u
#define AGX_RP2_COUNT 206u /* rp2 entries 247..452 (311..356 = texfmt.py: own texture-state entries and their control replays, 357..361 = uncompressed one-change variants of the failed reads, 362..409 = gate15.py: Apple replays of the 64-bit, 16-bit, half, conversion, vector, simdgroup-matrix and bit-op kernels, 410..421 = gate15.py: the 12 c3_* scenes of capture session 3: 64-bit <-> float/half conversions, normalize, bf16, 422..451 = ctails.py: compute tails batch: k_sr 2-D / 3-D / partial / indirect dispatches with the computed expectation agx_sr_expect, multi-group threadgroup memory and barrier, loops in a guard, constants, cube / 1-D / 3-D / array textures, 452 = gate25.py rp2r_rt_isect: the ray-query kernel of scenes3/r_rt with its acceleration structure as data) (gen_replay2.py ENTRIES; agx_replay2_data.h RP2_COUNT, checked at build) */
/* 294..298 rp2x_edge_r125 / r126 / r127 / w126 / r126only (register edge), 299 rp2c_spill_loop_100 (Apple's spilling kernel), 300 rp2x_spill_own (stack round trip), 301 fma8k0, 302 fma8far, 303 rp2x_alu_full_x8b (= 284), 304 rp2x_alu_full_x64, 305, 306 rp2c_spill_line_100 / arr_64 (edge-hw-report.md) */
/* 279 rp2x_alu_64g (16384 threads = 64 groups of 256), 280 rp2x_alu_1024g (262144), 281 rp2x_alu_full (1048576 threads = 4096 groups of 256 = the macOS grid of c_bench_alu), 282 rp2x_int_64g, 283 rp2x_int_full
 * 284 rp2x_alu_full_x8 (the full grid with 65536 trips, our byte-equal generator: the job outlasts the ~42 ms completion-poll floor) (c_bench_int): Apple's own program, 8192 trips from the captured np, output in AGX_KSM_B_BIG, sparse check of ~76 lanes against the capture's out-b0.bin. */
#define AGX_RP_COUNT (7u + AGX_RP2_COUNT)
/* agxgen compiler kernels (openboot-windows-drivers/tools/agx3asm/gen_ktab_k6.py, agx_k6_data.h): AGX_K6_COUNT entries from AGX_K6_BASE (= one past the last rp2 index 452), built when K6_ON(i) (-DAGX_K6_WIN=a*1000+b, own window) */
#define AGX_K6_BASE 453u
#define AGX_K6_COUNT 52u
/* Q4 ray-tracing query replays: ids AGX_Q4_BASE.. = one past the k6 range, one id per (scene, structure variant): 505 n17 c0 (captured structure re-inserted, control), 506 n17 t1
 * (rtbuild general tree), 507 n64 c0, 508 n64 t1, 509 n64 t2 (alternative tree). The rows (agx_q4_rows.h, generated by gate25.py) carry NO captured bytes: the replay data of a row is one
 * AGXRTQ01 container file read from the carrier stick by `agxfw kern <id>` (openboot/src/agx_rtqfile.h, parsed into a struct agx_rp2 that the proven rp2 path consumes), installed here with
 * agx_q4_install. agx_ktab_any(id) is NULL until a container of that id is loaded. */
#define AGX_Q4_BASE (AGX_K6_BASE + AGX_K6_COUNT)
#define AGX_Q4_COUNT 20u
struct agx_q4_row {
    const char *name, *file;                 /* table name; file stem ("rt4_n17_c0": /agxreplay/<file>.rtq + .crc) */
    uint32_t scene, variant, api_size;       /* scene 0 = r4_rt_blas_n17, 1 = n64; variant 0 c0, 1 t1, 2 t2; API size of the structure */
    uint32_t file_len, file_crc;             /* the file this table was generated with (a note only) */
};
/* Replay data in the out resource: out words 0 .. nout - 1 (sentinel up to AGX_RP_DATA), at AGX_RP_DATA the six u32 threadgroups_per_grid / threads_per_threadgroup the
 * shader reads, at +0x100 drv_word, at +0x1000 the 1024-entry reciprocal table (argument 2: entry i = shift << 32 | magic for divisor i + 1). Argument table (4 qwords at the
 * slot): [data, data + 12, data + 0x1000, out]. */
#define AGX_RP_DATA 0x1c000u
/* Replays of other captured kernels (openboot-windows-drivers/tools/agx3asm/gen_replay2.py, zeros-replay-report.md): 247 rp2_f32 (c_f32, 64 lanes, fma), 248 rp2_alu_1x256 / 249 rp2_alu_3x256 (c_bench_alu, float loop,
 * 4 fma chains, 8192 trips), 250 rp2_regp40, 251 rp2_regp64 (40 / 64 live values), 252 rp2_tex_read, 253 rp2_tex_sample, 254 rp2_tex_write (one 8 x 8 group). The kernel, its state block,
 * its 0x40-byte preamble program and the 16 KiB pages it reads are Apple's; the pages live in the out resource (8 pages) at their captured page offsets and every address that
 * points into them is relocated. A shader above AGX_KTAB_CODE_MAX bytes is placed at CS offset AGX_KTAB_BIG_OFF. */
/* 255 rp2x_f32_st, 256 rp2x_f32_fma8, 257 rp2x_f32_fma, 258 rp2x_f32_fma1, 259 rp2x_f32_fma8w, 260 rp2x_f32_fma8nop: the c_f32 environment (state block, preamble, class 3, pages) with OUR shader in place
 * of Apple's (perf_chk_st, perf_chk_fma8, the gate-1 `fma`, and one-change variants of perf_chk_fma8: one fma, first fma with the wait bit, four nops after the ldimm; gpu-perf 692452df; u0:u1 = in, u2:u3 = out);
 * 261 rp2x_regp40_r32 (our g6_regs_32, byte for byte), 262 rp2x_regp40_r32t (multiplier temporary in R34), 263 rp2x_regp40_r32i (index register in R33) in the c_regp40 environment. `agxfw kern <idx> <count | (24 + v) << 26>` runs the replay with variant v (bit mask, one change each):
 * AGX_RPV_CLS0 LDSHDR size class 0, AGX_RPV_NOPRE the 0x40-byte preamble replaced by `end` + nops, AGX_RPV_NOTAIL the cluster-helper tail replaced by nops, AGX_RPV_TPR0 specTPR = the
 * buffer-kernel operand (07 00 00 0d), AGX_RPV_W0OFF launch word 0 bit 19 and word 10 bit 12 cleared (the texture-kernel fields). */
#define AGX_RPV_CLS0 1u
#define AGX_RPV_NOPRE 2u
#define AGX_RPV_NOTAIL 4u
#define AGX_RPV_TPR0 8u
#define AGX_RPV_W0OFF 16u
/* 264 rp2x_f32_fma8f (fixed: R2 / R4 kept #0x20 until the last fma), 265 _fma8k (never dropped), 266 _fma8r2, 267 _fma8r4 (one constant dropped at its first read: predictions 0x3c400000 / 0x3f800000),
 * 268 rp2x_bench_2k, 269 rp2x_bench_8m (c_bench_alu shape, 2048 and 2^23 trips; 256 / 768 threads), 270 rp2x_regp40_r1k (old index-in-quad layout, data flags #0x20), 271..275 rp2x_regp40_d32 / d64 / d96 / d128 / d140
 * (index register above the data registers), 276 rp2x_tex_read_g, 277 rp2x_tex_sample_g (our generator's programs), 278 rp2x_tex_read_tag0 (tag plane zeroed). 254 rp2_tex_write is the full 16 x 16 dispatch and compares
 * the 256 words of the compressed stream of the capture's post-dispatch dump. kernels-fix2-report.md. */
#define AGX_RP2_BASE (AGX_RP_BASE + 7u)
#define AGX_RP2_PAGE 0x4000u
#define AGX_KTAB_BIG_OFF 0x4000u
enum { AGX_RP2_PAIR = 1, AGX_RP2_HELPER, AGX_RP2_SHADER, AGX_RP2_Q64, AGX_RP2_TEXA, AGX_RP2_TEXB, AGX_RP2_RECIP, AGX_RP2_IND, AGX_RP2_PAIRB, AGX_RP2_JMP };
#define AGX_RP2_PAIRB_BIAS 0x8000u /* PAIRB: the pair holds VA + 0x8000, the block reads it with negative lddev offsets (scenes3/r_rt, rt-fw-prep-report.md) */
#define AGX_RP2_ST_MAX 0x600u      /* longest replayed state block: AGX_CS_USC .. AGX_CS_HELPER, only when the code sits at AGX_KTAB_BIG_OFF (else 0x180) */
struct agx_rp2_chunk { uint32_t dst, len; const uint8_t *data; };       /* bytes copied to out resource offset dst */
struct agx_rp2_map { uint64_t src; uint32_t dst; };                      /* captured page VA -> out resource offset */
/* A relocation: PAIR = state-block ldimm pair (low half at site, high half at site2) holding captured VA src; HELPER = the same pair holding the cluster-helper base; SHADER = the
 * LDSHDR at site (main entry = code VA + site2; 0 except when the code starts with a continuation program); Q64 = 8-byte pointer at out offset site; TEXA / TEXB = texture descriptor
 * words (base >> 4 in 44 bits: words at site, site + 4) of the captured base src; PAIRB = a PAIR whose ldimm value is the read address src + AGX_RP2_PAIRB_BIAS; JMP = the 10-byte
 * op476 jump at site that ends the block (no `end`), target = code VA + site2 (the pipeline's continuation program, copied in front of the main shader);
 * RECIP = the 1024-entry reciprocal table of Apple's k_sr kernel (agx_rp_recip, equal to the capture's) written at out offset site; IND = indirect launch (hardware fact): the 11-word launch
 * form with the indirect-args VA (captured src) in words 4/5 (agx_rp2_indirect). */
struct agx_rp2_rel { uint32_t kind, site, site2; uint64_t src; };
struct agx_rp2_low { uint64_t gpu; uint32_t bytes, off; }; /* a low code heap of the RT unit: mapped at its captured GPU VA, backed by the low area at offset off (gate 25) */
struct agx_rp2 {
    const uint8_t *st;
    uint16_t st_len;
    const uint8_t *pre, *code; /* pre = the 0x40 bytes in front of the main shader (the constant program) */
    uint16_t code_len;
    const struct agx_rp2_chunk *chunks;
    uint32_t nchunks;
    const struct agx_rp2_map *map;
    uint32_t nmap;
    const struct agx_rp2_rel *rel;
    uint32_t nrel;
    const uint32_t *exp; /* expected words (0xdeadbeef = must stay untouched) at out resource offset out_off */
    uint32_t nexp, out_off, span;
    uint64_t tab_va;
    uint16_t tail_lo, tail_hi, tpr_off; /* state block: the cluster-helper tail [tail_lo, tail_hi), the specTPR instruction (variants AGX_RPV_NOTAIL / AGX_RPV_TPR0) */
    const uint32_t *lane; /* != NULL (benchmark replays at a big grid): exp[i] is the expected word of output lane lane[i] (word out_off + 4 * lane[i]); else exp = the first nexp words */
    uint16_t frame; /* != 0: specTPR fields A and B of the state block are set to this many words (stack frame size of the trunk-spill-report.md variants); 0 = as captured */
    uint8_t sr;     /* != 0: Apple's k_sr kernel (24 special-register words per thread, obcap_compute.h): exp is NULL, word i is agx_sr_expect(grid, local, i) of the entry's cfg */
    /* gate 25 (ray tracing): the heaps the RT hardware runs its per-ray programs from, at the captured low GPU addresses (agx_rp2_low_map); chunks are relative to the start of the low area of low_bytes */
    const struct agx_rp2_low *low;
    uint32_t nlow;
    const struct agx_rp2_chunk *lchunks;
    uint32_t nlchunks, low_bytes;
    /* gate 25: user words of the captured compute block that only ray-tracing jobs carry: uw[2 * i] = user word index, uw[2 * i + 1] = value (agx_cl_regs_in.user) */
    const uint64_t *uw;
    uint32_t nuw;
};
/* Word i of the k_sr output for a dispatch of grid threads per axis in groups of local (partial last groups included: threads_per_threadgroup and the linear index use the partial
 * size; checked against every word of 14 captured scenes, ctails-prep-report.md). */
uint32_t agx_sr_expect(const uint32_t grid[3], const uint32_t local[3], uint32_t i);
/* Indirect replay (an AGX_RP2_IND relocation): launch words of the CS page turned into the 11-word indirect form (word 0 bit 27, words 4/5 = args VA, 6..8 = local, barrier at 9,
 * 0x40000000 at 10, word 11 zero). Returns 0 when r has no IND relocation, 1 when rewritten, -1 when the args VA is outside the replay pages. */
int agx_rp2_indirect(uint8_t *cs_page, const struct agx_rp2 *r, uint64_t out_gpu, uint32_t w10x);
/* The state block: st with its PAIR / HELPER / SHADER sites patched. AGX_EINVAL on a VA outside the pages or one the ldimm encoder refuses. */
agx_status agx_rp2_state_block(uint8_t *out, size_t cap, size_t *len, const struct agx_rp2 *r, uint64_t shader_va, uint64_t helper_va, uint64_t out_gpu);
/* The out resource (zero on entry): chunks copied, pointers and texture descriptors relocated, the checked words set to the sentinel. */
agx_status agx_rp2_fill(uint8_t *area, uint64_t area_gpu, const struct agx_rp2 *r);
/* Gate 25: allocate the low area once per boot, fill it from r->lchunks and map every r->low heap at its captured GPU VA in the context-0 UAT (grow-only, stays mapped; AGX_RT_LOW_ALIAS 1 maps each a second time at VA + 2^36). Needs pool room: AGX_POOL_EXTRA_MB. */
agx_status agx_rp2_low_map(agx_dev *dev, struct agx_ksm *k, const struct agx_rp2 *r);
/* Host pointer of AGX_KSM_B_BIG (offsets >= AGX_KSM_BIG_OFF of the out resource); NULL (host tests): words there are neither written nor checked. */
void agx_rp2_set_big(uint8_t *big);
/* Variant v (AGX_RPV_* mask) of the state block st (built by agx_rp2_state_block) and of the 0x40-byte preamble pre (written in front of the shader). */
void agx_rp2_variant(uint8_t *st, uint8_t *pre, const struct agx_rp2 *r, unsigned v);
unsigned agx_ktab_end(unsigned first);                  /* one past the last index of first's range (the generated table or the replay range) */
const struct agx_ktab_ent *agx_ktab_any(unsigned idx);  /* agx_ktab_get, plus the replay entries at AGX_RP_BASE.. (NULL when not built) */
uint64_t agx_rp_recip(unsigned i);
uint32_t agx_rp_expect(const struct agx_ktab_cfg *c, uint32_t i); /* out word i of the replayed k_sr kernel (obcap_compute.h) for c's 1-D dispatch */
/* The replay state block for the job: rp's bytes with the five relocations. AGX_EINVAL on NULL, cap < st_len or a VA the encoders refuse. */
agx_status agx_rp_state_block(uint8_t *out, size_t cap, size_t *len, const struct agx_ktab_rp *rp, uint64_t shader_va, uint64_t args_va, uint64_t drv_va, uint64_t helper_va);
/* LDSHDR size class the macOS encoder sets for a shader of `bytes` bytes (fit to the 61 kernels of the 2026-11-19 capture: <= 64: 0, <= 176: 1, <= 320: 2, else 3). */
unsigned agx_ldshdr_class(size_t bytes);
/* agx_esl_tab_block with flags: AGX_TAB_TAIL inserts the macOS cluster-helper call (r1 = SR_CLUSTER, call helper_va + 16 * r1: every macOS compute state block has it,
 * groups-capture-report.md) between the sizes and the moves; AGX_TAB_CLS sets the LDSHDR size class with agx_ldshdr_class(shader_bytes) instead of shader_bytes >> 7. */
#define AGX_TAB_TAIL 1u
#define AGX_TAB_CLS 2u
agx_status agx_esl_tab_block_ex(uint8_t *out, size_t cap, size_t *len, uint64_t shader_va, size_t shader_bytes, uint64_t slot_va, const struct agx_ktab_cfg *cfg, unsigned flags,
                                uint64_t helper_va);
struct agx_ktab_ent {
    const char *name;
    uint16_t opcode;
    uint8_t fk;
    uint16_t len;
    const uint8_t *code;
    const uint32_t *in, *exp;
    const struct agx_ktab_cfg *cfg;
};
const struct agx_q4_row *agx_q4_row(unsigned idx);  /* NULL outside AGX_Q4_BASE .. + AGX_Q4_COUNT */
void agx_q4_install(unsigned idx, const struct agx_ktab_ent *e); /* the replay of row idx (NULL: drop it); agx_ktab_any then returns e */
unsigned agx_ktab_nout(const struct agx_ktab_ent *e); /* 64 without a cfg */
unsigned agx_ktab_nin(const struct agx_ktab_ent *e);  /* 64 without a cfg */
/* SPECLM operand for a threadgroup memory size in bytes: 0x0c000007 for none, else 0x0c00000f | units << 11 with units = ceil(bytes / 64) (fine units in bits 15:11, 2 KiB
 * coarse units from bit 19; third-party M5 table EXP-M5-06, 16 B .. 32 KiB, hardware: not yet). 0xffffffff for a size above 32 KiB. */
uint32_t agx_speclm_word(uint32_t tgmem_bytes);
/* Launch words 4..9 and word 0 bits 19:17 for a dispatch of `threads` (grid in threads per axis) with `local` threads per group; the proven path (agx_cdm_set_dims) is untouched.
 * AGX_EINVAL: a zero count, a local size above 0x7ff per axis or a product above 1024, w0bits above 15 (bits 2:0 -> word 0 bits 19:17, bit 3 -> bit 23), a thread count that does not fit 32 bits. */
agx_status agx_cdm_set_dims_ex(void *page, const uint32_t threads[3], const uint32_t local[3], uint32_t w0bits);
/* The state block of a cfg kernel: SPECLM (cfg tgmem), the pointer-table loads for nbuf (+ tgslot) qwords, LDSHDR, sizes, the four moves, the constant program, end; written to
 * out (cap bytes), *len = its size. With nbuf = 2, tgmem = 0 and tgslot = 0 it equals agx_esl_kernel_block(AGX_KERNEL_TAB). */
agx_status agx_esl_tab_block(uint8_t *out, size_t cap, size_t *len, uint64_t shader_va, size_t shader_bytes, uint64_t slot_va, const struct agx_ktab_cfg *cfg);
#define AGX_KTAB_NFIRST 64 /* every wrong word of a 64-word kernel is listed (the pattern of rp2r_rt_isect needed all 18) */
struct agx_ktab_res {
    uint32_t bad, stray, ulp1, maxulp, nanx; /* wrong words of 64, stray writes among words 64..1023, wrong words within 1 ulp (or both NaN), max ulp distance of the finite wrong words, NaN vs number */
    uint32_t nfirst, first_i[AGX_KTAB_NFIRST], first[AGX_KTAB_NFIRST][3]; /* the first AGX_KTAB_NFIRST wrong words: thread index; input, got, expected */
};
unsigned agx_ktab_count(void);
const struct agx_ktab_ent *agx_ktab_get(unsigned idx); /* NULL past the end */
/* The kernel at CS page offset AGX_CS_CODE plus the constant-program hedge line (as agx_kernel_place); returns the shader length, 0 for a bad index. */
unsigned agx_ktab_place(uint8_t *cs_page, unsigned idx);
unsigned agx_ktab_place_at(uint8_t *cs_page, unsigned idx, uint32_t off); /* the shader at CS page offset off (cprog line at off - 0x40) */
/* As agx_kernel_data_fill for the table kernel idx: out sentinel-filled, in buffer = the table's 64 words then 0xa7a70000 + i, descriptor hedge, slot qwords [in, out]. A cfg entry: see
 * struct agx_ktab_cfg (area spans 0x20000 bytes, slot has 8 * (nbuf + tgslot) bytes). */
void agx_ktab_data_fill(unsigned idx, uint8_t *area, uint64_t area_gpu, uint64_t zero_va, uint8_t *slot);
/* Verdict of a finished job: compares the first agx_ktab_nout out words with the expectation, counts stray writes (words nout.. 1023 resp. AGX_KTAB_X_WORDS - 1). 0 when idx is valid (res filled), -1 otherwise. */
int agx_ktab_check(unsigned idx, const uint8_t *area, struct agx_ktab_res *res);
/* As agx_ksm_kernel_send for table kernel idx (cl_tab = idx, cl_store 7). */
agx_status agx_ksm_ktab_send(agx_dev *dev, struct agx_ksm *k, uint32_t value, unsigned idx);

/* The UMA pool state the kext keeps per pool (_AGFIUMAPagePoolState, populateInitialFirmwareState kext), only the fields halLoadUMADesc
 * kext reads, named by their offset in that struct, and the 0x40-byte descriptor-table entry built from it. */
struct agx_uma_state {
    uint64_t list_a;  /* +0x14 (unaligned u64): GPU VA of the pool's first list resource (AGXUSCPrivMemFList this+0x58, 0x58 map) */
    uint32_t blk;     /* +0x1c: accel+0x190 (block size, unit not determined) */
    uint32_t v20, v24;/* +0x20 = 0, +0x24 = pages - (pages / blk) * blk */
    uint32_t empty;   /* +0x28: pages == 0 */
    uint32_t pages;   /* +0x2c: current size in 4 KiB pages */
    uint64_t list_b;  /* +0x30: GPU VA of the second list resource (this+0xd8) */
    uint32_t v38, v3c, v40, v44, v48, v4c; /* v40 = accel+0x170 >> 12; v44 = (accel+0x6c4 & 3) != 0 */
};
#define AGX_UMA_DESC_BYTES 0x40u
#define AGX_UMA_TABLE_BYTES 0x4000u /* 256 slots */
/* The state of an empty pool (pages 0) as populateInitialFirmwareState writes it; blk and list_b_pages (list B size in 4 KiB pages = accel+0x170 >> 12) are
 * driver inputs, both GUESSES (accel+0x170 / +0x190 are not settled). AGX_EINVAL on a list VA that is 0 or not 128-byte aligned. */
agx_status agx_uma_state_empty(struct agx_uma_state *st, uint64_t list_a, uint64_t list_b, uint32_t blk, uint32_t list_b_pages);
/* A pool of nblocks blocks of blk_bytes each (4 KiB pages: pages = nblocks * blk_bytes / 4096, cap = blk_bytes / 4096), the state populateInitialFirmwareState gives
 * it after prepareBufferResources: empty 0, w1 = pages % cap, w4 = (blk_bytes >> 12) << 44 | block_list >> 6, w5 and w7 = nblocks. list_a = the page list (>> 7),
 * list_b = the block list. AGX_EINVAL on bad alignment, nblocks 0, blk_bytes not a multiple of 4 KiB. */
agx_status agx_uma_state_filled(struct agx_uma_state *st, uint64_t page_list, uint64_t block_list, uint32_t blk_bytes, uint32_t nblocks);
/* The macOS ring form of a filled pool (AGX_UMA_RING, the analysis notes (not published)): +0x1c = ring_entries (the capacity of the page list), +0x24 = pages % ring_entries (the tail; the head
 * +0x20 stays 0). AGX_EINVAL when the ring is smaller than the pool's pages or st is not a filled pool. */
agx_status agx_uma_state_ring(struct agx_uma_state *st, uint32_t ring_entries);
/* Fill the lists: page_list[i] = block_gpu + 4 KiB * i for every page of the nblocks contiguous blocks starting at block_gpu (block entry n = block_gpu + n * blk_bytes). */
agx_status agx_uma_fill_lists(void *page_list, size_t page_list_bytes, void *block_list, size_t block_list_bytes, uint64_t block_gpu, uint32_t blk_bytes, uint32_t nblocks);
/* halLoadUMADesc: store the entry of slot into table (AGX_UMA_TABLE_BYTES). AGX_EINVAL on slot >= 256 or NULL. */
agx_status agx_uma_desc_load(void *table, uint32_t slot, const struct agx_uma_state *st);
/* Fill list 0 at rec+0x40, list 1 at rec+0x760 and the record fields +0x18/+0x1a/+0x1c/+0x1e/+0x740/+0x748/+0xe60/+0xe68. rec = the
 * 0x1040-byte record, rec_gpu = its GPU VA (kernel context). AGX_EINVAL on NULL or ctx_id >= 64. */
agx_status agx_ksm_cl_reglist(const struct agx_cl_regs_in *in, uint64_t rec_gpu, void *rec);
/* Kick entry words +0x150 / +0x158 for the lists of such a record (rec_gpu >> 5 | count << 43), and +0x000 bits 1:0 = skip ? 2 : 0 is
 * left to the kick builder: this only stores the list words. */
agx_status agx_ksm_cl_kick_lists(const void *rec, uint64_t rec_gpu, void *slot200);
/* As agx_ksm_cl_skip_send plus register lists 0/1 (agx_ksm_cl_reglist, all user words 0, the context buffers of agx_ksm_alloc) and the kick's list words.
 * run = false keeps the skip bits (bits 1:0 = 2: the hardware completes without reading the lists); run = true clears them: the hardware executes list 0,
 * expected to fault. AGX_EINVAL without gpu_r6 buffers. */
agx_status agx_ksm_cl_lists_send(agx_dev *dev, struct agx_ksm *k, uint32_t value, uint32_t ctx, bool run);
/* As agx_ksm_cl_lists_send(run = true) but the stream is agx_cdm_build_launch of code/len and user word 0xb = the USC exec base (GUESS: register 0x1a510). */
agx_status agx_ksm_cl_launch_send(agx_dev *dev, struct agx_ksm *k, uint32_t value, uint32_t ctx, const void *code, size_t len);
struct agx_cmd_compute;
/* COMPUTE.md: a user-context compute job from the submitter's own CS buffer (rec->cs.va, see agx_submit_abi.h agx_cmd_compute): agx_ksm_cl_launch_send's register lists and kick without the KSM's CS page. */
agx_status agx_ksm_cl_user_compute_send(agx_dev *dev, struct agx_ksm *k, uint32_t value, uint32_t ctx, const struct agx_cmd_compute *rec);
/* Not live (uat->fw_live clear): unmap, forget and free what agx_ksm_alloc set up. Live: nothing (Ruling D-11). */
void agx_ksm_free(agx_dev *dev, struct agx_mm *mm, struct agx_ksm *k);

/* kick words */
#define AGX_KICK_DM(slot, type) ((0x83ULL << 48) | (((uint64_t)(slot) & 7) << 2) | ((uint64_t)(type) & 3))
#define AGX_KICK_DEVCTL 0x84000000000011ULL
/* opcodes whose device-control kick also goes to role 0 */
#define AGX_KICK_DEVCTL_ALSO_ROLE0_MASK 0x1f3241c6307b800ULL

#endif
