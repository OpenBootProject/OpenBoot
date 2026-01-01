/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#include "../config.h"

#include "../build/build_cfg.h" /* RELEASE */
#include "dbg/dbg_config.h"     /* PMP_M5B */
#include "rtkit.h"
#include "adt.h"
#include "asc.h"
#include "dart.h"
#include "iova.h"
#include "malloc.h"
#include "memory.h"
#include "sart.h"
#include "string.h"
#include "types.h"
#include "utils.h"

/* rtk->quiet: the device's owner is a guest's mediator (nvme.c nvme_hw_set_quiet): nothing prints, a crash only sets rtk->crashed */
#define rtkit_printf(...)                                                                          \
    do {                                                                                           \
        if (!rtk->quiet) {                                                                         \
            debug_printf("rtkit(%s): ", rtk->name);                                                \
            debug_printf(__VA_ARGS__);                                                             \
        }                                                                                          \
    } while (0)

#define RTKIT_EP_MGMT     0
#define RTKIT_EP_CRASHLOG 1
#define RTKIT_EP_SYSLOG   2
#define RTKIT_EP_DEBUG    3
#define RTKIT_EP_IOREPORT 4
#define RTKIT_EP_OSLOG    8

#define MGMT_TYPE GENMASK(59, 52)

#define MGMT_PWR_STATE GENMASK(15, 0)

#define MSG_BUFFER_REQUEST      1
#define MSG_BUFFER_REQUEST_SIZE GENMASK(51, 44)
#define MSG_BUFFER_REQUEST_IOVA GENMASK(41, 0)

#define MSG_SYSLOG_INIT           8
#define MSG_SYSLOG_INIT_ENTRYSIZE GENMASK(39, 24)
#define MSG_SYSLOG_INIT_COUNT     GENMASK(15, 0)
#define MSG_SYSLOG_LOG            5
#define MSG_SYSLOG_LOG_INDEX      GENMASK(7, 0)

#define MSG_OSLOG_INIT 0x10
#define MSG_OSLOG_ACK  0x30

#define MGMT_MSG_HELLO        1
#define MGMT_MSG_HELLO_ACK    2
#define MGMT_MSG_HELLO_MINVER GENMASK(15, 0)
#define MGMT_MSG_HELLO_MAXVER GENMASK(31, 16)

#define MGMT_MSG_IOP_PWR_STATE     6
#define MGMT_MSG_IOP_PWR_STATE_ACK 7

#define MGMT_MSG_EPMAP        8
#define MGMT_MSG_EPMAP_DONE   BIT(51)
#define MGMT_MSG_EPMAP_BASE   GENMASK(34, 32)
#define MGMT_MSG_EPMAP_BITMAP GENMASK(31, 0)

#define MGMT_MSG_EPMAP_REPLY      8
#define MGMT_MSG_EPMAP_REPLY_DONE BIT(51)
#define MGMT_MSG_EPMAP_REPLY_MORE BIT(0)

#define MGMT_MSG_AP_PWR_STATE     0xb
#define MGMT_MSG_AP_PWR_STATE_ACK 0xb

#define MGMT_MSG_START_EP      5
#define MGMT_MSG_START_EP_IDX  GENMASK(39, 32)
#define MGMT_MSG_START_EP_FLAG BIT(1)

#define RTKIT_MIN_VERSION 11
#define RTKIT_MAX_VERSION 12

#define IOVA_MASK GENMASK(35, 0)

enum rtkit_power_state {
    RTKIT_POWER_OFF = 0x00,
    RTKIT_POWER_SLEEP = 0x01,
    RTKIT_POWER_QUIESCED = 0x10,
    RTKIT_POWER_ON = 0x20,
    RTKIT_POWER_INIT = 0x220,
};

#ifndef RTKIT_START_UNKNOWN_EPS
#define RTKIT_START_UNKNOWN_EPS 1
#endif

struct rtkit_dev {
    char *name;

    asc_dev_t *asc;
    dart_dev_t *dart;
    iova_domain_t *dart_iovad;
    sart_dev_t *sart;
    bool sram;

    u64 dva_base;

    enum rtkit_power_state iop_power;
    enum rtkit_power_state ap_power;

    struct rtkit_buffer syslog_bfr;
    struct rtkit_buffer crashlog_bfr;
    struct rtkit_buffer ioreport_bfr;

    u32 syslog_cnt, syslog_size;

