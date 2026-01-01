// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DXIL front end of the library: DXIL / DXBC container -> SPIR-V (dxil-spirv) in memory, and the compute lowering of the prototype `dxilfe` (tools/dxilfe/dxilfe.c, a development stream).
 * Binding model of the prototype: Vulkan set = D3D register space, binding = register index (UAV + uav_base); structured / raw buffers are SSBOs. The UMD replaces it with the root signature layout. */
#include "agx3c_native.h"
#include <stdio.h>
#include <stdlib.h>
#include "dxil_spirv_c.h"
#include "nir.h"
#include "nir_builder.h"
#include "nir_spirv.h"
#include "agx3c_kernels.h"

static bool is_rawish(dxil_spv_resource_kind k) { return k == DXIL_SPV_RESOURCE_KIND_STRUCTURED_BUFFER || k == DXIL_SPV_RESOURCE_KIND_RAW_BUFFER; }
/* Binding model of the remappers.  Default: Vulkan binding = D3D register (UAV + uav_base), the prototype's.  Compact mode (agx3c_key.compact_slots, compute): every SRV / UAV / CBV gets the next
 * buffer slot in the order dxil-spirv declares them (slot = binding), so that a shader that uses t4 / u5 / b1 still fits the 8 pointer-table slots of a kernel.  The slot layout is the UMD's
 * root-signature job; this is the stand-in with the same property (one slot per bound resource). */
struct bindctx { unsigned uav_base, compact, next, n, next_tex, next_smp; struct { unsigned cls, space, reg, slot; } seen[32]; unsigned vs_srv; unsigned psuav; unsigned bufc; };
/* TSTEX (subd11ds): compact == 2 = textures only: textures / RW textures / samplers take compact set 1 / 2 slots, buffers + CBVs keep binding = register (bufc = 0). */
/* E1 (CAPTURE-G-COMPILER.md 8.1 / 9.2 / 10): in compact mode textures, RW textures and samplers do not take buffer slots.  SRV and UAV textures share ONE index space (Metal's [[texture(n)]]:
 * the texture-state array P_tex and the image-state array P_img are both indexed by it), samplers have their own; the NIR variables carry descriptor set 1 (texture / image index) or 2
 * (sampler index) so the back end can tell them from buffers (set 0). Binding classes: AGX3C_BIND_TEX 3 (SRV texture), AGX3C_BIND_IMG 4 (UAV texture), AGX3C_BIND_SMP 5. */
