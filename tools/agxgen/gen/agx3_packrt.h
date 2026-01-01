// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3_packrt.h: C helpers shared by every generated agx3 pack header (agx3_pack.h, agx3_user_pack.h, agx3_desc_pack.h).
 * Hand-written; the generated headers include it.  Bit-field put/get, sign extension, float bit casts. */
#ifndef AGX3_PACKRT_H
#define AGX3_PACKRT_H

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

static inline void
agx3__put(uint32_t *out, unsigned start, unsigned size, uint64_t v)
{
   while (size) {
      unsigned w = start / 32, b = start % 32, n = 32 - b;
      if (n > size)
         n = size;
      uint32_t mask = (n == 32) ? 0xffffffffu : ((UINT32_C(1) << n) - 1u);
      out[w] |= ((uint32_t)v & mask) << b;
      v >>= n;
      start += n;
      size -= n;
   }
}

static inline uint64_t
agx3__get(const uint32_t *in, unsigned start, unsigned size)
{
   uint64_t v = 0;
   unsigned got = 0;
   while (size) {
      unsigned w = start / 32, b = start % 32, n = 32 - b;
      if (n > size)
         n = size;
      uint64_t piece = ((uint64_t)in[w] >> b) & ((UINT64_C(1) << n) - 1u);
      v |= piece << got;
      got += n;
      start += n;
      size -= n;
   }
   return v;
}

static inline int64_t
agx3__sext(uint64_t v, unsigned size)
{
   if (size < 64 && ((v >> (size - 1)) & 1))
      v |= ~UINT64_C(0) << size;
   return (int64_t)v;
}

static inline uint32_t
agx3__f2u(float f)
{
   uint32_t u;
   memcpy(&u, &f, 4);
   return u;
}

static inline float
agx3__u2f(uint32_t u)
{
   float f;
   memcpy(&f, &u, 4);
   return f;
}

static inline uint64_t
agx3__log2(uint64_t v)
{
   uint64_t n = 0;
   while (v > 1) {
      v >>= 1;
      n++;
   }
   return n;
}

#endif /* AGX3_PACKRT_H */