    bool crashed;
    bool quiet;
    bool trace; /* PMP start images: every received message and buffer reply is printed (the "pmp" session only) */
    /* PMP start images, the "pmp" session only: boot in the order of m1n1's Python ASC stack (fw/asc/mgmt.py EPMap,
     * the stack that ran the t600x PMP) and of macOS RTBuddy (START_EP per announced endpoint): every announced
     * system endpoint below 0x10 is started, known or not, and AP power ON is sent right after the endpoint map
     * instead of after the IOP power ack. Run pmp-m5b-diag: with only the known endpoints started and AP power
     * withheld, the T6050 PMP served crashlog/ioreport buffers and then never acked IOP power in 10 s. */
    bool boot_all;
    /* boot_all sessions: the buffer of an unknown system endpoint that asked for one with the common
     * MSG_BUFFER_REQUEST (run pmp-m5b-order: endpoint 0x07 asked for 0x2000 bytes and got no answer) */
    struct rtkit_buffer misc_bfr[0x10];
    /* boot_all sessions: announced application endpoints 0x20..0x3f, started by the boot ahead of AP power (bit n =
     * endpoint 0x20+n); rtkit_start_ep of one already started sends nothing */
    u32 app_eps, app_started;
    u64 buf_reply_or; /* extra bits of the next buffer reply (the analytics endpoint's response flag) */
};

struct syslog_log {
    u32 hdr;
    u32 unk;
    char context[24];
    char msg[];
};

struct crashlog_hdr {
    u32 type;
    u32 ver;
    u32 total_size;
    u32 flags;
    u8 _padding[16];
};

struct crashlog_entry {
    u32 type;
    u32 _padding;
    u32 flags;
    u32 len;
    u8 payload[];
};

rtkit_dev_t *rtkit_init(const char *name, asc_dev_t *asc, dart_dev_t *dart,
                        iova_domain_t *dart_iovad, sart_dev_t *sart, bool sram)
{
    if (dart && sart) {
        printf("rtkit: Cannot use both SART and DART simultaneously\n");
        return NULL;
    }

    if (dart && !dart_iovad) {
        printf("rtkit: if DART is used iovad is already required\n");
        return NULL;
    }

    if (sram && (dart || sart)) {
        printf("rtkit: cannot use SRAM with DART or SART \n");
        return NULL;
    }

    rtkit_dev_t *rtk = calloc(1, sizeof(*rtk));
    if (!rtk)
        return NULL;

    size_t name_len = strlen(name);
    rtk->name = calloc(name_len + 1, 1);
    if (!rtk->name)
        goto out_free_rtk;
    strcpy(rtk->name, name);

    rtk->asc = asc;
    rtk->dart = dart;
    rtk->dart_iovad = dart_iovad;
    rtk->sart = sart;
    rtk->sram = sram;
    rtk->iop_power = RTKIT_POWER_OFF;
    rtk->ap_power = RTKIT_POWER_OFF;
    rtk->dva_base = 0;
#if defined(PMP_M5B) && !defined(RELEASE)
    rtk->trace = name && !strcmp(name, "pmp");
    rtk->boot_all = rtk->trace;
#endif

    int iop_node = asc_get_iop_node(asc);
    ADT_GETPROP(adt, iop_node, "asc-dram-mask", &rtk->dva_base);

    return rtk;

out_free_rtk:
    free(rtk);
    return NULL;
}

void rtkit_free(rtkit_dev_t *rtk)
{
    rtkit_free_buffer(rtk, &rtk->syslog_bfr);
    rtkit_free_buffer(rtk, &rtk->crashlog_bfr);
    rtkit_free_buffer(rtk, &rtk->ioreport_bfr);
    free(rtk->name);
    free(rtk);
}

/* The bulk of a PMP start: the ioreport channel announcements and the memory/Advertise exchange of the 400-odd
 * property pulls. Printing each (about 5 ms a line on the console) stretched the configuration past the monitor's
 * reply limit (run pmp-m5c1-serve), so the trace leaves them out. */
static bool rtkit_trace_bulk(u8 ep, u64 msg)
{
    u32 key = (u32)(msg >> 48);

    if (ep == 0x04)
        return key == 0x80;
    if (ep == 0x20)
        return (key >= 0x12 && key <= 0x15) || (key >= 0x32 && key <= 0x35);
    return false;
}

bool rtkit_send(rtkit_dev_t *rtk, const struct rtkit_message *msg)
{
    struct asc_message asc_msg;

    asc_msg.msg0 = msg->msg;
    asc_msg.msg1 = msg->ep;
    if (rtk->trace && !rtkit_trace_bulk(msg->ep, msg->msg))
        rtkit_printf("t=%lu ms tx ep 0x%02x msg 0x%016lx\n", ticks_to_msecs(get_ticks()), msg->ep, msg->msg);

    return asc_send(rtk->asc, &asc_msg);
}

bool rtkit_map(rtkit_dev_t *rtk, void *phys, size_t sz, u64 *dva)
{
    sz = ALIGN_UP(sz, 16384);

    if (rtk->sart) {
        if (!sart_add_allowed_region(rtk->sart, phys, sz)) {
            rtkit_printf("sart_add_allowed_region failed (%p, 0x%lx)\n", phys, sz);
            return false;
        }
        *dva = (u64)phys;
        return true;
    } else if (rtk->dart) {
        u64 iova = iova_alloc(rtk->dart_iovad, sz);
        if (!iova) {
            rtkit_printf("failed to alloc iova (size 0x%lx)\n", sz);
            return false;
        }

        if (dart_map(rtk->dart, iova, phys, sz) < 0) {
            rtkit_printf("failed to DART map %p -> 0x%lx (0x%lx)\n", phys, iova, sz);
            iova_free(rtk->dart_iovad, iova, sz);
            return false;
        }

        *dva = iova | rtk->dva_base;
        return true;
    } else {
        rtkit_printf("TODO: implement no IOMMU buffers\n");
        return false;
    }
}

