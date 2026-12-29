// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Stub of the vendor data of the GPU kernel-mode driver.
 *
 * The public tree does not contain vendor-compiled or captured instruction data: the compute kernels (store, iota, copy),
 * the ESL helper program and tail block, the store-kernel mirror of a macOS resource and the clear-pass templates come from a vendor
 * compiler or from captures of the vendor driver. This header provides the same symbols, zero-filled, and AGX_VENDOR_DATA 0. The
 * code paths that need the data check AGX_VENDOR_DATA and report "not supplied": agx_kernel_shader() returns 0 for store, iota and copy (addk and mulk are the project's own assembly and stay in agx_chan.c), agx_esl_min_block()
 * and agx_clr_build() return AGX_EUNRESOLVED. To run those paths, replace this file with one that defines AGX_VENDOR_DATA 1 and
 * the arrays (from your own captures, or kernels built with openboot-windows-drivers/tools/agx3c), see openboot-windows-drivers/drivers/gpu/agxkmd/README.md.
 */
#ifndef AGX_VENDOR_DATA_H
#define AGX_VENDOR_DATA_H
#include <stdint.h>

#define AGX_VENDOR_DATA 0

static const uint8_t esl_helper[0x100] = {0};
static const uint8_t esl_tail[56] = {0};
static const uint8_t store_shader[20] = {0};
static const uint8_t iota_shader[16] = {0};
static const uint8_t copy_shader[32] = {0};
static const uint8_t copy_cprog[8] = {0};

/* the store-kernel mirror of a macOS resource (agx_store_mirror.h in a full tree) */
static const uint8_t mir_abi[1] = {0};
static const uint8_t mir_heap[1] = {0};
static const struct { uint32_t off, len; } mir_out_runs[1] = {{0, 0}};
static const uint8_t mir_out[1] = {0};

#endif
