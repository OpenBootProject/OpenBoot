// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <PiDxe.h>
#include <Library/OpenBootAnsStartLib.h>

#define ASC_CPU_CONTROL    0x44
#define ASC_OUTBOX_CTRL    0x8114
#define ASC_INBOX_CTRL     0x8110
#define ASC_INBOX_DATA0    0x8800
#define ASC_INBOX_DATA1    0x8808
#define ASC_OUTBOX_DATA0   0x8830
#define ASC_OUTBOX_DATA1   0x8838
#define ASC_NMI_LO         0x1004
#define ASC_NMI_HI         0x1014
#define NVME_DEVICE_ACTIVE 0x1300
#define NVME_AUTO_QUEUE    0x13c8
#define BOOT_MAGIC         0xDE71CE55U

#define RTKIT_TYPE(t)      ((UINT64)(t) << 52)
#define RTKIT_TYPE_OF(m)   (((m) >> 52) & 0xF)

static UINT8 asc[0x10000];
static UINT8 rvbar_block[0x4000];
static UINT8 nvme[0x20000];

/* device-side script state */
static int device_talks;          /* 0: never answers (drain timeout) */
static int device_active;         /* DEVICE_ACTIVE source after START_EP */
static UINT64 outbox_msg;         /* queued device->AP message payload */
static UINT32 outbox_endpoint;
static int outbox_valid;          /* message queued */
static int outbox_got_high;       /* read order tracking: 0x8838 first */

/* captured AP-side behaviour */
static UINT64 inbox_msg;          /* last AP->device payload */
static UINT32 inbox_endpoint;
static UINT64 sent_log[16];       /* AP->device payloads in order */
static UINT32 sent_count;
static UINT32 sart_map_calls;
static UINT64 sart_map_addr, sart_map_len;
static UINT32 asc_writes;
static UINT32 nvme_writes;

static UINT32 EFIAPI mock_read32(UINT64 address, VOID *context)
{
    (void)context;
    if (address >= (UINT64)(uintptr_t)asc && address < (UINT64)(uintptr_t)asc + sizeof(asc)) {
        UINT32 off = (UINT32)(address - (UINT64)(uintptr_t)asc);
        if (off == ASC_INBOX_CTRL)
            return 1U << 17; /* inbox empty: space available */
        if (off == ASC_OUTBOX_CTRL)
            return outbox_valid ? 0x00100000 : 0; /* bits[23:20] pending */
        return *(UINT32 *)(uintptr_t)address;
    }
    if (address >= (UINT64)(uintptr_t)nvme && address < (UINT64)(uintptr_t)nvme + sizeof(nvme)) {
        UINT32 off = (UINT32)(address - (UINT64)(uintptr_t)nvme);
        if (off == NVME_DEVICE_ACTIVE)
            return device_active ? BOOT_MAGIC : 0;
        return *(UINT32 *)(uintptr_t)address;
    }
    return *(UINT32 *)(uintptr_t)address;
}

static void device_on_kick(void)
{
    UINT32 type = (UINT32)RTKIT_TYPE_OF(inbox_msg);

    if (!device_talks)
        return;
    switch (type) {
    case 0x2: /* HELLO_ACK: the device posts its EP_ROLLCALL (single, DONE) */
        outbox_msg = RTKIT_TYPE(0x8) | (1ULL << 51) | 2; /* bitmap: endpoint 1 */
        outbox_endpoint = 0;
        outbox_valid = 1;
        outbox_got_high = 0;
        break;
    case 0x5: /* START_EP: boot completes */
        device_active = 1;
        break;
    default:
        break;
    }
}

static VOID EFIAPI mock_write32(UINT64 address, UINT32 value, VOID *context)
{
    UINT32 off;
    (void)context;
    if (address >= (UINT64)(uintptr_t)asc && address < (UINT64)(uintptr_t)asc + sizeof(asc)) {
        off = (UINT32)(address - (UINT64)(uintptr_t)asc);
        asc_writes++;
        if (off == ASC_INBOX_DATA0)
            inbox_msg = (inbox_msg & ~0xFFFFFFFFULL) | value;
        else if (off == ASC_INBOX_DATA0 + 4)
            inbox_msg = (inbox_msg & 0xFFFFFFFFULL) | ((UINT64)value << 32);
        else if (off == ASC_INBOX_DATA1)
            inbox_endpoint = value;
        else if (off == ASC_INBOX_DATA1 + 4) {
            if (sent_count < 16)
                sent_log[sent_count++] = inbox_msg;
        } else if (off == ASC_CPU_CONTROL && (value & 0x10) != 0 && device_talks) {
            /* the IOP boots once RUN is set and posts HELLO (type 1, v11..v12) */
            outbox_msg = RTKIT_TYPE(0x1) | (12ULL << 16) | 11;
            outbox_endpoint = 0;
            outbox_valid = 1;
            outbox_got_high = 0;
        } else if (off == ASC_NMI_HI && value == 1)
            device_on_kick();
        *(UINT32 *)(uintptr_t)address = value;
        return;
    }
    if (address >= (UINT64)(uintptr_t)nvme && address < (UINT64)(uintptr_t)nvme + sizeof(nvme)) {
        nvme_writes++;
        *(UINT32 *)(uintptr_t)address = value;
        return;
    }
    *(UINT32 *)(uintptr_t)address = value;
}