bool rtkit_unmap(rtkit_dev_t *rtk, u64 dva, size_t sz)
{
    if (rtk->sart) {
        if (!sart_remove_allowed_region(rtk->sart, (void *)dva, sz))
            rtkit_printf("sart_remove_allowed_region failed (0x%lx, 0x%lx)\n", dva, sz);
        return true;
    } else if (rtk->dart) {
        dva &= ~rtk->dva_base;
        dart_unmap(rtk->dart, dva & IOVA_MASK, sz);
        iova_free(rtk->dart_iovad, dva & IOVA_MASK, sz);
        return true;
    } else {
        rtkit_printf("TODO: implement no IOMMU buffers\n");
        return false;
    }
}

bool rtkit_alloc_buffer(rtkit_dev_t *rtk, struct rtkit_buffer *bfr, size_t sz)
{
    bfr->bfr = memalign(SZ_16K, sz);
    if (!bfr->bfr) {
        rtkit_printf("unable to allocate %zu buffer\n", sz);
        return false;
    }

    sz = ALIGN_UP(sz, 16384);

    bfr->sz = sz;
    if (!rtkit_map(rtk, bfr->bfr, sz, &bfr->dva))
        goto error;

    return true;

error:
    free(bfr->bfr);
    bfr->bfr = NULL;
    return false;
}

bool rtkit_free_buffer(rtkit_dev_t *rtk, struct rtkit_buffer *bfr)
{
    if (!bfr->bfr || !is_heap(bfr->bfr))
        return true;

    if (!rtkit_unmap(rtk, bfr->dva, bfr->sz))
        return false;

    free(bfr->bfr);

    return false;
}

static bool rtkit_handle_buffer_request(rtkit_dev_t *rtk, struct rtkit_message *msg,
                                        struct rtkit_buffer *bfr)
{
    size_t n_4kpages = FIELD_GET(MSG_BUFFER_REQUEST_SIZE, msg->msg);
    size_t sz = n_4kpages << 12;
    u64 addr = FIELD_GET(MSG_BUFFER_REQUEST_IOVA, msg->msg);

    if (rtk->sram) {
        if (!addr) {
            rtkit_printf("SRAM buffers needs to be provided by the IOP\n");
            return false;
        }
        bfr->dva = addr;
        bfr->bfr = (void *)addr;
        bfr->sz = sz;
        return true;
    } else if (addr) {
        bfr->dva = addr & ~rtk->dva_base;
        bfr->sz = sz;
        bfr->bfr = dart_translate(rtk->dart, bfr->dva & IOVA_MASK);
        /* a buffer iBoot placed in a carve-out EL2's map does not have (EL2_DRAM_DENY) is refused here, not faulted on at the first access */
        if (bfr->bfr && !mmu_el2_readable((u64)bfr->bfr)) {
            rtkit_printf("pre-allocated buffer (ep 0x%x, dva 0x%lx, phys %p) is not mapped at EL2\n", msg->ep, addr, bfr->bfr);
            bfr->bfr = NULL;
        }
        if (!bfr->bfr) {
            rtkit_printf("failed to translate pre-allocated buffer (ep 0x%x, buf 0x%lx)\n", msg->ep,
                         addr);
            return false;
        } else {
            rtkit_printf("pre-allocated buffer (ep 0x%x, dva 0x%lx, phys %p)\n", msg->ep, addr,
                         bfr->bfr);
        }
        return true;

    } else {
        if (!rtkit_alloc_buffer(rtk, bfr, sz)) {
            rtkit_printf("unable to allocate buffer\n");
            return false;
        }
    }

    if (rtk->trace)
        rtkit_printf("buffer request ep 0x%02x size 0x%lx addr 0x%lx -> dva 0x%lx phys %p (reply %s)\n", msg->ep, sz,
                     addr, bfr->dva | rtk->dva_base, bfr->bfr, addr ? "none" : "sent");

    struct asc_message reply;
    reply.msg1 = msg->ep;
    reply.msg0 = FIELD_PREP(MGMT_TYPE, MSG_BUFFER_REQUEST);
    reply.msg0 |= FIELD_PREP(MSG_BUFFER_REQUEST_SIZE, n_4kpages);
    if (!addr)
        reply.msg0 |= FIELD_PREP(MSG_BUFFER_REQUEST_IOVA, bfr->dva | rtk->dva_base);
    reply.msg0 |= rtk->buf_reply_or;
    if (rtk->trace)
        rtkit_printf("t=%lu ms tx ep 0x%02x msg 0x%016lx (buffer reply)\n", ticks_to_msecs(get_ticks()), msg->ep, reply.msg0);

    if (!asc_send(rtk->asc, &reply)) {
        rtkit_printf("unable to send buffer reply\n");
        rtkit_free_buffer(rtk, bfr);
        goto error;
    }

