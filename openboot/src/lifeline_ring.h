/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The lifeline log ring's boot-time handling, without the cores' system registers (lifeline.c has those), so a host test can run it. */

#ifndef LIFELINE_RING_H
#define LIFELINE_RING_H

#include "lifeline.h"
#include "types.h"

/* Adopts the carveout: detaches, takes the generation after the one found (1 for a ring that is not ours), clears it, attaches it empty. It
 * destroys whatever the previous boot logged: call lifeline_ring_dump_previous or lifeline_ring_boot first. */
void lifeline_ring_init(lifeline_log_t *h);

/* The tail of the previous boot's log (up to one ring) through emit, framed by two lines, then the ring is re-attached empty for the next
 * generation. Returns true when there was a log to print. Detached while it prints, so the printing is not logged into what it reads. */
bool lifeline_ring_dump_previous(lifeline_log_t *h, void (*emit)(const void *buf, size_t len));

/* The one call openboot_main makes: the previous boot's tail first, then the init. The other way round prints nothing, ever. */
void lifeline_ring_boot(lifeline_log_t *h, void (*emit)(const void *buf, size_t len));

#endif
