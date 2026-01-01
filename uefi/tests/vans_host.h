// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host adapter between the OpenBootNvmeDxe test and the real EL2 mediator (openboot/src/nvme_med*.c) over the fake ANS of
 * tests/dbg_host/fake_ans.c. The DXE's MMIO accesses to the vANS window are routed here; a "disk" answers READ commands the way
 * the controller would (data into the guest buffers, a hardware completion), and the completion walk runs at the start of every
 * access, like EL2's exit poll. Guest memory is host memory: a guest physical address is a host pointer.
 * Plain C types only: this header is included by the EDK2-flavoured test, the .c by the openboot-flavoured objects. */
#ifndef VANS_HOST_H
#define VANS_HOST_H

#include <stdint.h>

struct vans_host_stats {
    uint32_t n_submit;    /* commands the fake hardware received (IO only: guest admin commands never reach it) */
    uint32_t n_read;      /* of them READ */
    uint32_t n_nonread;   /* of them any other opcode */
    uint32_t last_pages;  /* pages of the last READ (PRP1 page counts as one) */
    uint32_t resets;      /* vANS resets */
    uint32_t dxe_wref;    /* VANS_GSTAT_DXE_WREF as the guest wrote it */
    uint32_t admin;       /* guest admin commands answered by the mediator */
    uint32_t bad_dma;
    uint32_t bad_tag;
    int iosq_on, iocq_on, spi_level;
    uint32_t csts;
};

/* disk: lba_bytes * nsze bytes, owned by the caller. A fresh mediator per call. hang: the fake hardware never completes. */
void vans_host_init(const uint8_t *disk, uint32_t lba_bytes, uint64_t nsze);
void vans_host_set_hang(int hang);
void vans_host_corrupt_magic(uint32_t magic);
void vans_host_corrupt_version(uint32_t version);
void vans_host_set_window(uint64_t first, uint64_t last);
uint64_t vans_host_read(uint32_t off, uint32_t size);
void vans_host_write(uint32_t off, uint32_t size, uint64_t val);
void vans_host_stats_get(struct vans_host_stats *s);

#endif