    return true;

error:
    return false;
}

static void rtkit_crashed(rtkit_dev_t *rtk)
{
    struct crashlog_hdr *hdr = rtk->crashlog_bfr.bfr;
    rtk->crashed = true;

    rtkit_printf("IOP crashed!\n");

    if (hdr->type != 'CLHE') {
        rtkit_printf("bad crashlog header 0x%x @ %p\n", hdr->type, hdr);
        return;
    }

    struct crashlog_entry *p = (void *)(hdr + 1);

    rtkit_printf("== CRASH INFO ==\n");
    while (p->type != 'CLHE') {
        if (rtk->trace) {
            /* every entry: its tag, length and the payload as text where it is text, so a panic string of a kind
             * this code has no case for is still read (run pmp-m5c1-alloc: ten entries, none of them 'Cstr') */
            char text[193];
            u32 n = p->len > sizeof(*p) ? p->len - sizeof(*p) : 0, k = 0;

            for (u32 i = 0; i < n && k < sizeof(text) - 1; i++) {
                u8 c = p->payload[i];

                if (c >= 0x20 && c <= 0x7e)
                    text[k++] = c;
                else if (k && text[k - 1] != '.')
                    text[k++] = '.';
            }
            text[k] = 0;
            rtkit_printf("  %c%c%c%c len 0x%x w0 0x%08x w1 0x%08x: %s\n", (p->type >> 24) & 0xff, (p->type >> 16) & 0xff,
                         (p->type >> 8) & 0xff, p->type & 0xff, p->len, n >= 4 ? *(u32 *)p->payload : 0,
                         n >= 8 ? *(u32 *)(p->payload + 4) : 0, text);
            if (p->type == 'Crg8' || p->type == 'Ccst' || p->type == 'Csta' || p->type == 'CasC')
                for (u32 i = 0; i + 32 <= n; i += 32) /* the register and stack entries as 64-bit words */
                    rtkit_printf("    +%03x %016lx %016lx %016lx %016lx\n", i, *(u64 *)(p->payload + i),
                                 *(u64 *)(p->payload + i + 8), *(u64 *)(p->payload + i + 16),
                                 *(u64 *)(p->payload + i + 24));
        } else {
            switch (p->type) {
                case 'Cstr':
                    rtkit_printf("  Message %d: %s\n", p->payload[0], &p->payload[4]);
                    break;
                default:
                    rtkit_printf("  0x%x\n", p->type);
                    break;
            }
        }
        if (p->len < sizeof(*p) || (u8 *)p + p->len >= (u8 *)hdr + rtk->crashlog_bfr.sz - sizeof(*p))
            break;
        p = ((void *)p) + p->len;
    }
}

void rtkit_set_quiet(rtkit_dev_t *rtk, bool quiet)
{
    rtk->quiet = quiet;
}

bool rtkit_can_recv(rtkit_dev_t *rtk)
{
    if (rtk->crashed)
        return false;

    return asc_can_recv(rtk->asc);
}

