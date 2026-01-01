// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k14: vector loads and stores (S5 item 1): vec4 (13582 / 17360, kernel g3_ld128), vec2 (13564 / 17342, g3_ld64) and vec3 (no hardware form: split into scalars)
 *   slot 0 = in (256 words), slot 2 = in2 (128 words)
 *   p = in[4i .. 4i+3], q = in2[2i .. 2i+1], r = in[3i .. 3i+2]   (vec3 at a 12-byte stride)
 *   A  out[4i ..]     = (p.w + p.x, p.z ^ i, p.y * 3, p.x - p.w)     (a quad built from component results)
 *   B  out[256 + 4i ..] = p                                           (stored as the load left it: no copies)
 *   C  out[512 + 2i ..] = (q.y, q.x ^ p.x)                            (a pair built from component results)
 *   D  out[640 + 3i ..] = (r.z, r.x + 1, r.y)                         (three scalar stores)
 * A / B / C use index registers that count 16- / 8-byte elements. */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k14");
   nir_builder *b = &k.b;
   nir_def *o16 = nir_ishl_imm(b, k.gid, 4), *o8 = nir_ishl_imm(b, k.gid, 3), *o12 = nir_imul_imm(b, k.gid, 12);
   nir_def *p = kb_ldw(&k, 0, o16, 4, 32, 16);
   nir_def *q = kb_ldw(&k, 2, o8, 2, 32, 8);
   nir_def *r = kb_ldw(&k, 0, o12, 3, 32, 4);
   nir_def *px = nir_channel(b, p, 0), *py = nir_channel(b, p, 1), *pz = nir_channel(b, p, 2), *pw = nir_channel(b, p, 3);
   nir_def *A = nir_vec4(b, nir_iadd(b, pw, px), nir_ixor(b, pz, k.gid), nir_imul_imm(b, py, 3), nir_isub(b, px, pw));
   kb_stw(&k, 1, o16, A, 16);
   kb_stw(&k, 1, nir_iadd_imm(b, o16, 1024), p, 16);
   nir_def *C = nir_vec2(b, nir_channel(b, q, 1), nir_ixor(b, nir_channel(b, q, 0), px));
   kb_stw(&k, 1, nir_iadd_imm(b, o8, 2048), C, 8);
   nir_def *D = nir_vec3(b, nir_channel(b, r, 2), nir_iadd_imm(b, nir_channel(b, r, 0), 1), nir_channel(b, r, 1));
   kb_stw(&k, 1, nir_iadd_imm(b, o12, 2560), D, 4);
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   const uint32_t *p = io->in + 4 * i, *q = io->in2 + 2 * i, *r = io->in + 3 * i;
   uint32_t *o = io->out;
   o[4 * i + 0] = p[3] + p[0];
   o[4 * i + 1] = p[2] ^ i;
   o[4 * i + 2] = p[1] * 3u;
   o[4 * i + 3] = p[0] - p[3];
   for (unsigned c = 0; c < 4; c++)
      o[256 + 4 * i + c] = p[c];
   o[512 + 2 * i + 0] = q[1];
   o[512 + 2 * i + 1] = q[0] ^ p[0];
   o[640 + 3 * i + 0] = r[2];
   o[640 + 3 * i + 1] = r[0] + 1u;
   o[640 + 3 * i + 2] = r[1];
}
const struct agx3c_kernel agx3c_k14 = {"k14", "vec4 / vec2 / vec3 loads and stores (quad and pair built from components, pass-through quad, split vec3)",
                                       832, 3, 0, 0, build, ref, .in_words = 256, .xin_words = 128,
                                       .notes = "vec4 uses the id 13582 of the passed kernel g3_ld128 (the design table says 13588); vec3 has no hardware form and is split"};
