/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef RTKIT_H
#define RTKIT_H

#include "asc.h"
#include "dart.h"
#include "iova.h"
#include "sart.h"
#include "types.h"

typedef struct rtkit_dev rtkit_dev_t;

struct rtkit_message {
    u8 ep;
    u64 msg;
};

struct rtkit_buffer {
    void *bfr;
    u64 dva;
    size_t sz;
};

rtkit_dev_t *rtkit_init(const char *name, asc_dev_t *asc, dart_dev_t *dart,
                        iova_domain_t *dart_iovad, sart_dev_t *sart, bool sram);
bool rtkit_quiesce(rtkit_dev_t *rtk);
bool rtkit_sleep(rtkit_dev_t *rtk);
void rtkit_free(rtkit_dev_t *rtk);

bool rtkit_start_ep(rtkit_dev_t *rtk, u8 ep);
bool rtkit_boot(rtkit_dev_t *rtk);
/* rtkit_boot with a deadline of timeout_us on the endpoint-map and IOP power waits (the power wait has none in rtkit_boot,
 * rtkit.c rtkit_boot); false on expiry. timeout_us 0 is rtkit_boot itself. Added for the bounded SMC init (design D§5.1.3). */
bool rtkit_boot_bounded(rtkit_dev_t *rtk, u64 timeout_us);
/* asc_can_send(rtk->asc): the A2I mailbox has room now, so rtkit_send will not enter asc_send's 200 ms full poll */
bool rtkit_can_send(rtkit_dev_t *rtk);

bool rtkit_can_recv(rtkit_dev_t *rtk);
void rtkit_set_quiet(rtkit_dev_t *rtk, bool quiet); /* true: rtkit_printf prints nothing for this device */

int rtkit_recv(rtkit_dev_t *rtk, struct rtkit_message *msg);
bool rtkit_send(rtkit_dev_t *rtk, const struct rtkit_message *msg);

bool rtkit_map(rtkit_dev_t *rtk, void *phys, size_t sz, u64 *dva);
bool rtkit_unmap(rtkit_dev_t *rtk, u64 dva, size_t sz);

bool rtkit_alloc_buffer(rtkit_dev_t *rtk, struct rtkit_buffer *bfr, size_t sz);
bool rtkit_free_buffer(rtkit_dev_t *rtk, struct rtkit_buffer *bfr);

#endif