int rtkit_recv(rtkit_dev_t *rtk, struct rtkit_message *msg)
{
    struct asc_message asc_msg;
    bool ok = true;

    if (rtk->crashed)
        return -1;

    while (asc_recv(rtk->asc, &asc_msg)) {
        if (asc_msg.msg1 >= 0x100) {
            rtkit_printf("WARNING: received message for invalid endpoint %x >= 0x100\n",
                         asc_msg.msg1);
            continue;
        }

        msg->msg = asc_msg.msg0;
        msg->ep = (u8)asc_msg.msg1;
        if (rtk->trace && !rtkit_trace_bulk(msg->ep, msg->msg))
            rtkit_printf("t=%lu ms rx ep 0x%02x msg 0x%016lx\n", ticks_to_msecs(get_ticks()), msg->ep, msg->msg);

        /* if this is an app message we can just forward it to the caller */
        if (msg->ep >= 0x20)
            return 1;

        u32 msgtype = FIELD_GET(MGMT_TYPE, msg->msg);
        switch (msg->ep) {
            case RTKIT_EP_MGMT:
                switch (msgtype) {
                    case MGMT_MSG_IOP_PWR_STATE_ACK:
                        rtk->iop_power = FIELD_GET(MGMT_PWR_STATE, msg->msg);
                        break;
                    case MGMT_MSG_AP_PWR_STATE_ACK:
                        rtk->ap_power = FIELD_GET(MGMT_PWR_STATE, msg->msg);
                        break;
                    default:
                        rtkit_printf("unknown management message %x\n", msgtype);
                }
                break;
            case RTKIT_EP_SYSLOG:
                switch (msgtype) {
                    case MSG_BUFFER_REQUEST:
                        ok = ok && rtkit_handle_buffer_request(rtk, msg, &rtk->syslog_bfr);
                        break;
                    case MSG_SYSLOG_INIT:
                        rtk->syslog_cnt = FIELD_GET(MSG_SYSLOG_INIT_COUNT, msg->msg);
                        rtk->syslog_size = FIELD_GET(MSG_SYSLOG_INIT_ENTRYSIZE, msg->msg);
                        break;
                    case MSG_SYSLOG_LOG:
                        if (rtk->trace && rtk->syslog_bfr.bfr) { /* the PMP's own log lines, bounded by the buffer */
                            u64 index = FIELD_GET(MSG_SYSLOG_LOG_INDEX, msg->msg);
                            u64 stride = rtk->syslog_size + sizeof(struct syslog_log);
                            char line[161];
                            u32 k = 0;

                            if (stride && (index + 1) * stride <= rtk->syslog_bfr.sz) {
                                const struct syslog_log *log = rtk->syslog_bfr.bfr + stride * index;

                                for (u32 i = 0; i < rtk->syslog_size && k < sizeof(line) - 1 && log->msg[i]; i++)
                                    line[k++] = log->msg[i] >= 0x20 && log->msg[i] <= 0x7e ? log->msg[i] : ' ';
                                line[k] = 0;
                                rtkit_printf("syslog: [%.24s] %s\n", log->context, line);
                            }
                        }
#ifdef RTKIT_SYSLOG
                    {
                        u64 index = FIELD_GET(MSG_SYSLOG_LOG_INDEX, msg->msg);
                        u64 stride = rtk->syslog_size + sizeof(struct syslog_log);
                        struct syslog_log *log = rtk->syslog_bfr.bfr + stride * index;
                        rtkit_printf("syslog: [%s]%s", log->context, log->msg);
                        if (!rtk->quiet && log->msg[strlen(log->msg) - 1] != '\n')
                            printf("\n");
                    }
#endif
                        if (!asc_send(rtk->asc, &asc_msg))
                            rtkit_printf("failed to ack syslog\n");
                        break;
                    default:
                        rtkit_printf("unknown syslog message %x\n", msgtype);
                }
                break;
            case RTKIT_EP_CRASHLOG:
                switch (msgtype) {
                    case MSG_BUFFER_REQUEST:
                        if (!rtk->crashlog_bfr.bfr) {
                            ok = ok && rtkit_handle_buffer_request(rtk, msg, &rtk->crashlog_bfr);
                        } else {
                            rtkit_crashed(rtk);
                            return -1;
                        }
                        break;
                    default:
                        rtkit_printf("unknown crashlog message %x\n", msgtype);
                }
                break;
            case RTKIT_EP_IOREPORT:
                switch (msgtype) {
                    case MSG_BUFFER_REQUEST:
                        ok = ok && rtkit_handle_buffer_request(rtk, msg, &rtk->ioreport_bfr);
                        break;
                    /* unknown but must be ACKed */
                    case 0x8:
                    case 0xc:
                        if (!rtkit_send(rtk, msg))
                            rtkit_printf("unable to ACK unknown ioreport message\n");
                        break;
                    default:
                        rtkit_printf("unknown ioreport message %x\n", msgtype);
                }
                break;
            case RTKIT_EP_OSLOG:
                rtkit_printf("unknown oslog message %lx\n", msg->msg);
                break;
            default:
                /* Endpoint 0x07 is the firmware's "analytics" endpoint. Its inbound handler (t6050pmp vendor function
                 * of the analysed build; the live build's text is 0x1f54 lower there) takes a buffer reply only
                 * with bits 55:54 = 01: the request word with bit 54 set, the address in the low 44 bits and the
                 * unit in bits 53:52 (1 = 4 KiB pages). The plain type-1 echo that crashlog and ioreport accept is
                 * dropped, and the power-up walk then waits in the analytics client for ever: the live SRAM after
                 * the stall (run pmp-m5c1-pmgr) shows the power manager in client 6 of 6, the endpoint-7 object,
                 * with no buffer address or size stored. Bits 55:54 = 10 announce a record {index bits 47:32};
                 * 11 with the index hands it back. */
                if (rtk->boot_all && msg->ep == 0x07 && msgtype == MSG_BUFFER_REQUEST && !rtk->misc_bfr[msg->ep].bfr) {
                    rtk->buf_reply_or = BIT(54);
                    ok = ok && rtkit_handle_buffer_request(rtk, msg, &rtk->misc_bfr[msg->ep]);
                    rtk->buf_reply_or = 0;
                    break;
                }
                if (rtk->boot_all && msg->ep == 0x07 && ((msg->msg >> 54) & 3) == 2) {
                    struct rtkit_message ack = {.ep = 0x07, .msg = (msg->msg & 0x0000ffff00000000ULL) | (3ULL << 54)};

                    if (!rtkit_send(rtk, &ack))
                        rtkit_printf("unable to hand back analytics record\n");
                    break;
                }
                rtkit_printf("message to unknown system endpoint 0x%02x: %lx\n", msg->ep, msg->msg);
        }

        if (!ok) {
            rtkit_printf("failed to handle system message 0x%02x: %lx\n", msg->ep, msg->msg);
            return -1;
        }
    }

    return 0;
}