/* 64-bit outbox read emulation: 0x8838 (high) must be read before 0x8830 (low) */
static UINT64 mock_read_outbox(UINT32 offset)
{
    static UINT64 high;
    if (offset == ASC_OUTBOX_DATA1) {
        assert(outbox_valid);
        high = outbox_msg >> 32;
        outbox_got_high = 1;
        return (UINT32)high;
    }
    assert(outbox_valid && outbox_got_high);
    outbox_valid = 0;
    return (UINT32)outbox_msg;
}

/* intercept the outbox data reads inside mock_read32 */
static UINT32 EFIAPI mock_read32_track(UINT64 address, VOID *context)
{
    if (address == (UINT64)(uintptr_t)asc + ASC_OUTBOX_DATA1)
        return (UINT32)mock_read_outbox(ASC_OUTBOX_DATA1);
    if (address == (UINT64)(uintptr_t)asc + ASC_OUTBOX_DATA0)
        return (UINT32)mock_read_outbox(ASC_OUTBOX_DATA0);
    return mock_read32(address, context);
}

static EFI_STATUS EFIAPI mock_sart_map(UINT64 address, UINT64 length, VOID *context)
{
    (void)context;
    sart_map_calls++;
    sart_map_addr = address;
    sart_map_len = length;
    return EFI_SUCCESS;
}

static OPENBOOT_ANS_START_IO io = {
    mock_read32_track,
    mock_write32,
    NULL,
    mock_sart_map,
    NULL
};

#define FW_BASE  0x10000000ULL
#define FW_SIZE  0x40000ULL
#define FW_ENTRY 0x10001000ULL
#define ASC_BASE ((UINT64)(uintptr_t)asc)
#define RVBAR_BASE ((UINT64)(uintptr_t)rvbar_block)
#define NVME_BASE ((UINT64)(uintptr_t)nvme)

static OPENBOOT_ANS_START_CONFIG base_config(void)
{
    OPENBOOT_ANS_START_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.AscBase = ASC_BASE;
    cfg.RvbarBase = RVBAR_BASE;
    cfg.NvmeBase = NVME_BASE;
    cfg.RvbarOffset = 0x20;
    cfg.FirmwareBase = FW_BASE;
    cfg.FirmwareSize = FW_SIZE;
    cfg.FirmwareEntry = FW_ENTRY;
    cfg.NvmeEndpoint = 1;
    cfg.HelloVersion = 12;
    cfg.MailboxPolls = 1000;
    cfg.MailboxPollMicroSeconds = 0;
    cfg.DeviceActivePolls = 1000;
    cfg.DeviceActivePollMicroSeconds = 0;
    return cfg;
}

static void reset(int talks, int running)
{
    memset(asc, 0, sizeof(asc));
    memset(rvbar_block, 0, sizeof(rvbar_block));
    memset(nvme, 0, sizeof(nvme));
    device_talks = talks;
    device_active = 0;
    outbox_msg = 0;
    outbox_endpoint = 0;
    outbox_valid = 0;
    outbox_got_high = 0;
    inbox_msg = 0;
    inbox_endpoint = 0xFFFFFFFFU;
    memset(sent_log, 0, sizeof(sent_log));
    sent_count = 0;
    sart_map_calls = 0;
    sart_map_addr = sart_map_len = 0;
    asc_writes = 0;
    nvme_writes = 0;
    if (running)
        *(UINT32 *)(uintptr_t)(asc + ASC_CPU_CONTROL) = 0x10;
}