static bool is_texkind(dxil_spv_resource_kind k) { return k >= DXIL_SPV_RESOURCE_KIND_TEXTURE_1D && k <= DXIL_SPV_RESOURCE_KIND_TEXTURE_CUBE_ARRAY; }
static unsigned bind_res(struct bindctx *c, unsigned cls, unsigned space, unsigned reg, unsigned *counter)
{
   for (unsigned i = 0; i < c->n; i++)
      if (c->seen[i].cls == cls && c->seen[i].space == space && c->seen[i].reg == reg) return c->seen[i].slot;
   unsigned slot = (*counter)++;
   if (c->n < 32) { c->seen[c->n].cls = cls; c->seen[c->n].space = space; c->seen[c->n].reg = reg; c->seen[c->n++].slot = slot; }
   return slot;
}
static unsigned bind_of(struct bindctx *c, unsigned cls, unsigned space, unsigned reg, unsigned plain)
{
   if (!c->bufc) return plain;
   for (unsigned i = 0; i < c->n; i++)
      if (c->seen[i].cls == cls && c->seen[i].space == space && c->seen[i].reg == reg) return c->seen[i].slot;
   unsigned slot = c->next++;
   if (c->n < 32) { c->seen[c->n].cls = cls; c->seen[c->n].space = space; c->seen[c->n].reg = reg; c->seen[c->n++].slot = slot; }
   return slot;
}
static dxil_spv_bool remap_srv(void *u, const dxil_spv_d3d_binding *b, dxil_spv_srv_vulkan_binding *v)
{
   struct bindctx *c = u;
   memset(v, 0, sizeof *v);
   if (c->compact && is_texkind(b->kind)) {
      v->buffer_binding.set = 1;
      v->buffer_binding.binding = bind_res(c, 3, b->register_space, b->register_index, &c->next_tex);
      return DXIL_SPV_TRUE;
   }
   if (c->vs_srv && is_rawish(b->kind)) {
      /* graphics vertex stage (agx3_binding.h, vertex-stage SRV): a storage buffer the shader pulls its vertices from is the pointer pair U0/8 (buffer slot 0, the vertex buffer 0 cell; the CBV slots are 1 + N).
       * Only one such buffer fits (a second one would need the cells of the CBV pairs): its binding is a number past the slots, which the back end refuses by name.  The slot table (cls 0 = SRV) is reported
       * so that the UMD knows which t register the pulled buffer is. */
      unsigned i, slot = 99;
      for (i = 0; i < c->n; i++)
         if (c->seen[i].cls == 0 && c->seen[i].space == b->register_space && c->seen[i].reg == b->register_index) { slot = c->seen[i].slot; break; }
      if (i == c->n) {
         slot = c->vs_srv++ == 1 ? 0 : 99;
         if (c->n < 32) { c->seen[c->n].cls = 0; c->seen[c->n].space = b->register_space; c->seen[c->n].reg = b->register_index; c->seen[c->n++].slot = slot; }
      }
      v->buffer_binding.set = 0;
      v->buffer_binding.binding = slot;
      v->buffer_binding.descriptor_type = DXIL_SPV_VULKAN_DESCRIPTOR_TYPE_SSBO;
      v->offset_binding.set = 15;
      return DXIL_SPV_TRUE;
   }
   v->buffer_binding.set = c->bufc ? 0 : b->register_space;
   v->buffer_binding.binding = bind_of(c, 0, b->register_space, b->register_index, b->register_index);
   if (is_rawish(b->kind)) v->buffer_binding.descriptor_type = DXIL_SPV_VULKAN_DESCRIPTOR_TYPE_SSBO;
   v->offset_binding.set = 15;
   return DXIL_SPV_TRUE;
}
static dxil_spv_bool remap_uav(void *u, const dxil_spv_uav_d3d_binding *b, dxil_spv_uav_vulkan_binding *v)
{
   struct bindctx *c = u;
   memset(v, 0, sizeof *v);
   if (c->compact && is_texkind(b->d3d_binding.kind)) {
      v->buffer_binding.set = 1;
      v->buffer_binding.binding = bind_res(c, 4, b->d3d_binding.register_space, b->d3d_binding.register_index, &c->next_tex);
      return DXIL_SPV_TRUE;
   }
   v->buffer_binding.set = c->bufc ? 0 : b->d3d_binding.register_space;
   v->buffer_binding.binding = bind_of(c, 1, b->d3d_binding.register_space, b->d3d_binding.register_index, b->d3d_binding.register_index + c->uav_base);
   if (c->psuav && !c->compact)      /* PSUAV (agx3_binding.h AGX3_PS_UAV_BIND0): a pixel UAV buffer (CAPIMPL5: or RW texture) is told apart from the SRV / CBV bindings of the same register */
      v->buffer_binding.binding = AGX3_PS_UAV_BIND0 + b->d3d_binding.register_index;
   if (is_rawish(b->d3d_binding.kind)) v->buffer_binding.descriptor_type = DXIL_SPV_VULKAN_DESCRIPTOR_TYPE_SSBO;
   if (c->bufc && b->has_counter) {
      /* GG5SPEC K.1: the hidden append / consume counter is a buffer slot of its own (binding class 8 = counter of uN), an SSBO with one word: NIR gets an ssbo atomic at offset 0 */
      v->counter_binding.set = 0;
      v->counter_binding.binding = bind_of(c, 8, b->d3d_binding.register_space, b->d3d_binding.register_index, 0);
      v->counter_binding.descriptor_type = DXIL_SPV_VULKAN_DESCRIPTOR_TYPE_SSBO;
      v->offset_binding.set = 15;
      return DXIL_SPV_TRUE;
   }
   v->counter_binding.set = b->d3d_binding.register_space;
   v->counter_binding.binding = b->d3d_binding.register_index + 1000;
   v->offset_binding.set = 15;
   return DXIL_SPV_TRUE;
}
static dxil_spv_bool remap_sampler(void *u, const dxil_spv_d3d_binding *b, dxil_spv_vulkan_binding *v)
{
   struct bindctx *c = u;
   memset(v, 0, sizeof *v);
   if (c && c->compact) {
      v->set = 2;
      v->binding = bind_res(c, 5, b->register_space, b->register_index, &c->next_smp);
      return DXIL_SPV_TRUE;
   }
   v->set = b->register_space;
   v->binding = b->register_index;
   return DXIL_SPV_TRUE;
}
static dxil_spv_bool remap_cbv(void *u, const dxil_spv_d3d_binding *b, dxil_spv_cbv_vulkan_binding *v)
{
   struct bindctx *c = u;
   memset(v, 0, sizeof *v);
   v->vulkan.uniform_binding.set = c->bufc ? 0 : b->register_space;
   v->vulkan.uniform_binding.binding = bind_of(c, 2, b->register_space, b->register_index, b->register_index);
   return DXIL_SPV_TRUE;
}
static void on_log(void *ud, dxil_spv_log_level lvl, const char *msg) { (void)ud; (void)lvl; (void)msg; }