bool rtkit_start_ep(rtkit_dev_t *rtk, u8 ep)
{
    struct asc_message msg;

    if (rtk->boot_all && ep >= 0x20 && ep < 0x40) {
        if (rtk->app_started & (1U << (ep - 0x20)))
            return true;
        rtk->app_started |= 1U << (ep - 0x20);
    }
    msg.msg0 = FIELD_PREP(MGMT_TYPE, MGMT_MSG_START_EP);
    msg.msg0 |= MGMT_MSG_START_EP_FLAG;
    msg.msg0 |= FIELD_PREP(MGMT_MSG_START_EP_IDX, ep);
    msg.msg1 = RTKIT_EP_MGMT;

    if (!asc_send(rtk->asc, &msg)) {
        rtkit_printf("unable to start endpoint 0x%02x\n", ep);
        return false;
    }

    return true;
}

bool rtkit_can_send(rtkit_dev_t *rtk)
{
    return asc_can_send(rtk->asc);
}

/* rtkit_boot's body. timeout_us 0: no deadline (rtkit_boot, unchanged for every existing caller). Otherwise a deadline of
 * timeout_us from entry ends the endpoint-map loop and the IOP power wait, which has no other bound; the HELLO and each
 * endpoint-map receive keep their 1 s asc_recv_timeout. */
