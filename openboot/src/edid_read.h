/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Pure planner for reading a whole EDID over I2C-over-AUX (VESA E-DDC): the chunk / segment / offset of every request, the
 * block checksum and the extension-block count. No MMIO, no globals: `tb dpaux` (tbmon_w.c) runs the requests through its own
 * AUX transfer.
 *
 * Layout of one 128-byte block b: segment b / 2 (E-DDC segment pointer, I2C address 0x30, one data byte = the segment number,
 * written before every read of a segment other than 0 because the pointer is cleared by a stop), byte offset (b & 1) * 128 +
 * chunk * 16 written to I2C address 0x50, then a 16-byte read at 0x50 (the DP AUX payload limit).
 */

#ifndef EDID_READ_H
#define EDID_READ_H

#include <stdint.h>

#define EDID_BLOCK 128u
#define EDID_CHUNK 16u
#define EDID_CHUNKS_PER_BLOCK (EDID_BLOCK / EDID_CHUNK)
#define EDID_MAX_EXT 7u /* 1 + 7 blocks = 1024 bytes */
#define EDID_MAX_BLOCKS (1u + EDID_MAX_EXT)
#define EDID_I2C_DATA 0x50u
#define EDID_I2C_SEG 0x30u

enum edid_req_kind {
	EDID_REQ_SEG_WR = 0, /* write one byte (the segment number) to 0x30 */
	EDID_REQ_RD = 1,     /* write `offset` to 0x50, then read `len` bytes from 0x50 */
};

struct edid_req {
	uint8_t kind; /* enum edid_req_kind */
	uint8_t i2c;  /* the I2C address the data transfer goes to */
	uint8_t segment;
	uint8_t offset; /* RD: the offset byte; SEG_WR: 0 */
	uint8_t len;    /* RD: bytes to read; SEG_WR: 1 */
};

/* extension blocks to read from byte 126 of block 0, capped at EDID_MAX_EXT */
static inline unsigned edid_ext_count(const uint8_t *block0)
{
	return block0[126] > EDID_MAX_EXT ? EDID_MAX_EXT : block0[126];
}

/* 1 when the 128 bytes sum to 0 mod 256 */
static inline int edid_block_sum_ok(const uint8_t *blk)
{
	unsigned i;
	uint8_t s = 0;

	for (i = 0; i < EDID_BLOCK; i++)
		s = (uint8_t)(s + blk[i]);
	return s == 0;
}

/* requests of one block: 8 reads, plus 8 segment writes (one before each read) for a block in segment 1 or above */
static inline unsigned edid_plan_block_count(unsigned blk)
{
	return EDID_CHUNKS_PER_BLOCK * (blk >= 2 ? 2u : 1u);
}

/* request `i` (0 .. edid_plan_block_count(blk) - 1) of block `blk` (0 .. EDID_MAX_BLOCKS - 1); 0 on success, -1 out of range */
static inline int edid_plan_block(unsigned blk, unsigned i, struct edid_req *r)
{
	unsigned chunk;

	if (blk >= EDID_MAX_BLOCKS || i >= edid_plan_block_count(blk))
		return -1;
	r->segment = (uint8_t)(blk / 2);
	if (blk >= 2 && !(i & 1u)) {
		r->kind = EDID_REQ_SEG_WR;
		r->i2c = EDID_I2C_SEG;
		r->offset = 0;
		r->len = 1;
		return 0;
	}
	chunk = blk >= 2 ? i / 2 : i;
	r->kind = EDID_REQ_RD;
	r->i2c = EDID_I2C_DATA;
	r->offset = (uint8_t)((blk & 1u) * EDID_BLOCK + chunk * EDID_CHUNK);
	r->len = EDID_CHUNK;
	return 0;
}

/* the same for a whole EDID of `nblocks` blocks (1 .. EDID_MAX_BLOCKS), requests numbered across the blocks in order */
static inline unsigned edid_plan_count(unsigned nblocks)
{
	unsigned b, n = 0;

	for (b = 0; b < nblocks && b < EDID_MAX_BLOCKS; b++)
		n += edid_plan_block_count(b);
	return n;
}

static inline int edid_plan(unsigned nblocks, unsigned i, struct edid_req *r)
{
	unsigned b;

	for (b = 0; b < nblocks && b < EDID_MAX_BLOCKS; b++) {
		if (i < edid_plan_block_count(b))
			return edid_plan_block(b, i, r);
		i -= edid_plan_block_count(b);
	}
	return -1;
}

#endif