/* The D3D12 runtime hands the UMD the bare DXIL program (DxilProgramHeader + bitcode: the payload of the container's DXIL part), without ISG1 / OSG1 / PSV0.  dxil-spirv reads the module, so
 * the bare program is wrapped into a container that has only the DXIL part.  Returns the bytes to parse (bin itself for a container), *owned is freed by the caller. */
static const void *wrap_bare(const void *bin, size_t len, void **owned, size_t *olen)
{
   const uint8_t *p = bin;
   *owned = NULL;
   if (len >= 4 && !memcmp(p, "DXBC", 4)) { *olen = len; return bin; }
   if (len < 24 || p[8] != 'D' || p[9] != 'X' || p[10] != 'I' || p[11] != 'L') { *olen = len; return bin; }
   uint32_t psize = (uint32_t)p[4] | (uint32_t)p[5] << 8 | (uint32_t)p[6] << 16 | (uint32_t)p[7] << 24;
   psize *= 4;
   if (psize > len) { *olen = len; return bin; }
   size_t total = 32 + 4 + 8 + psize;               /* header 32 (with the part count), one offset, part header, payload */
   uint8_t *c = calloc(1, total);
   if (!c) { *olen = len; return bin; }
   memcpy(c, "DXBC", 4);
   c[20] = 1;                                       /* container version 1.0 at +20 (major u16, minor u16) */
   c[24] = (uint8_t)total; c[25] = (uint8_t)(total >> 8); c[26] = (uint8_t)(total >> 16); c[27] = (uint8_t)(total >> 24);
   c[28] = 1;                                       /* part count */
   c[32] = 36;                                      /* offset of the part */
   memcpy(c + 36, "DXIL", 4);
   c[40] = (uint8_t)psize; c[41] = (uint8_t)(psize >> 8); c[42] = (uint8_t)(psize >> 16); c[43] = (uint8_t)(psize >> 24);
   memcpy(c + 44, p, psize);
   *owned = c; *olen = total;
   return c;
}

/* locations of the stage inputs / outputs by SEMANTIC (the runtime's signature carries registers only and DXIL rows are packing artefacts): location 0 is the position, COLOR n = 1 + n,
 * TEXCOORD n = 2 + n (the varyings of the captured vertex bases: COLOR = base varying 0, TEXCOORD = base varying 1), anything else is numbered after them */