static bool rtkit_boot_deadline(rtkit_dev_t *rtk, u64 timeout_us)
{
    struct asc_message msg;
    bool bounded = timeout_us != 0;
    u64 deadline = bounded ? timeout_calculate(timeout_us > 0xffffffffULL ? 0xffffffffU : (u32)timeout_us) : 0;

    /* boot the IOP if it isn't already */
    asc_cpu_start(rtk->asc);
    /* can be sent unconditionally to wake up a possibly sleeping IOP */
    msg.msg0 = FIELD_PREP(MGMT_TYPE, MGMT_MSG_IOP_PWR_STATE) |
               FIELD_PREP(MGMT_PWR_STATE, RTKIT_POWER_INIT);
    msg.msg1 = RTKIT_EP_MGMT;
    if (!asc_send(rtk->asc, &msg)) {
        rtkit_printf("unable to send wakeup message\n");
        return false;
    }

    if (!asc_recv_timeout(rtk->asc, &msg, USEC_PER_SEC)) {
        rtkit_printf("did not receive HELLO\n");
        return false;
    }

    if (msg.msg1 != RTKIT_EP_MGMT) {
        rtkit_printf("expected HELLO but got message for EP 0x%x", msg.msg1);
        return false;
    }

    u32 msgtype;
    msgtype = FIELD_GET(MGMT_TYPE, msg.msg0);
    if (msgtype != MGMT_MSG_HELLO) {
        rtkit_printf("expected HELLO but got message with type 0x%02x", msgtype);

        return false;
    }

    u32 min_ver, max_ver, want_ver;
    min_ver = FIELD_GET(MGMT_MSG_HELLO_MINVER, msg.msg0);
    max_ver = FIELD_GET(MGMT_MSG_HELLO_MAXVER, msg.msg0);
    want_ver = min(RTKIT_MAX_VERSION, max_ver);

    if (min_ver > RTKIT_MAX_VERSION || max_ver < RTKIT_MIN_VERSION) {
        rtkit_printf("supported versions [%d,%d] must overlap versions [%d,%d]\n",
                     RTKIT_MIN_VERSION, RTKIT_MAX_VERSION, min_ver, max_ver);
        return false;
    }

    rtkit_printf("booting with version %d\n", want_ver);

    msg.msg0 = FIELD_PREP(MGMT_TYPE, MGMT_MSG_HELLO_ACK);
    msg.msg0 |= FIELD_PREP(MGMT_MSG_HELLO_MINVER, want_ver);
    msg.msg0 |= FIELD_PREP(MGMT_MSG_HELLO_MAXVER, want_ver);
    msg.msg1 = RTKIT_EP_MGMT;
    if (!asc_send(rtk->asc, &msg)) {
        rtkit_printf("couldn't send HELLO ack\n");
        return false;
    }

    bool has_crashlog = false;
    bool has_debug = false;
    bool has_ioreport = false;
    bool has_syslog = false;
    bool has_oslog = false;
    bool got_epmap = false;
    u32 unknown_eps = 0; /* bit n: announced system endpoint n (< 0x10) this code has no handler for */
    while (!got_epmap) {
        if (bounded && timeout_expired(deadline)) {
            rtkit_printf("deadline expired while waiting for endpoint map\n");
            return false;
        }
        if (!asc_recv_timeout(rtk->asc, &msg, USEC_PER_SEC)) {
            rtkit_printf("couldn't receive message while waiting for endpoint map\n");
            return false;
        }

        if (msg.msg1 != RTKIT_EP_MGMT) {
            rtkit_printf("expected management message while waiting for endpoint map but got "
                         "message for endpoint 0x%x\n",
                         msg.msg1);
            return false;
        }

        msgtype = FIELD_GET(MGMT_TYPE, msg.msg0);
        if (msgtype != MGMT_MSG_EPMAP) {
            rtkit_printf("expected endpoint map message but got 0x%x instead\n", msgtype);
            return false;
        }

        u32 bitmap = FIELD_GET(MGMT_MSG_EPMAP_BITMAP, msg.msg0);
        u32 base = FIELD_GET(MGMT_MSG_EPMAP_BASE, msg.msg0);
        if (rtk->trace)
            rtkit_printf("epmap base %u bitmap 0x%08x (msg 0x%016lx)\n", base, bitmap, msg.msg0);
        for (unsigned int i = 0; i < 32; i++) {
            if (bitmap & (1U << i)) {
                u8 ep_idx = 32 * base + i;

                if (ep_idx >= 0x20) {
                    if (ep_idx < 0x40)
                        rtk->app_eps |= 1U << (ep_idx - 0x20);
                    continue;
                }
                switch (ep_idx) {
                    case RTKIT_EP_CRASHLOG:
                        has_crashlog = true;
                        break;
                    case RTKIT_EP_DEBUG:
                        has_debug = true;
                        break;
                    case RTKIT_EP_IOREPORT:
                        has_ioreport = true;
                        break;
                    case RTKIT_EP_SYSLOG:
                        has_syslog = true;
                        break;
                    case RTKIT_EP_OSLOG:
                        has_oslog = true;
                    case RTKIT_EP_MGMT:
                        break;
                    default:
                        rtkit_printf("unknown system endpoint 0x%02x\n", ep_idx);
                        if (ep_idx < 0x10)
                            unknown_eps |= 1U << ep_idx;
                }
            }
        }

        if (msg.msg0 & MGMT_MSG_EPMAP_DONE)
            got_epmap = true;

        msg.msg0 = FIELD_PREP(MGMT_TYPE, MGMT_MSG_EPMAP_REPLY);
        msg.msg0 |= FIELD_PREP(MGMT_MSG_EPMAP_BASE, base);
        if (got_epmap)
            msg.msg0 |= MGMT_MSG_EPMAP_REPLY_DONE;
        else
            msg.msg0 |= MGMT_MSG_EPMAP_REPLY_MORE;

        msg.msg1 = RTKIT_EP_MGMT;

        if (!asc_send(rtk->asc, &msg)) {
            rtkit_printf("couldn't reply to endpoint map\n");
            return false;
        }
    }

    /* start all required system endpoints */
    if (has_debug && !rtkit_start_ep(rtk, RTKIT_EP_DEBUG))
        return false;
    if (has_crashlog && !rtkit_start_ep(rtk, RTKIT_EP_CRASHLOG))
        return false;
    if (has_syslog && !rtkit_start_ep(rtk, RTKIT_EP_SYSLOG))
        return false;
    if (has_ioreport && !rtkit_start_ep(rtk, RTKIT_EP_IOREPORT))
        return false;
    if (has_oslog && !rtkit_start_ep(rtk, RTKIT_EP_OSLOG))
        return false;

    bool ap_sent = false;
    if (rtk->boot_all) {
        /* Run pmp-m5c1-early20: with endpoint 0x07 ("analytics" in the firmware's endpoint table) started, the PMP
         * took its 0x2000 buffer and then processed nothing more, neither START_EP 0x20 nor AP power. The firmware
         * runs an endpoint's start callback inside its management task (vendor function -> vendor function), so a
         * callback that waits on the host stalls every later management message. Unknown endpoints stay unstarted
         * (the Linux behaviour) until the analytics protocol is known. */
        for (u8 ep = 1; RTKIT_START_UNKNOWN_EPS && ep < 0x10; ep++)
            if (unknown_eps & (1U << ep)) {
                rtkit_printf("starting unknown system endpoint 0x%02x\n", ep);
                if (!rtkit_start_ep(rtk, ep))
                    return false;
            }
        /* RTBuddy starts every announced endpoint in the roll call, application endpoints included, before any
         * power message. Runs pmp-m5c1-ep20 / pmp-m5b-iopreq: with 0x20 not started the PMP acked neither AP power
         * nor a repeated IOP power request, and a START_EP of 0x20 sent 10 s later drew no MEM_INIT; the reading is
         * that its management task blocks in the power-on path, where the init task sends MEM_INIT on 0x20. */
        for (u8 i = 0; i < 32; i++)
            if (rtk->app_eps & (1U << i)) {
                rtkit_printf("t=%lu ms starting application endpoint 0x%02x ahead of AP power\n",
                             ticks_to_msecs(get_ticks()), 0x20 + i);
                if (!rtkit_start_ep(rtk, 0x20 + i))
                    return false;
            }
        msg.msg0 = FIELD_PREP(MGMT_TYPE, MGMT_MSG_AP_PWR_STATE) | FIELD_PREP(MGMT_PWR_STATE, RTKIT_POWER_ON);
        msg.msg1 = RTKIT_EP_MGMT;
        if (!asc_send(rtk->asc, &msg)) {
            rtkit_printf("unable to send AP power message\n");
            return false;
        }
        rtkit_printf("t=%lu ms AP power ON sent ahead of the IOP power ack\n", ticks_to_msecs(get_ticks()));
        ap_sent = true;
#if defined(PMP_M5C)
        /* the endpoint-0x20 pump takes over at once: a firmware request on 0x20 read by the wait below would be
         * dropped; the power acks arrive through the pump's rtkit_recv and show in the trace */
        return true;
#endif
    }

    while (rtk->iop_power != RTKIT_POWER_ON) {
        struct rtkit_message rtk_msg;
        int ret = rtkit_recv(rtk, &rtk_msg);
        if (ret == 1)
            rtkit_printf("unexpected message to non-system endpoint 0x%02x during boot: %lx\n",
                         rtk_msg.ep, rtk_msg.msg);
        else if (ret < 0)
            return false;
        if (bounded && rtk->iop_power != RTKIT_POWER_ON && timeout_expired(deadline)) {
            rtkit_printf("IOP did not reach power state ON before the deadline (0x%x)\n", rtk->iop_power);
            if (rtk->trace) {
                const struct rtkit_buffer *b[3] = {&rtk->crashlog_bfr, &rtk->syslog_bfr, &rtk->ioreport_bfr};
                static const char *const bn[3] = {"crashlog", "syslog", "ioreport"};

                for (int i = 0; i < 3; i++) {
                    const u8 *p = b[i]->bfr;

                    rtkit_printf("%s buffer dva 0x%lx phys %p size 0x%lx\n", bn[i], b[i]->dva, b[i]->bfr, b[i]->sz);
                    if (p && b[i]->sz >= 32)
                        rtkit_printf("%s head %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n", bn[i],
                                     p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11], p[12],
                                     p[13], p[14], p[15]);
                }
            }
            return false;
        }
    }

    if (ap_sent)
        return true;

    /* this enables syslog */
    msg.msg0 =
        FIELD_PREP(MGMT_TYPE, MGMT_MSG_AP_PWR_STATE) | FIELD_PREP(MGMT_PWR_STATE, RTKIT_POWER_ON);
    msg.msg1 = RTKIT_EP_MGMT;
    if (!asc_send(rtk->asc, &msg)) {
        rtkit_printf("unable to send AP power message\n");
        return false;
    }

    return true;
}

