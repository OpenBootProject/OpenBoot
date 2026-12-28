/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obans core: the only things the core takes from its environment. Plain C99, no kernel headers, no globals, no print.
 * The Storport glue (and the host tests) provide MMIO and a delay through struct obans_os; the types and the barriers below
 * can be overridden by a build that has its own (define OBANS_OWN_TYPES, OBANS_NO_STRING_H, OBANS_RMB, OBANS_WMB first). */
#ifndef OBANS_OS_H
#define OBANS_OS_H

#ifndef OBANS_OWN_TYPES
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#endif

#ifndef OBANS_NO_STRING_H
#include <string.h> /* memcpy, memset, memcmp: the only library calls of the core */
#endif

/* The vANS window and the queues are in memory the mediator at EL2 writes and reads. The glue's wr32 must be a device write that is
 * ordered after earlier normal-memory stores (the core issues OBANS_WMB before every doorbell, so a plain MMIO store is enough). */
#ifndef OBANS_RMB
#define OBANS_RMB() __atomic_thread_fence(__ATOMIC_ACQUIRE) /* after reading a CQE phase, before the rest of the entry */
#endif
#ifndef OBANS_WMB
#define OBANS_WMB() __atomic_thread_fence(__ATOMIC_RELEASE) /* after filling an SQE or a PRP list, before the doorbell */
#endif

/* The tag bitmap and the refused-write count are the only words two submitters change at once when the glue uses obans_scsi_prepare outside its lock
 * (obans.h, locking contract). A build that does so defines the three as atomic operations; the default is plain C for one thread or one lock. */
#ifndef OBANS_CAS32
#define OBANS_CAS32(p, was, now) (*(p) == (was) ? (*(p) = (now), true) : false) /* true: *p was `was` and is `now` */
#define OBANS_AND32(p, m) ((void)(*(p) &= (m)))
#endif
#ifndef OBANS_CAS64
#define OBANS_CAS64(p, was, now) (*(p) == (was) ? (*(p) = (now), true) : false)
#define OBANS_AND64(p, m) ((void)(*(p) &= (m)))
#define OBANS_INC32(p) ((void)++*(p))
#endif

/* NVMe WRITE and FLUSH exist only on a positive marker a write build defines; the mediator's rule (nvme_med.c). Two profiles carry the code:
 *   OBANS_WRITE_GATE_ID="<id>"  the gated write build (a development package: the id is in the binary, the INF and the package directory name);
 *   OBANS_RELEASE=1             the release profile: one package for every machine, no id, no address. Whether a write is ever sent is decided only by
 *                               the EL2 info page (VANS_INFO_WRITE_ENABLED and the window it carries); a machine whose slot gives no window leaves the
 *                               flag clear and every WRITE and FLUSH is refused before a doorbell.
 * NVME_NO_WRITE=1 beats both, and the two markers exclude each other. */
#if defined(OBANS_RELEASE) && defined(OBANS_WRITE_GATE_ID)
#error "OBANS_RELEASE and OBANS_WRITE_GATE_ID are two different profiles"
#endif
#if !defined(NVME_NO_WRITE) && (defined(OBANS_WRITE_GATE_ID) || defined(OBANS_RELEASE))
#define OBANS_WRITE_BUILD 1
#else
#define OBANS_WRITE_BUILD 0
#endif

#endif