static int ieq(const char *a, const char *b)
{
   for (; *a && *b; a++, b++) {
      char x = *a, y = *b;
      if (x >= 'a' && x <= 'z') x = (char)(x - 32);
      if (y >= 'a' && y <= 'z') y = (char)(y - 32);
      if (x != y) return 0;
   }
   return *a == *b;
}
static unsigned sem_loc(const char *name, unsigned index)
{
   const char *n = name ? name : "";
   if (!strncmp(n, "SV_", 3) || !strncmp(n, "sv_", 3)) return 0;
   /* dxilconv ConvertInDriver (the D3D12 DDI path) has no semantic names: its signature elements are called _in<k> / _out<k> and carry the REGISTER as the semantic index.  The register is the location
    * (COLOR n = 1 + n and TEXCOORD n = 2 + n of the named path are the registers of the usual layout: position 0, colour 1, uv 2) */
   if (!strncmp(n, "_in", 3) || !strncmp(n, "_out", 4)) return index;
   /* general linking (VARYINGS.md): one location per (semantic, index), the same function for the vertex outputs and the pixel inputs.  COLOR0 = 1 and TEXCOORD0 = 2 are the numbers of the base captures
    * (kept); the rest is a fixed table, unknown semantics are hashed into 17..31 (a collision of two different custom semantics in one pair is possible: such a pair is refused by the UMD). */
   if (ieq(n, "COLOR")) return index == 0 ? 1 : index < 4 ? 2 + index : 5;
   if (ieq(n, "TEXCOORD")) return index == 0 ? 2 : index < 8 ? 5 + index : 12;
   if (ieq(n, "NORMAL")) return 13 + (index & 1);
   if (ieq(n, "TANGENT")) return 15;
   if (ieq(n, "BINORMAL")) return 16;
   {
      unsigned h = 2166136261u, k;
      for (k = 0; n[k]; k++)
         h = (h ^ (unsigned char)(n[k] >= 'a' && n[k] <= 'z' ? n[k] - 32 : n[k])) * 16777619u;
      return 17 + (h + index) % 15;
   }
}
static dxil_spv_bool sem_in(void *u, const dxil_spv_d3d_shader_stage_io *d, dxil_spv_vulkan_shader_stage_io *v)
{
   /* GEO2 / AGX3C_GG_IOREG: dxilconv's _in<k> / _out<k> elements carry the ELEMENT ORDINAL k as the semantic index (md node !{i32 k}), not the register; sem_loc below returns it, so a pixel
    * shader that omits or reorders elements of the vertex shader's output signature (shader_interstage_interface ps_partial_input: no TEXCOORD4) links by the wrong ordinal.  The converter's own
    * default for the callback is the REGISTER (start_row) as the location and the first column (start_col) as the component (dxil_converter.cpp: VulkanStageIO{ start_row, start_col }): the same
    * for both stages, and two elements that share a register (t0.xy and t4 in reg 1) stay apart by their column.  Kept untouched for the _in / _out names with the bit. */
   if (u && d->semantic && (!strncmp(d->semantic, "_in", 3) || !strncmp(d->semantic, "_out", 4)))
      return DXIL_SPV_TRUE;
   v->location = sem_loc(d->semantic, d->semantic_index); v->component = 0; v->flags = 0;
   return DXIL_SPV_TRUE;
}

struct io_collect { struct agx3c_sig *io; int vs_inputs; };
static void io_add(struct agx3c_sig_elem *arr, unsigned *n, const dxil_spv_d3d_shader_stage_io *d)
{
   if (*n >= AGX3C_IO_MAX) return;
   struct agx3c_sig_elem *e = &arr[(*n)++];
   snprintf(e->name, sizeof e->name, "%s", d->semantic ? d->semantic : "");
   e->index = d->semantic_index; e->row = d->start_row; e->rows = d->rows; e->loc = sem_loc(d->semantic, d->semantic_index);
}
static dxil_spv_bool probe_vin(void *u, const dxil_spv_d3d_vertex_input *d, dxil_spv_vulkan_vertex_input *v)
{
   struct io_collect *c = u;
   dxil_spv_d3d_shader_stage_io t = { d->semantic, d->semantic_index, d->start_row, d->rows };
   io_add(c->io->in, &c->io->nin, &t);
   v->location = d->start_row;
   return DXIL_SPV_TRUE;
}
static dxil_spv_bool probe_out(void *u, const dxil_spv_d3d_shader_stage_io *d, dxil_spv_vulkan_shader_stage_io *v)
{
   struct io_collect *c = u;
   io_add(c->io->out, &c->io->nout, d);
   v->location = sem_loc(d->semantic, d->semantic_index); v->component = 0; v->flags = 0;
   return DXIL_SPV_TRUE;
}

int agx3c_dxil_probe_io(const void *bin0, size_t len0, struct agx3c_sig *io, char *err, size_t errsz)
{
   int rc = 1;
   void *owned = NULL;
   size_t len;
   const void *bin = wrap_bare(bin0, len0, &owned, &len);
   dxil_spv_parsed_blob blob = NULL;
   dxil_spv_converter conv = NULL;
   struct bindctx bc = {0};
   struct io_collect col = { io, 0 };
   memset(io, 0, sizeof *io);
   dxil_spv_set_thread_log_callback(on_log, NULL);
   dxil_spv_begin_thread_allocator_context();
   if (dxil_spv_parse_dxil_blob(bin, len, &blob) != DXIL_SPV_SUCCESS) { snprintf(err, errsz, "not a DXIL / DXBC container"); goto done; }
   io->stage = (int)dxil_spv_parsed_blob_get_shader_stage(blob);
   if (dxil_spv_create_converter(blob, &conv) != DXIL_SPV_SUCCESS) { snprintf(err, errsz, "dxil-spirv: create_converter failed"); goto done; }
   dxil_spv_converter_set_srv_remapper(conv, remap_srv, &bc);
   dxil_spv_converter_set_uav_remapper(conv, remap_uav, &bc);
   dxil_spv_converter_set_sampler_remapper(conv, remap_sampler, &bc);
   dxil_spv_converter_set_cbv_remapper(conv, remap_cbv, &bc);
   dxil_spv_converter_set_vertex_input_remapper(conv, probe_vin, &col);
   if (io->stage == DXIL_SPV_STAGE_PIXEL) dxil_spv_converter_set_stage_input_remapper(conv, sem_in, &col);
   if (io->stage == DXIL_SPV_STAGE_VERTEX) dxil_spv_converter_set_stage_output_remapper(conv, probe_out, &col);
   if (dxil_spv_converter_run(conv) != DXIL_SPV_SUCCESS) { snprintf(err, errsz, "dxil-spirv: converter_run failed"); goto done; }
   rc = 0;
done:
   if (conv) dxil_spv_converter_free(conv);
   if (blob) dxil_spv_parsed_blob_free(blob);
   dxil_spv_end_thread_allocator_context();
   free(owned);
   return rc;
}