bool rtkit_boot(rtkit_dev_t *rtk)
{
    return rtkit_boot_deadline(rtk, 0);
}

bool rtkit_boot_bounded(rtkit_dev_t *rtk, u64 timeout_us)
{
    return rtkit_boot_deadline(rtk, timeout_us);
}

static bool rtkit_switch_power_state(rtkit_dev_t *rtk, enum rtkit_power_state target)
{
    struct asc_message msg;

    if (rtk->crashed)
        return false;

    /* AP power should always go to QUIESCED, otherwise rebooting doesn't work */
    msg.msg0 = FIELD_PREP(MGMT_TYPE, MGMT_MSG_AP_PWR_STATE) |
               FIELD_PREP(MGMT_PWR_STATE, RTKIT_POWER_QUIESCED);
    msg.msg1 = RTKIT_EP_MGMT;
    if (!asc_send(rtk->asc, &msg)) {
        rtkit_printf("unable to send shutdown message\n");
        return false;
    }

    while (rtk->ap_power != RTKIT_POWER_QUIESCED) {
        struct rtkit_message rtk_msg;
        int ret = rtkit_recv(rtk, &rtk_msg);

        if (ret > 0) {
            rtkit_printf("unexpected message to non-system endpoint 0x%02x during shutdown: %lx\n",
                         rtk_msg.ep, rtk_msg.msg);
            continue;
        } else if (ret < 0) {
            rtkit_printf("IOP died during shutdown\n");
            return false;
        }
    }

    msg.msg0 = FIELD_PREP(MGMT_TYPE, MGMT_MSG_IOP_PWR_STATE) | FIELD_PREP(MGMT_PWR_STATE, target);
    if (!asc_send(rtk->asc, &msg)) {
        rtkit_printf("unable to send shutdown message\n");
        return false;
    }

    while (rtk->iop_power != target) {
        struct rtkit_message rtk_msg;
        int ret = rtkit_recv(rtk, &rtk_msg);

        if (ret > 0) {
            rtkit_printf("unexpected message to non-system endpoint 0x%02x during shutdown: %lx\n",
                         rtk_msg.ep, rtk_msg.msg);
            continue;
        } else if (ret < 0) {
            rtkit_printf("IOP died during shutdown\n");
            return false;
        }
    }

    return true;
}

bool rtkit_quiesce(rtkit_dev_t *rtk)
{
    return rtkit_switch_power_state(rtk, RTKIT_POWER_QUIESCED);
}

bool rtkit_sleep(rtkit_dev_t *rtk)
{
    int ret = rtkit_switch_power_state(rtk, RTKIT_POWER_SLEEP);
    if (ret < 0)
        return ret;

    asc_cpu_stop(rtk->asc);
    return 0;
}
