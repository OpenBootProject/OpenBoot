/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The command policy of nvme.c (pure). nvme_exec_command, the single submit point, asks it before it copies a command to the queue.
 * 0x01 is CREATE_SQ on the admin queue and WRITE on the IO queue, so the queue kind is part of the decision.
 * Admin queue, every build: exactly the commands nvme_init, nvme_shutdown and nvme_identify_ns send.
 * IO queue: an NVME_NO_WRITE image sends READ only (nvme_nowrite_allows); a write image READ, WRITE and FLUSH (nvme_write_allows). */
#ifndef NVME_POLICY_H
#define NVME_POLICY_H

#include "types.h"

#define NVME_POLICY_ADMIN_DELETE_SQ 0x00
#define NVME_POLICY_ADMIN_CREATE_SQ 0x01
#define NVME_POLICY_ADMIN_DELETE_CQ 0x04
#define NVME_POLICY_ADMIN_CREATE_CQ 0x05
#define NVME_POLICY_ADMIN_IDENTIFY  0x06
#define NVME_POLICY_IO_READ         0x02
#define NVME_POLICY_IO_WRITE        0x01
#define NVME_POLICY_IO_FLUSH        0x00

static inline bool nvme_admin_allows(u8 opcode)
{
    switch (opcode) {
        case NVME_POLICY_ADMIN_DELETE_SQ:
        case NVME_POLICY_ADMIN_CREATE_SQ:
        case NVME_POLICY_ADMIN_DELETE_CQ:
        case NVME_POLICY_ADMIN_CREATE_CQ:
        case NVME_POLICY_ADMIN_IDENTIFY:
            return true;
        default:
            return false;
    }
}

static inline bool nvme_nowrite_allows(bool adminq, u8 opcode)
{
    return adminq ? nvme_admin_allows(opcode) : opcode == NVME_POLICY_IO_READ;
}

static inline bool nvme_write_allows(bool adminq, u8 opcode)
{
    if (adminq)
        return nvme_admin_allows(opcode);
    return opcode == NVME_POLICY_IO_READ || opcode == NVME_POLICY_IO_WRITE || opcode == NVME_POLICY_IO_FLUSH;
}

#endif