/* FPSEM (opt-in bit FPSEM): the bare DXIL program of ConvertInDriver has no `dxbc2dxil` llvm.ident, so dxil-spirv leaves out
 * `OpCapability SignedZeroInfNanPreserve` + `OpExecutionMode SignedZeroInfNanPreserve 32` (the container of IDxbcConverter::Convert has both).  Without it NIR folds `0 * x`, `0 / x`
 * and reassociates `dp3 + x` against `dp4`.  Here: add the mode when it is missing, and decorate every OpDot with NoContraction (lower_fdot then uses the xyzw order D3D expects). */
static int spv_fpsem(uint32_t **wp, size_t *nwp)
{
   uint32_t *w = *wp;
   size_t n = *nwp, i = 5, last_cap = 0, last_em = 0, first_ty = 0, ep = 0;
   uint32_t entry = 0, ndot = 0, *dots = NULL;
   if (n < 6) return 0;
   size_t cap = 0;
   while (i < n) {
      uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
      if (!wc || i + wc > n) return -1;
      if (op == 17) { if (w[i + 1] == 4466) { free(dots); return 0; } last_cap = i + wc; }
      else if (op == 15 && !ep) { ep = i; entry = w[i + 2]; last_em = i + wc; }
      else if (op == 16) last_em = i + wc;
      else if (!first_ty && (op == 19 || op == 20 || op == 21 || op == 22 || op == 23 || op == 24 || op == 25 || op == 32 || op == 33)) first_ty = i;
      else if (op == 148) { if (ndot == cap) { cap = cap ? cap * 2 : 16; dots = realloc(dots, cap * 4); } dots[ndot++] = w[i + 2]; }
      i += wc;
   }
   if (!ep || !first_ty || !last_cap) { free(dots); return 0; }
   size_t total = n + 2 + 4 + 3 * ndot;
   uint32_t *o = malloc(total * 4), *q = o;
   memcpy(q, w, last_cap * 4); q += last_cap;
   *q++ = 2u << 16 | 17; *q++ = 4466;
   memcpy(q, w + last_cap, (last_em - last_cap) * 4); q += last_em - last_cap;
   *q++ = 4u << 16 | 16; *q++ = entry; *q++ = 4461; *q++ = 32;
   memcpy(q, w + last_em, (first_ty - last_em) * 4); q += first_ty - last_em;
   for (uint32_t k = 0; k < ndot; k++) { *q++ = 3u << 16 | 71; *q++ = dots[k]; *q++ = 42; }
   memcpy(q, w + first_ty, (n - first_ty) * 4); q += n - first_ty;
   free(dots); free(w);
   *wp = o; *nwp = (size_t)(q - o);
   return 1;
}