static void test_happy_path(void)
{
    OPENBOOT_ANS_START_CONFIG cfg = base_config();
    EFI_STATUS status;

    reset(1, 0);
    status = OpenBootAnsColdStart(&cfg, &io);
    assert(status == EFI_SUCCESS);

    /* SART got the firmware image before any ASC write */
    assert(sart_map_calls == 1);
    assert(sart_map_addr == FW_BASE && sart_map_len == FW_SIZE);

    /* outbox enabled, RVBAR = entry | 1, RUN last */
    assert((*(UINT32 *)(uintptr_t)(asc + ASC_OUTBOX_CTRL) & 1) == 1);
    assert(*(UINT32 *)(uintptr_t)(rvbar_block + 0x20) == (UINT32)((FW_ENTRY | 1)));
    assert(*(UINT32 *)(uintptr_t)(rvbar_block + 0x24) == 0);
    assert((*(UINT32 *)(uintptr_t)(asc + ASC_CPU_CONTROL) & 0x10) != 0);

    /* management traffic: AP_PWR_STATE ON first, HELLO_ACK carries version
       12, EP_ROLLCALL reply carries DONE, then START_EP for endpoint 1 with
       the enable op */
    assert(sent_count == 4);
    assert(RTKIT_TYPE_OF(sent_log[0]) == 0xB && (sent_log[0] & 0xFF) == 0x20);
    assert(RTKIT_TYPE_OF(sent_log[1]) == 0x2 && (sent_log[1] & 0xFFFF) == 12);
    assert(RTKIT_TYPE_OF(sent_log[2]) == 0x8 && (sent_log[2] & (1ULL << 51)) != 0);
    assert(RTKIT_TYPE_OF(sent_log[3]) == 0x5);
    assert(((sent_log[3] >> 32) & 0xFFFF) == 1);
    assert((sent_log[3] & 0xFF) == 2);

    /* boot-ready post-write */
    assert(device_active == 1);
    assert(*(UINT32 *)(uintptr_t)(nvme + NVME_AUTO_QUEUE) == 1);
    assert(OpenBootAnsDeviceActive(NVME_BASE, &io));
    puts("happy path OK");
}

static void test_drain_timeout(void)
{
    OPENBOOT_ANS_START_CONFIG cfg = base_config();
    EFI_STATUS status;

    reset(0, 0);
    status = OpenBootAnsColdStart(&cfg, &io);
    assert(status == EFI_TIMEOUT);
    assert(sart_map_calls == 1); /* image mapped before the handshake */
    assert(device_active == 0);
    assert(*(UINT32 *)(uintptr_t)(nvme + NVME_AUTO_QUEUE) == 0);
    puts("drain timeout OK");
}

static void test_invalid_state(void)
{
    OPENBOOT_ANS_START_CONFIG cfg = base_config();
    EFI_STATUS status;

    reset(1, 1); /* CPU already running, no magic */
    status = OpenBootAnsColdStart(&cfg, &io);
    assert(status == EFI_DEVICE_ERROR);
    assert(sart_map_calls == 0);
    assert(asc_writes == 0);
    assert(nvme_writes == 0);
    puts("invalid state OK");
}

static void test_missing_firmware(void)
{
    OPENBOOT_ANS_START_CONFIG cfg = base_config();
    EFI_STATUS status;

    reset(1, 0);
    cfg.FirmwareBase = 0;
    status = OpenBootAnsColdStart(&cfg, &io);
    assert(status == EFI_UNSUPPORTED);
    assert(asc_writes == 0 && nvme_writes == 0);
    assert(sart_map_calls == 0);

    reset(1, 0);
    cfg = base_config();
    cfg.FirmwareEntry = 0;
    assert(OpenBootAnsColdStart(&cfg, &io) == EFI_UNSUPPORTED);

    reset(1, 0);
    cfg = base_config();
    cfg.RvbarOffset = 0; /* unknown reset-vector offset */
    assert(OpenBootAnsColdStart(&cfg, &io) == EFI_UNSUPPORTED);

    reset(1, 0);
    cfg = base_config();
    cfg.NvmeEndpoint = OPENBOOT_ANS_ENDPOINT_UNKNOWN;
    assert(OpenBootAnsColdStart(&cfg, &io) == EFI_UNSUPPORTED);
    puts("missing inputs OK");
}

static void test_already_started(void)
{
    OPENBOOT_ANS_START_CONFIG cfg = base_config();
    EFI_STATUS status;

    reset(1, 0);
    device_active = 1;
    status = OpenBootAnsColdStart(&cfg, &io);
    assert(status == EFI_ALREADY_STARTED);
    assert(asc_writes == 0 && nvme_writes == 0);
    assert(sart_map_calls == 0);
    puts("already started OK");
}

static void test_unexpected_message(void)
{
    OPENBOOT_ANS_START_CONFIG cfg = base_config();
    EFI_STATUS status;

    /* device sends an unknown management type instead of HELLO */
    reset(0, 0); /* device does not run its own script */
    outbox_msg = RTKIT_TYPE(0x3); /* PING is AP->dev; unexpected inbound */
    outbox_endpoint = 0;
    outbox_valid = 1;
    outbox_got_high = 0;
    status = OpenBootAnsColdStart(&cfg, &io);
    assert(status == EFI_DEVICE_ERROR);
    puts("unexpected message OK");
}

int main(void)
{
    test_happy_path();
    test_drain_timeout();
    test_invalid_state();
    test_missing_firmware();
    test_already_started();
    test_unexpected_message();
    puts("OpenBoot ANS cold-start tests OK");
    return 0;
}