int agx3c_dxil_to_spirv(const void *bin0, size_t len0, unsigned uav_base, unsigned compact, int by_sem, uint32_t **words, size_t *nwords, int *stage, char *err, size_t errsz, struct agx3c_result *res, uint64_t gg_mask)
{
   int rc = 1;
   void *owned = NULL;
   size_t len;
   const void *bin = wrap_bare(bin0, len0, &owned, &len);
   dxil_spv_parsed_blob blob = NULL;
   dxil_spv_converter conv = NULL;
   dxil_spv_set_thread_log_callback(on_log, NULL);
   dxil_spv_begin_thread_allocator_context();
   if (dxil_spv_parse_dxil_blob(bin, len, &blob) != DXIL_SPV_SUCCESS) { snprintf(err, errsz, "not a DXIL / DXBC container"); goto done; }
   *stage = (int)dxil_spv_parsed_blob_get_shader_stage(blob);
   if (dxil_spv_create_converter(blob, &conv) != DXIL_SPV_SUCCESS) { snprintf(err, errsz, "dxil-spirv: create_converter failed"); goto done; }
   (void)gg_mask;      /* GGBITS: the support bits PSUAV / CSATOM are always on */
   struct bindctx bc = { uav_base, compact, 0, 0, 0, 0, {{0}}, 0, 0, compact == 1 };
   if (!compact && *stage == (int)DXIL_SPV_STAGE_VERTEX) bc.vs_srv = 1;      /* vs_srv counts the pulled buffers + 1: 1 = none yet */
   if (!compact && *stage == (int)DXIL_SPV_STAGE_PIXEL) bc.psuav = 1;
   dxil_spv_converter_set_srv_remapper(conv, remap_srv, &bc);
   dxil_spv_converter_set_uav_remapper(conv, remap_uav, &bc);
   dxil_spv_converter_set_sampler_remapper(conv, remap_sampler, &bc);
   dxil_spv_converter_set_cbv_remapper(conv, remap_cbv, &bc);
   if (by_sem) {     /* varyings only: the vertex stage's outputs and the pixel stage's inputs (the vertex inputs go through the vertex input remapper's default, the pixel outputs are targets) */
      static int ioreg_tag; void *ioreg = (void *)&ioreg_tag;     /* GEO2: any non-NULL userdata = the register / column form of sem_in */
      if (*stage == DXIL_SPV_STAGE_VERTEX) dxil_spv_converter_set_stage_output_remapper(conv, sem_in, ioreg);
      if (*stage == DXIL_SPV_STAGE_PIXEL) dxil_spv_converter_set_stage_input_remapper(conv, sem_in, ioreg);
   }
   dxil_spv_option_ssbo_alignment al = { { DXIL_SPV_OPTION_SSBO_ALIGNMENT }, 1 };
   dxil_spv_converter_add_option(conv, &al.base);
   if (dxil_spv_converter_run(conv) != DXIL_SPV_SUCCESS) { snprintf(err, errsz, "dxil-spirv: converter_run failed"); goto done; }
   if (res && (compact || bc.vs_srv)) { /* the slot table the UMD builds the kernel pointer table from (agx3c_result.binding) */
      res->nbindings = bc.n < AGX3C_MAX_CS_BINDINGS ? bc.n : AGX3C_MAX_CS_BINDINGS;
      for (unsigned i = 0; i < res->nbindings; i++) {
         res->binding[i].cls = bc.seen[i].cls; res->binding[i].space = bc.seen[i].space;
         res->binding[i].reg = bc.seen[i].reg; res->binding[i].slot = bc.seen[i].slot;
      }
   }
   dxil_spv_compiled_spirv spv;
   if (dxil_spv_converter_get_compiled_spirv(conv, &spv) != DXIL_SPV_SUCCESS) { snprintf(err, errsz, "dxil-spirv: get_compiled_spirv failed"); goto done; }
   *words = malloc(spv.size);
   if (!*words) { snprintf(err, errsz, "out of memory"); goto done; }
   memcpy(*words, spv.data, spv.size);
   *nwords = spv.size / 4;
   if (spv_fpsem(words, nwords) < 0) { snprintf(err, errsz, "FPSEM: malformed SPIR-V"); goto done; }
   rc = 0;
done:
   if (conv) dxil_spv_converter_free(conv);
   if (blob) dxil_spv_parsed_blob_free(blob);
   dxil_spv_end_thread_allocator_context();
   free(owned);
   return rc;
}

static const nir_shader_compiler_options fe_options = {
   .lower_fdiv = true, .lower_ffract = true, .lower_fsat = true, .lower_flrp32 = true, .lower_fpow = true, .lower_fmod = true,
   .lower_bitfield_extract = true, .lower_bitfield_insert = true, .lower_bit_count = true, .lower_find_lsb = true,
   .lower_ifind_msb = true, .lower_ufind_msb = true, .lower_isign = true, .lower_fsign = true,
   .lower_extract_byte = true, .lower_extract_word = true, .lower_insert_byte = true, .lower_insert_word = true,
   .lower_int64_options = ~0, .lower_doubles_options = ~0, .support_16bit_alu = false, .max_unroll_iterations = 0,
};

static unsigned io_size(const struct glsl_type *t, bool bindless) { (void)bindless; return glsl_count_attribute_slots(t, false); }

static bool lower_resource(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)data;
   switch (in->intrinsic) {
   case nir_intrinsic_vulkan_resource_index:
      b->cursor = nir_before_instr(&in->instr);
      nir_def_replace(&in->def, nir_imm_ivec2(b, nir_intrinsic_binding(in), 0));
      return true;
   case nir_intrinsic_load_vulkan_descriptor:
      nir_def_replace(&in->def, in->src[0].ssa);
      return true;
   case nir_intrinsic_load_base_global_invocation_id:
   case nir_intrinsic_load_base_workgroup_id:
      b->cursor = nir_before_instr(&in->instr);
      nir_def_replace(&in->def, nir_imm_zero(b, in->def.num_components, in->def.bit_size));
      return true;
   default:
      return false;
   }
}

/* GG6F: a 64-bit load from a storage / constant buffer (a pointer, GL_EXT_buffer_reference) -> a 32-bit vector load of twice the components + pack_64_2x32 (the isel has no 64-bit memory form) */
static bool split_load64(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)data;
   if ((in->intrinsic != nir_intrinsic_load_ssbo && in->intrinsic != nir_intrinsic_load_ubo) || in->def.bit_size != 64 || in->def.num_components > 2)
      return false;
   b->cursor = nir_after_instr(&in->instr);
   unsigned n = in->def.num_components;
   in->def.bit_size = 32;
   in->def.num_components = 2 * n;
   in->num_components = 2 * n;
   b->cursor = nir_after_instr(&in->instr);
   nir_def *c[2];
   for (unsigned k = 0; k < n; k++)
      c[k] = nir_pack_64_2x32_split(b, nir_channel(b, &in->def, 2 * k), nir_channel(b, &in->def, 2 * k + 1));
   nir_def *v = nir_vec(b, c, n);
   nir_def_rewrite_uses_after(&in->def, v);
   return true;
}

/* the NIR of the prototype's lowered path (dxilfe.c "stage 2"), the input of `dxilfe-be` for compute shaders */
static unsigned lower_int16_cb(const nir_instr *instr, void *data)
{
   if (instr->type != nir_instr_type_alu)
      return 0;
   const nir_alu_instr *alu = nir_instr_as_alu(instr);
   const nir_op_info *info = &nir_op_infos[alu->op];
   if (info->is_conversion)
      return 0;
   bool hit = false;
   for (unsigned i = 0; i < info->num_inputs; i++) {
      nir_alu_type t = nir_alu_type_get_base_type(info->input_types[i] == nir_type_invalid ? info->output_type : info->input_types[i]);
      if (nir_src_bit_size(alu->src[i].src) == 16 && (t == nir_type_int || t == nir_type_uint))
         hit = true;
   }
   if (alu->def.bit_size == 16 && (nir_alu_type_get_base_type(info->output_type) == nir_type_int || nir_alu_type_get_base_type(info->output_type) == nir_type_uint))
      hit = true;
   return hit ? 32 : 0;
}

nir_shader *agx3c_dxil_cs_to_nir(const uint32_t *words, size_t nwords, char *err, size_t errsz, unsigned cbind, uint32_t *cdata, unsigned *cwords, const struct agx3c_key *key, struct agx3c_result *res)
{
   struct spirv_to_nir_options so = {
      .environment = NIR_SPIRV_VULKAN,
      .ssbo_addr_format = nir_address_format_32bit_index_offset,
      .ubo_addr_format = nir_address_format_32bit_index_offset,
      .global_addr_format = nir_address_format_64bit_global,
      .phys_ssbo_addr_format = nir_address_format_64bit_global,    /* GG6F: PhysicalStorageBuffer pointers (never in DXIL: no change for converted shaders) */
      .shared_addr_format = nir_address_format_32bit_offset,
      .temp_addr_format = nir_address_format_32bit_offset,
      .constant_addr_format = nir_address_format_64bit_global,
      .push_const_addr_format = nir_address_format_32bit_offset,
   };
   nir_shader *nir = spirv_to_nir(words, nwords, NULL, MESA_SHADER_COMPUTE, "main", &so, &fe_options);
   if (!nir) { snprintf(err, errsz, "spirv_to_nir failed"); return NULL; }
   nir_validate_shader(nir, "spirv_to_nir");
   nir_lower_variable_initializers(nir, nir_var_function_temp);
   nir_lower_returns(nir);
   nir_inline_functions(nir);
   nir_remove_non_entrypoints(nir);
   nir_opt_deref(nir);
   nir_lower_io_vars_to_temporaries(nir, nir_shader_get_entrypoint(nir), nir_var_shader_out);
   nir_lower_global_vars_to_local(nir);
   nir_split_var_copies(nir);
   nir_lower_var_copies(nir);
   nir_lower_vars_to_ssa(nir);
   nir_lower_vars_to_explicit_types(nir, nir_var_mem_shared, glsl_get_natural_size_align_bytes);
   nir_lower_explicit_io(nir, nir_var_mem_ubo | nir_var_mem_ssbo, nir_address_format_32bit_index_offset);
   nir_lower_explicit_io(nir, nir_var_mem_shared, nir_address_format_32bit_offset);
   if (key)       /* GG6SPEC 7.3: 64-bit pointers -> load_global / store_global (the isel's register-pair base) */
      nir_lower_explicit_io(nir, nir_var_mem_global, nir_address_format_64bit_global);
   if (key)
      nir_shader_intrinsics_pass(nir, split_load64, nir_metadata_control_flow, NULL);
   nir_lower_explicit_io(nir, nir_var_mem_push_const, nir_address_format_32bit_offset);
   nir_lower_io(nir, nir_var_shader_in | nir_var_shader_out, io_size, nir_lower_io_lower_64bit_to_32 | nir_lower_io_use_interpolated_input_intrinsics);
   nir_lower_io_to_scalar(nir, nir_var_shader_in | nir_var_shader_out, NULL, NULL);
   nir_lower_system_values(nir);
   nir_shader_intrinsics_pass(nir, lower_resource, nir_metadata_control_flow, NULL);
   if (key && res) {     /* GG5SPEC T.1 / T.3: the size table takes the slot after the buffers, the constant-data buffer follows it */
      bool size_used = false;
      if (!agx3c_lower_typed_buf(nir, key, res, cbind, &size_used, err, errsz)) return NULL;
      if (size_used) {
         if (res->nbindings >= AGX3C_MAX_CS_BINDINGS) { snprintf(err, errsz, "too many bindings for the size table"); return NULL; }
         struct agx3c_cs_binding *e = &res->binding[res->nbindings++];
         e->cls = 9; e->space = 0; e->reg = 0; e->slot = cbind;
         cbind++;
      }
   }
   if (cwords && !getenv("AGX3C_NO_CONSTBUF"))
      *cwords = agx3c_lower_const_arrays_buf(nir, cbind, cdata, AGX3C_CONST_WORDS);   /* section 15: tables -> the constant-data buffer (Apple's memory read) */
   agx3c_lower_const_arrays(nir);      /* dynamic index into a constant local table (FXAA quality steps, Bicubic / Lanczos weights) -> select chain, as for vertex shaders */
   /* section 17: a dynamically indexed local array that is WRITTEN (FillLightGrid's frustum planes, float4[6] split by dxc into four float[6]): every access becomes an if-else tree
    * of constant-index accesses (at most 8 elements), the arrays then live in registers (vars_to_ssa) and the trees fold into selects (peephole_select of the pipeline) */
   if (nir_lower_indirect_derefs_to_if_else_trees(nir, nir_var_function_temp, 8))
      nir_lower_vars_to_ssa(nir);
   if (key)      /* CSI16 (UAVCS C2c, vkd3d tgsm min16uint; retired, always on): integer ALU on 16 bits -> 32 */
      nir_lower_bit_size(nir, lower_int16_cb, NULL);
   nir_lower_alu_to_scalar(nir, NULL, NULL);
   agx3c_lower_idiv_const(nir);        /* section 14: division by a constant -> shifts / multiply-high (Apple's forms) before the algebraic rules see it */
   for (int pass = 0; pass < 3; pass++) {
      nir_opt_copy_prop_vars(nir);
      nir_opt_dead_write_vars(nir);
      nir_lower_vars_to_ssa(nir);
      nir_opt_algebraic(nir);
      nir_opt_constant_folding(nir);
      nir_opt_undef(nir);
      nir_opt_shrink_vectors(nir, false);
      nir_opt_copy_prop(nir);
      nir_opt_cse(nir);
      nir_opt_dce(nir);
   }
   nir_opt_constant_folding(nir);
   nir_opt_copy_prop_vars(nir);
   nir_opt_dead_write_vars(nir);
   nir_opt_cse(nir);
   nir_opt_dce(nir);
   nir_validate_shader(nir, "lowered");
   return nir;
}
