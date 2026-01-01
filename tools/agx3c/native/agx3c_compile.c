// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2023 Alyssa Rosenzweig
// SPDX-FileCopyrightText: 2023 Valve Corporation
// SPDX-FileCopyrightText: 2015 Intel Corporation
// SPDX-FileCopyrightText: 2025 Collabora Ltd.
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c_compile: DXIL / SPIR-V -> program bytes + properties in one call. The C port of frag/dxil_vs.py, frag/dxil_ps.py (texture and plain pixel programs) and the compute kernel path
 * (asm/kernelbytes.py alignment); the record writer is frag/record.py. Captured template pieces are data (agx3c_tmpl.c). */
#include "agx3c_native.h"
#include <stdio.h>
#include <stdlib.h>
#include "nir.h"
#include "nir_builder.h"
#include "agx3c_kernels.h"
#include "nir_spirv.h"
#ifdef AGX3C_WITH_DXIL
#include "dxil_spirv_c.h"
#endif

bool agx3c_run_pipeline(nir_shader *nir, bool verbose);
void agx3c_dynidx_lower_cs(nir_shader *nir);      /* be/agx3c_frag.c: OITCHAIN part B3 */
extern int agx3c_minprec;      /* LINKAGE2 MINPREC (retired, always on in the UMD entry points): min-precision types at full precision (nir/agx3c_pipeline.c) */
bool agx3c_lower_idiv(nir_shader *shader);
extern const nir_shader_compiler_options agx3c_nir_options;

#define FAIL(...) do { snprintf(out->error, sizeof out->error, __VA_ARGS__); rc = 1; goto done; } while (0)

static void reset_opts(void)
{
   memset(&agx3_opts, 0, sizeof agx3_opts);
   agx3_opts.st_ld_gap = AGX3_ST_LD_GAP_DEFAULT;
   /* section 15: the native path runs the peepholes (agx3_peep.c): immediate shifts and integer / float immediate forms, region-local CSE, copy propagation, dead code (default 0x3e2). AGX3C_PEEP=<hex PEEP_* bits> overrides
    * (AGX3C_PEEP=0: the code of section 14); the unproven PEEP_IMM bit is the immediate shift / isub form, byte-exact against Apple's rows */
   {
      const char *e = getenv("AGX3C_PEEP");
      agx3_opts.peep = e ? (unsigned)strtoul(e, NULL, 16) : (PEEP_IMM | PEEP_CSE | PEEP_IIMM | PEEP_FIMM | PEEP_COPY | PEEP_DCE);
      agx3_opts.peep_unproven = agx3_opts.peep & PEEP_IMM;
   }
   agx3_opts.tg_apple = !getenv("AGX3C_TG_OLD");
   agx3_opts.imgst_old = getenv("AGX3C_IMGST_OLD") != NULL;   /* IMGSTORE.md 6: the image store of csw3 (window U24/32 for every store, v3 always staged) */
   { const char *e = getenv("AGX3C_NEST_APPLE"); agx3_opts.nest_apple = !(e && *e == '0'); }   /* section 18 / INTEGRATION.md 041: Apple's control-flow nest amounts, DEFAULT ON (hardware-proven csnest 3/3); AGX3C_NEST_APPLE=0 reverts to the depth numbering */
   { const char *e = getenv("AGX3C_TEX8"); agx3_opts.tex8 = e && *e ? (unsigned)strtoul(e, NULL, 0) : AGX3_TEX8_DEFAULT; }   /* P9HANG.md round 2: the sample staging / issue variant (agx3_ir.h AGX3_TEX8_*; 0 = agx-int-133's code) */
   /* P9HANG.md round 10 (cause B): AGX3C_MAXGPR=N keeps the allocator at R0..R(N-1) (spills beyond), AGX3C_HOISTB=N hoists the samples in batches of N,
    * AGX3C_SMPLO=N places the sample results first, below RN; unset = the default code */
   { const char *e = getenv("AGX3C_MAXGPR"); agx3_opts.ra_limit = e && *e ? (unsigned)strtoul(e, NULL, 0) : 0; }
   { const char *e = getenv("AGX3C_SMPLO"); agx3_opts.smp_lo = e && *e ? (unsigned)strtoul(e, NULL, 0) : 0; }
   { const char *e = getenv("AGX3C_HOISTB"); agx3_opts.hoist_batch = e && *e ? (unsigned)strtoul(e, NULL, 0) : 0; }
   { const char *e = getenv("AGX3C_NOCOMPACT"); agx3_opts.nocompact = e && *e == '1'; }
   { const char *e = getenv("AGX3C_ARRAY_CLAMP"); agx3_opts.array_clamp = e && *e == '1'; }   /* section 15 item 5: array Load with the clamp-word hypothesis (gate e), off by default */   /* section 15: threadgroup accesses as op13237 / op14209 with the base word and a folded offset */
   memset(&agx3_vabi, 0, sizeof agx3_vabi);
   memset(&agx3_vinfo, 0, sizeof agx3_vinfo);
}

/* frag/record.py code_record */
static uint8_t *code_record(const uint8_t *main_, size_t mlen, const uint8_t *pre, unsigned plen, size_t *rlen)
{
   size_t size = (0x80 + mlen + 0x3f) / 0x40 * 0x40;
   uint8_t *r = calloc(1, size);
   if (!r) return NULL;
   r[0] = (uint8_t)size; r[1] = (uint8_t)(size >> 8);
   memcpy(r + 0x40, pre, plen);
   for (size_t o = 0x40 + plen; o < 0x80; o += 2) { r[o] = 0x06; r[o + 1] = 0x00; }
   memcpy(r + 0x80, main_, mlen);
   *rlen = size;
   return r;
}

static bool ends_with_end(const uint8_t *b, size_t n) { return n >= 4 && b[n - 4] == 0x0e && !b[n - 3] && !b[n - 2] && !b[n - 1]; }

static int regs_ok(const struct agx3c_prog *p)
{
   for (unsigned k = 0; k < p->n; k++)
      for (unsigned q = 0; q < p->ins[k].nops; q++) {
         const struct agx3_op *o = &p->ins[k].ops[q];
         if ((o->kind == OPK_DST || o->kind == OPK_SRC) && o->v + (o->ntup > 1 ? o->ntup - 1 : 0) >= 126) return 0;
      }
   return 1;
}

static bool join(uint8_t **buf, size_t *len, size_t *cap, const uint8_t *add, size_t n)
{
   if (*len + n > *cap) {
      size_t nc = (*len + n) * 2 + 64;
      uint8_t *q = realloc(*buf, nc);
      if (!q) return false;
      *buf = q; *cap = nc;
   }
   memcpy(*buf + *len, add, n);
   *len += n;
   return true;
}


/* ---------------------------------------------------------------- vertex, general mode (docs VARYINGS.md)
 * The fetch block and the export block are built from the key instead of one of the four captured bases.  Every form here is a captured instruction form:
 *   fetch   rld R0 <- SR_VERTEXID; imadd32 R0_R1 = R0 * stride + U0/8 (op11721, captured with stride 0x30 / 0x20 / 0x5c); lddev R.. <- [R0_R1 + offset] (op13561 / 13570 / 13579 / 13588 =
 *           1 / 2 / 3 / 4 words, operand 2 = 0x2000008<f2|72|32|12>, token 8 in the token field), all through the encoder (the same bytes as the captures: tests/test_vary.c)
 *   export  per output i: `op612 U<j> <- R<r>` (8-byte form with its own token t: `copy8`, a linear fit over 69 captured rows, exact) + `op17766 #(1 << (23 + t)), #i, U<j>, #(t << 20 | 0x10)`
 *           (uvst, encoder), tokens 1..7 in groups of 7 so that a group's uvst all precede the next group's copies; the first group's copies wait for the fetch token 8 (bit 31). */
#define GEN_FETCH_TOK 8u
static bool put_ins(uint8_t **buf, size_t *len, size_t *cap, unsigned id, unsigned nops, const struct agx3_op *ops)
{
   struct agx3_instr i;
   uint8_t b[32];
   int l;
   memset(&i, 0, sizeof i);
   i.id = (uint16_t)id; i.nops = (uint8_t)nops;
   memcpy(i.ops, ops, nops * sizeof *ops);
   l = agx3c_encode_instr(&i, 0, b);
   return l > 0 && join(buf, len, cap, b, (size_t)l);
}
#define OPI(x) ((struct agx3_op){.kind = OPK_IMM, .imm = (x)})
#define OPR(r, n) ((struct agx3_op){.kind = OPK_SRC, .v = (r), .ntup = (n)})
/* the 8-byte `copy U<j> <- R<r>` with token t (1..8) and the wait for token 8: operand 2 = wait8 << 31 | t << 20, operand 4 = 0x10 (last use) */
void agx3c_copy8(unsigned j, unsigned r, unsigned t, unsigned wait8, uint8_t out[8])
{
   out[0] = (uint8_t)(0x23 | (j & 1) << 4 | (wait8 ? 8 : 0) | ((j >> 3) & 1) << 7);
   out[1] = (uint8_t)((r & 1) << 1);
   out[2] = 0x07;
   out[3] = (uint8_t)((r >> 1) << 3 | 2);
   out[4] = 0x26;
   out[5] = (uint8_t)(0x80 | (t - 1));
   out[6] = 0xa4;
   out[7] = (uint8_t)(((j >> 1) & 3) << 3 | 2);
}

/* sets agx3_vabi and returns the fetch bytes (malloc) */
static const uint8_t vfmt_ncomp[AGX3C_VF_COUNT] = {0, 4, 4, 2, 2, 2, 4, 4, 1, 2, 4, 4, 2, 2, 4, 4, 4, 4, 4, 1, 1, 2, /* B.3: */ 1, 1, 1, 1, 2, 2, 1, 1, 3, 4},
                     vfmt_bytes[AGX3C_VF_COUNT] = {0, 4, 4, 2, 4, 4, 8, 8, 2, 4, 8, 4, 4, 4, 8, 8, 4, 4, 4, 2, 2, 2, /* B.3: */ 1, 1, 1, 1, 2, 2, 2, 2, 4, 4},
                     bgra_perm[4] = {2, 1, 0, 3};
static int vs_generic_setup(const struct agx3c_key *key, unsigned ushift, uint8_t **fetch, size_t *flen, struct agx3c_pending *pend, unsigned *npend, unsigned *out_reg0, unsigned *gpr_hi, char *err, size_t errsz)
{
   static const unsigned ldop[5] = {0, 13561, 13570, 13579, 13588};
   static const unsigned ldfmt[5] = {0, 0x12, 0x32, 0x72, 0xf2};
   size_t fcap = 0;
   unsigned r = 2, a, k, nin = 0;
   *fetch = NULL; *flen = 0; *gpr_hi = 0;
   const unsigned maxattr = 16, maxcomp = 64;
   if (key->vs_nattr > maxattr || key->vs_nvary > 32) { snprintf(err, errsz, "general vertex mode: %u attributes / %u varying components (limits %u / 32)", key->vs_nattr, key->vs_nvary, maxattr); return 1; }
   /* GG4SPEC V.1 table mode: U0/8 is the draw's slot pointer table */
   bool table = false;
   if (key->vs_nattr) {
      if (key->vs_nslot > 16) { snprintf(err, errsz, "general vertex mode: %u vertex buffer slots (limit 16)", key->vs_nslot); return 1; }
      for (a = 0; a < key->vs_nattr; a++) if (key->vs_attr[a].slot >= 16 || (key->vs_attr[a].slot && key->vs_attr[a].slot >= key->vs_nslot)) { snprintf(err, errsz, "general vertex mode: attribute %u in slot %u of %u", a, key->vs_attr[a].slot, key->vs_nslot); return 1; }
      table = key->vs_nslot > 1;
      for (a = 0; a < key->vs_nattr; a++) if (key->vs_attr[a].slot) table = true;
   }
   agx3_vabi.generic = 1;
   memset(pend, 0, sizeof *pend);
   if (key->vs_nattr) {
      struct agx3_op ops[12];
      if (!table) {
      if (key->vs_stride == 0 || key->vs_stride > 0xfff) { snprintf(err, errsz, "general vertex mode: vertex stride %u", key->vs_stride); return 1; }
      ops[0] = (struct agx3_op){.kind = OPK_SRC, .v = 0}; ops[1] = OPI(0x100000); ops[2] = (struct agx3_op){.kind = OPK_SR, .v = SR_VERTEXID}; ops[3] = OPI(0);
      if (!put_ins(fetch, flen, &fcap, 14980, 4, ops)) goto enc;
      ops[0] = OPR(0, 2); ops[1] = OPI(0x1000000); ops[2] = OPR(0, 0); ops[3] = OPI(0x10); ops[4] = OPI(key->vs_stride);
      ops[5] = (struct agx3_op){.kind = OPK_UNI, .v = ushift, .imm = 8}; ops[6] = OPI(0);
      if (!put_ins(fetch, flen, &fcap, 11721, 7, ops)) goto enc;
      }
      /* pass 0: final registers. Converted attributes load into scratch registers above the export registers and are unpacked after the last load (one wait on the fetch token) */
      unsigned ftot = 0, sreg, nconv = 0;
      struct { unsigned fmt, s, f; } conv[16];
      for (a = 0; a < key->vs_nattr; a++) {
         unsigned fm = key->vs_attr[a].fmt;
         if (fm >= AGX3C_VF_COUNT) { snprintf(err, errsz, "general vertex mode: attribute %u: unknown format %u", a, fm); return 1; }
         ftot += fm == AGX3C_VF_F32 ? key->vs_attr[a].ncomp : vfmt_ncomp[fm];
      }
      sreg = 2 + ftot + 4 + key->vs_nvary + key->vs_vpidx + (key->vs_points ? 1u : 0u);
      /* ---- GG4SPEC V.1 table mode: registers and the index / pointer block.  Every form is an Apple one (oracle probes ./scratch/gg4c/probes vtbl*.metal, rows capg_rows_gg4c.tsv): rld of SR_VERTEXID / SR_INSTID,
       * op11753 (32-bit multiply by an immediate stride), op17165 (bit-field extract = instance id >> n), op11724 (64-bit product, the high word = hi32(instance * M)), op12715 / op574 (ldimm), op13564 (the 8-byte pointer
       * load `U0/8 + R * 8`) and the register-base / register-index fetch forms op13519 .. op13582 (= the immediate-index ids - 6).  No last-use hints (#0x10) anywhere: a register is read more than once. */
      unsigned tbase = 0, ts_p[16], ts_x[16], nu = 0, usl[16], slot_i[16];
      memset(slot_i, 0xff, sizeof slot_i);
      if (table) {
         unsigned rv, ri, zr, tx, tt, kk, i;
         bool anyv = false, anyi = false, anyz = false;
         for (unsigned sl = 0; sl < 16; sl++) {
            bool used = false;
            for (a = 0; a < key->vs_nattr; a++) if (key->vs_attr[a].slot == sl) used = true;
            if (used) { slot_i[sl] = nu; usl[nu++] = sl; }
         }
         for (i = 0; i < nu; i++) {
            unsigned st = key->vs_slot[usl[i]].step, sd = key->vs_slot[usl[i]].stride;
            if (st > 4097) { snprintf(err, errsz, "general vertex mode: slot %u step rate %u (limit 4096)", usl[i], st - 1); return 1; }
            if (st != 1 && (sd == 0 || sd > 0xfff)) { snprintf(err, errsz, "general vertex mode: slot %u stride %u (the UMD builds a rate-0 variant for stride 0)", usl[i], sd); return 1; }
            /* step = 1 + rate: step 1 is rate 0 (a constant element), step 2 is rate 1, step 3 rate 2 ... */
            if (st == 0) anyv = true; else if (st == 1) anyz = true; else anyi = true;
         }
         tbase = (sreg + 1) & ~1u;
         rv = tbase; ri = tbase + 1; zr = tbase + 2;
         tx = tbase + 4 + 2 * nu;
         kk = tx + nu;
         tt = (kk + nu + 1) & ~1u;
         sreg = tt + 4;
         if (sreg > 118) { snprintf(err, errsz, "general vertex mode: %u registers for the slot table fetch", sreg); return 1; }
         for (i = 0; i < nu; i++) { ts_p[i] = tbase + 4 + 2 * i; ts_x[i] = tx + i; }
         *gpr_hi = sreg;
         if (anyv) {
            ops[0] = OPR(rv, 0); ops[1] = OPI(0x100000); ops[2] = (struct agx3_op){.kind = OPK_SR, .v = SR_VERTEXID}; ops[3] = OPI(0);
            if (!put_ins(fetch, flen, &fcap, 14980, 4, ops)) goto enc;
         }
         if (anyi) {
            ops[0] = OPR(ri, 0); ops[1] = OPI(0x200000); ops[2] = (struct agx3_op){.kind = OPK_SR, .v = SR_INSTID}; ops[3] = OPI(0);
            if (!put_ins(fetch, flen, &fcap, 14980, 4, ops)) goto enc;
         }
         if (anyz) { ops[0] = OPR(zr, 0); ops[1] = OPI(0); if (!put_ins(fetch, flen, &fcap, 574, 2, ops)) goto enc; }
         for (i = 0; i < nu; i++) {
            unsigned st = key->vs_slot[usl[i]].step, sd = key->vs_slot[usl[i]].stride, rate = st ? st - 1 : 1, x = ts_x[i], src;
            if (st == 1) { /* rate 0: the pointer itself */
               ops[0] = OPR(x, 0); ops[1] = OPI(0); if (!put_ins(fetch, flen, &fcap, 574, 2, ops)) goto enc;
               continue;
            }
            if (st == 0) src = rv; else src = ri;
            uint64_t wt = st == 0 ? 1ull << 24 : 1ull << 25;
            if (st >= 2 && rate > 1 && (rate & (rate - 1)) == 0) {      /* 2^n: instance id >> n */
               unsigned n = 0; while ((1u << n) != rate) n++;
               ops[0] = OPR(tt, 0); ops[1] = OPI(wt); ops[2] = OPI(0); ops[3] = OPR(ri, 0); ops[4] = OPI(0); ops[5] = OPI(n); ops[6] = OPI(0x20);
               if (!put_ins(fetch, flen, &fcap, 17165, 7, ops)) goto enc;
               src = tt; wt = 0;
            } else if (st >= 2 && rate > 1) {                              /* hi32(instance * M), M = floor(2^32 / rate) + 1 */
               ops[0] = OPR(tt + 1, 0); ops[1] = OPI(0); ops[2] = OPI((uint64_t)((0x100000000ull / rate) + 1) & 0xffffffffu);
               if (!put_ins(fetch, flen, &fcap, 12715, 3, ops)) goto enc;
               ops[0] = OPR(tt + 2, 2); ops[1] = OPI(wt); ops[2] = OPR(ri, 0); ops[3] = OPI(0); ops[4] = OPR(tt + 1, 0); ops[5] = OPI(0); ops[6] = OPI(0);
               if (!put_ins(fetch, flen, &fcap, 11724, 7, ops)) goto enc;
               src = tt + 3; wt = 0;
            }
            ops[0] = OPR(x, 0); ops[1] = OPI(wt); ops[2] = OPR(src, 0); ops[3] = OPI(0); ops[4] = OPI(sd); ops[5] = OPI(0);
            if (!put_ins(fetch, flen, &fcap, 11753, 6, ops)) goto enc;
         }
         for (i = 0; i < nu; i++) {                                       /* the slot pointers: R<p>:R<p+1> = [U0/8 + 8 * i], token 3 */
            ops[0] = OPR(kk + i, 0); ops[1] = OPI(0); ops[2] = OPI(i); if (!put_ins(fetch, flen, &fcap, i ? 12715 : 574, i ? 3 : 2, ops)) goto enc;
            ops[0] = OPR(ts_p[i], 2); ops[1] = OPI(3ull << 20); ops[2] = OPI(0x20000832u); ops[3] = (struct agx3_op){.kind = OPK_UNI, .v = ushift, .imm = 8};
            ops[4] = OPI(0); ops[5] = OPR(kk + i, 0); ops[6] = OPI(0); ops[7] = OPI(0); ops[8] = OPI(8);
            if (!put_ins(fetch, flen, &fcap, 13564, 9, ops)) goto enc;
         }
      }
      /* P9HANG round 23: slot-1 attributes (vs_slot1_mask) are fetched after the slot-0 ones from their own address pair R<a1>_R<a1+1> = (SR_INSTID or SR_VERTEXID) * vs_stride1 + U6/8, two
       * registers above the export / scratch base (the same rld + imadd32 forms as slot 0's, other registers); slot 0 keeps R0_R1 and its bytes are unchanged when the mask is 0 */
      unsigned a1 = 0, base = 0, ord[16], nord = 0;
      bool wptr = table;     /* table mode: the first fetch waits for the slot pointer loads (token 3) */
      if (key->vs_slot1_mask) {
         if (key->vs_stride1 == 0 || key->vs_stride1 > 0xfff) { snprintf(err, errsz, "general vertex mode: slot 1 stride %u", key->vs_stride1); return 1; }
         a1 = (sreg + 1) & ~1u;
         sreg = a1 + 2;
         *gpr_hi = sreg;
      }
      if (table) {
         for (unsigned sl = 0; sl < 16; sl++) for (a = 0; a < key->vs_nattr; a++) if (key->vs_attr[a].slot == sl) ord[nord++] = a;
      } else {
      for (a = 0; a < key->vs_nattr; a++) if (!(key->vs_slot1_mask >> a & 1u)) ord[nord++] = a;
      for (a = 0; a < key->vs_nattr; a++) if (key->vs_slot1_mask >> a & 1u) ord[nord++] = a;
      }
      for (unsigned oi = 0; oi < nord; oi++) {
         a = ord[oi];
         if (!table && (key->vs_slot1_mask >> a & 1u) && base == 0) {
            base = a1;
            ops[0] = OPR(a1, 0); ops[1] = OPI(0x100000); ops[2] = (struct agx3_op){.kind = OPK_SR, .v = key->vs_inst1 ? SR_INSTID : SR_VERTEXID}; ops[3] = OPI(0);
            if (!put_ins(fetch, flen, &fcap, 14980, 4, ops)) goto enc;
            ops[0] = OPR(a1, 2); ops[1] = OPI(0x1000000); ops[2] = OPR(a1, 0); ops[3] = OPI(0x10); ops[4] = OPI(key->vs_stride1);
            ops[5] = (struct agx3_op){.kind = OPK_UNI, .v = 6 + ushift, .imm = 8}; ops[6] = OPI(0);
            if (!put_ins(fetch, flen, &fcap, 11721, 7, ops)) goto enc;
         }
         unsigned fm = key->vs_attr[a].fmt, nc = fm == AGX3C_VF_F32 ? key->vs_attr[a].ncomp : vfmt_ncomp[fm], off = key->vs_attr[a].offset;
         if (nc < 1 || nc > 4 || off > 0x1000 || (fm == AGX3C_VF_F32 && off + 4 * nc > 0x1010)) { snprintf(err, errsz, "general vertex mode: attribute %u: %u components at byte offset %u (1..4 components at offsets up to 0x1000: g_v_attr_bigoff)", a, nc, off); return 1; }
         if (nin + nc > maxcomp) { snprintf(err, errsz, "general vertex mode: more than %u fetched components", maxcomp); return 1; }
         if (fm == AGX3C_VF_F32) {
            ops[0] = OPR(r, nc == 1 ? 0 : nc); ops[1] = OPI((uint64_t)GEN_FETCH_TOK << 20 | (wptr ? 1ull << 26 : 0)); ops[2] = OPI(0x20000800u | ldfmt[nc]);
            if (table) { ops[3] = OPR(ts_p[slot_i[key->vs_attr[a].slot]], 2); ops[4] = OPI(0); ops[5] = OPR(ts_x[slot_i[key->vs_attr[a].slot]], 0); ops[6] = OPI(0); ops[7] = OPI(off); ops[8] = OPI(1); }
            else { ops[3] = OPR(base, 2); ops[4] = OPI(0); ops[5] = OPI(0); ops[6] = OPI(off); ops[7] = OPI(1); }
            if (!put_ins(fetch, flen, &fcap, table ? ldop[nc] - 6 : ldop[nc], table ? 9 : 8, ops)) goto enc;
            wptr = false;
            for (k = 0; k < nc; k++) pend->regs[(r + k) >> 5] |= 1u << ((r + k) & 31);
         } else {
            /* raw element into scratch: 16 bit (op13525, R<s>L), 32 bit (op13534), 64 bit (op13570 / op13552 for four halves) */
            unsigned bytes = vfmt_bytes[fm], lop = bytes <= 2 ? 13525 : bytes == 4 ? 13534 : fm == AGX3C_VF_HALF4 ? 13552 : 13570;
            unsigned lfm = bytes == 1 ? 0x810 /* GG2SPEC B.3: the 8-bit element into a half (oracle v.metal: op13519 #0x20000810; the address-register form of it is NOT in the oracle: probe P-B2) */ : bytes == 2 ? 0x811 : bytes == 4 ? 0x831 : fm == AGX3C_VF_HALF4 ? 0x8f1 : 0x832;
            struct agx3_op d = OPR(sreg, bytes == 8 ? 2 : 0);
            if (bytes <= 2) d.half = 1;
            if (sreg + (bytes == 8 ? 2 : 1) > 120) { snprintf(err, errsz, "general vertex mode: %u registers for fetch scratch", sreg + 2); return 1; }
            ops[0] = d; ops[1] = OPI((uint64_t)GEN_FETCH_TOK << 20 | (wptr ? 1ull << 26 : 0)); ops[2] = OPI(0x20000000u | lfm);
            if (table) { ops[3] = OPR(ts_p[slot_i[key->vs_attr[a].slot]], 2); ops[4] = OPI(0); ops[5] = OPR(ts_x[slot_i[key->vs_attr[a].slot]], 0); ops[6] = OPI(0); ops[7] = OPI(off); ops[8] = OPI(1); }
            else { ops[3] = OPR(base, 2); ops[4] = OPI(0); ops[5] = OPI(0); ops[6] = OPI(off); ops[7] = OPI(1); }
            if (!put_ins(fetch, flen, &fcap, table ? lop - 6 : lop, table ? 9 : 8, ops)) goto enc;
            wptr = false;
            conv[nconv].fmt = fm; conv[nconv].s = sreg; conv[nconv++].f = r;
            sreg += bytes == 8 ? 2 : 1;
            if (sreg > *gpr_hi) *gpr_hi = sreg;
         }
         for (k = 0; k < nc; k++) {
            unsigned pk = fm == AGX3C_VF_UNORM8X4_BGRA ? bgra_perm[k] : k;
            agx3_vabi.in[agx3_vabi.nin].loc = key->vs_attr[a].nir_loc; agx3_vabi.in[agx3_vabi.nin].comp = k; agx3_vabi.in[agx3_vabi.nin++].reg = r + pk;
         }
         nin += nc; r += nc;
      }
      if (nconv) {
         /* the unpack block: every form below is a captured one (g_v_fmt_norm / g_v_mesh listings, tests/capg_rows.tsv); the first instruction waits for the fetch token */
         uint64_t wait = 1ull << (23 + GEN_FETCH_TOK);
         for (a = 0; a < nconv; a++) {
            unsigned fm = conv[a].fmt, s = conv[a].s, f = conv[a].f;
            struct agx3_op sl = OPR(s, 0), sh = OPR(s, 0), s1 = OPR(s + 1, 0);
            sl.half = 1; sh.half = 2;
            ops[0] = OPR(f, 2); ops[1] = OPI(wait); ops[2] = OPI(4); ops[3] = sl; ops[4] = OPI(0x10);
#define UNP(id, n) do { if (!put_ins(fetch, flen, &fcap, (id), (n), ops)) goto enc; wait = 0; } while (0)
            switch (fm) {
            case AGX3C_VF_UNORM8X4: case AGX3C_VF_UNORM8X4_BGRA:
               UNP(14433, 5); ops[0] = OPR(f + 2, 2); ops[1] = OPI(0); ops[3] = sh; UNP(14433, 5); break;
            case AGX3C_VF_SNORM8X4:          /* oracle v_char4n: op14433 mode 5 (unorm8 is mode 4) */
               ops[2] = OPI(5); UNP(14433, 5); ops[0] = OPR(f + 2, 2); ops[1] = OPI(0); ops[2] = OPI(5); ops[3] = sh; UNP(14433, 5); break;
            case AGX3C_VF_SINT16X2: case AGX3C_VF_UINT16X2: case AGX3C_VF_SINT16X4: case AGX3C_VF_UINT16X4: case AGX3C_VF_UINT16X1: case AGX3C_VF_SINT16X1: {
               /* oracle y_short2: `op11084 R<d>, #wait|0x20, R<s>L/H, #0x18, #0x0` sign-extends a half into 32 bits; the unsigned forms take modifier #0x10 (the zero-extended half of the same
                * instruction family: x_ushort2 / x_ushort4 against x_short2 / x_short4 differ in exactly this bit for op11830 / op11822 / op11111) */
               const unsigned n = vfmt_ncomp[fm], mod = (fm == AGX3C_VF_SINT16X2 || fm == AGX3C_VF_SINT16X4 || fm == AGX3C_VF_SINT16X1) ? 0x18 : 0x10;
               for (unsigned q = 0; q < n; q++) {
                  struct agx3_op h = OPR(s + (q >> 1), 0);
                  h.half = (q & 1) ? 2 : 1;
                  ops[0] = OPR(f + q, 0); ops[1] = OPI(wait | 0x20); ops[2] = h; ops[3] = OPI(mod); ops[4] = OPI(0); UNP(11084, 5);
               }
               break; }
            case AGX3C_VF_UINT8X4: case AGX3C_VF_UINT8X2: {
               /* oracle x_uchar4: bytes 1 / 3 = op17168 (bit-field extract of 8 bits at 8 of a half), bytes 0 / 2 = op445 (the half AND 0xff); R8G8_UINT (oracle v_uchar2bits: the
                * two bytes are one 16-bit load into a half, then the same extract of byte 1) is the low half alone */
               for (unsigned q = 0; q < (fm == AGX3C_VF_UINT8X2 ? 1u : 2u); q++) {
                  struct agx3_op h = OPR(s, 0);
                  h.half = q ? 2 : 1;
                  ops[0] = OPR(f + 2 * q + 1, 0); ops[1] = OPI(wait | 0x20); ops[2] = OPI(0); ops[3] = h; ops[4] = OPI(0x20); ops[5] = OPI(8); ops[6] = OPI(8); UNP(17168, 7);
                  ops[0] = OPR(f + 2 * q, 0); ops[1] = OPI(0x20); ops[2] = h; ops[3] = OPI(0x10); ops[4] = OPI(0xff); UNP(445, 5);
               }
               break; }
            case AGX3C_VF_SINT8X4:
               /* oracle x_char4: byte k = (s << (24 - 8k)) >> 24 arithmetic: op15311 (shl, keeps s) then op16957 (ashr 24, the temp's last use); byte 3 is op16957 of s alone */
               for (unsigned q = 0; q < 3; q++) {
                  ops[0] = OPR(f + q, 0); ops[1] = OPI(wait | 0x20); ops[2] = OPI(0); ops[3] = OPR(s, 0); ops[4] = OPI(0x20); ops[5] = OPI(24 - 8 * q); ops[6] = OPI(0x20); UNP(15311, 7);
                  ops[0] = OPR(f + q, 0); ops[1] = OPI(0x20); ops[2] = OPR(f + q, 0); ops[3] = OPI(0x18); ops[4] = OPI(0x18); UNP(16957, 5);
               }
               ops[0] = OPR(f + 3, 0); ops[1] = OPI(0x20); ops[2] = OPR(s, 0); ops[3] = OPI(0x18); ops[4] = OPI(0x18); UNP(16957, 5);
               break;
            case AGX3C_VF_UNORM8X2: UNP(14433, 5); break;
            case AGX3C_VF_UNORM16X2: case AGX3C_VF_SNORM16X2: case AGX3C_VF_UNORM16X4: case AGX3C_VF_SNORM16X4: {
               unsigned mode = (fm == AGX3C_VF_UNORM16X2 || fm == AGX3C_VF_UNORM16X4) ? 6 : 7, w = (fm == AGX3C_VF_UNORM16X2 || fm == AGX3C_VF_SNORM16X2) ? 2 : 4;
               ops[0] = OPR(f, 2); ops[1] = OPI(wait | 0x20); ops[2] = OPI(mode); ops[3] = OPR(s, 0); ops[4] = OPI(0x10); UNP(14434, 5);
               if (w == 4) { ops[0] = OPR(f + 2, 2); ops[1] = OPI(0x20); ops[3] = OPR(s + 1, 0); UNP(14434, 5); }
               break; }
            case AGX3C_VF_UNORM10_10_10_2:
               ops[0] = OPR(f, 4); ops[1] = OPI(wait); ops[2] = OPI(8); ops[3] = OPR(s, 0); ops[4] = OPI(0x10); UNP(17758, 5); break;
            case AGX3C_VF_HALF1: case AGX3C_VF_HALF2: case AGX3C_VF_HALF4: {
               unsigned nc = vfmt_ncomp[fm], q;
               uint64_t w0 = wait;
               (void)s1;
               for (q = 0; q < nc; q++) {
                  struct agx3_op h = OPR(s + (q >> 1), 0);
                  h.half = (q & 1) ? 2 : 1;
                  ops[0] = OPR(f + q, 0); ops[1] = OPI(0); UNP(574, 2);        /* zero, then zero + half = the float (the fadd32 with a half source converts: g_v_fmt_norm sums half values this way) */
                  ops[0] = OPR(f + q, 0); ops[1] = OPI(q == 0 ? w0 | 0x20 : 0x20); ops[2] = OPR(f + q, 0); ops[3] = OPI(0x10); ops[4] = h; ops[5] = OPI(0x10); UNP(1021, 6);
               }
               break; }
            /* GG2SPEC B.3 (AGX3C_GG_VFMT; oracle probes/vfmt/out/v/pipelines.dis): every form is an oracle one, the operand registers are ours */
            case AGX3C_VF_UNORM8X1: case AGX3C_VF_SNORM8X1:        /* op14432 #4 / #5 (single unorm8 / snorm8) of the loaded half */
               ops[0] = OPR(f, 0); ops[2] = OPI(fm == AGX3C_VF_UNORM8X1 ? 4 : 5); UNP(14432, 5); break;
            case AGX3C_VF_SNORM8X2:                                /* op14433 #5 (two snorm8 of a half) */
               ops[2] = OPI(5); UNP(14433, 5); break;
            case AGX3C_VF_UNORM16X1: case AGX3C_VF_SNORM16X1:      /* op14432 #6 / #7 (single unorm16 / snorm16) */
               ops[0] = OPR(f, 0); ops[2] = OPI(fm == AGX3C_VF_UNORM16X1 ? 6 : 7); UNP(14432, 5); break;
            case AGX3C_VF_UINT8X1:                                 /* the half is the value: widen with the AND 0xff of UINT8X4 */
               ops[0] = OPR(f, 0); ops[1] = OPI(wait | 0x20); ops[2] = sl; ops[3] = OPI(0x10); ops[4] = OPI(0xff); UNP(445, 5); break;
            case AGX3C_VF_SINT8X1: case AGX3C_VF_SINT8X2:          /* bytes 0 (, 1) as SINT8X4: shl (24 - 8k), ashr 24 */
               for (unsigned q = 0; q < (fm == AGX3C_VF_SINT8X1 ? 1u : 2u); q++) {
                  ops[0] = OPR(f + q, 0); ops[1] = OPI(wait | 0x20); ops[2] = OPI(0); ops[3] = OPR(s, 0); ops[4] = OPI(0x20); ops[5] = OPI(24 - 8 * q); ops[6] = OPI(0x20); UNP(15311, 7);
                  ops[0] = OPR(f + q, 0); ops[1] = OPI(0x20); ops[2] = OPR(f + q, 0); ops[3] = OPI(0x18); ops[4] = OPI(0x18); UNP(16957, 5);
               }
               break;
            case AGX3C_VF_RG11B10F:                                /* op17757 R0_R1_R2, #wait, #0xc, R<s> */
               ops[0] = OPR(f, 3); ops[1] = OPI(wait); ops[2] = OPI(0xc); ops[3] = OPR(s, 0); ops[4] = OPI(0x10); UNP(17757, 5); break;
            case AGX3C_VF_UINT10_10_10_2:                          /* op17165 bit-field extracts (0, 10) (10, 10) (20, 10), op17219 >> 30 */
               for (unsigned q = 0; q < 3; q++) {
                  ops[0] = OPR(f + q, 0); ops[1] = OPI(wait | 0x20); ops[2] = OPI(0); ops[3] = OPR(s, 0); ops[4] = OPI(0x20); ops[5] = OPI(10 * q); ops[6] = OPI(10); UNP(17165, 7);
               }
               ops[0] = OPR(f + 3, 0); ops[1] = OPI(0x20); ops[2] = OPI(0); ops[3] = OPR(s, 0); ops[4] = OPI(0x10); ops[5] = OPI(0x1e); ops[6] = OPI(2); UNP(17165, 7);   /* the oracle's op17219 >> 30 is not encodable by the black box: the 2-bit field extract is the same value */
               break;
            default: break;
            }
#undef UNP
         }
      }
      pend->tok = GEN_FETCH_TOK;
      *npend = 1;
   } else
      *npend = 0;
   if (key->vs_hwlayer && key->vs_vpidx) { snprintf(err, errsz, "general vertex mode: a hardware layer and a viewport index in one pipeline (Apple's combined select word is not captured)"); return 1; }
   if (r + 4 + key->vs_nvary + key->vs_vpidx + (key->vs_hwlayer ? 1u : 0u) + (key->vs_points ? 1u : 0u) > 120) { snprintf(err, errsz, "general vertex mode: %u registers for fetch and export", r + 4 + key->vs_nvary + key->vs_vpidx + (key->vs_hwlayer ? 1u : 0u) + (key->vs_points ? 1u : 0u)); return 1; }
   *out_reg0 = r;
   for (k = 0; k < 4; k++) { agx3_vabi.out[agx3_vabi.nout].loc = 0; agx3_vabi.out[agx3_vabi.nout].comp = k; agx3_vabi.out[agx3_vabi.nout++].reg = r + k; }
   const unsigned P = key->vs_points ? 1u : 0u;
   for (k = 0; k < key->vs_nvary; k++) { agx3_vabi.out[agx3_vabi.nout].loc = 1 + key->vs_vary[k].location; agx3_vabi.out[agx3_vabi.nout].comp = key->vs_vary[k].component; agx3_vabi.out[agx3_vabi.nout++].reg = r + 4 + k; }
   if (P) { agx3_vabi.out[agx3_vabi.nout].loc = AGX3_VABI_PSIZE; agx3_vabi.out[agx3_vabi.nout].comp = 0; agx3_vabi.out[agx3_vabi.nout++].reg = r + 4 + key->vs_nvary; }   /* GSPOINT (POINTS): the point size, the output after the varyings (HW run 2026-11-30: a size at output 4 shifted every varying by one) */
   if (key->vs_hwlayer) { agx3_vabi.out[agx3_vabi.nout].loc = AGX3_VABI_LAYER; agx3_vabi.out[agx3_vabi.nout].comp = 0; agx3_vabi.out[agx3_vabi.nout++].reg = r + 4 + P + key->vs_nvary; }   /* LAYERED4 GSLAYERHW: the last output slot */
   if (key->vs_vpidx) { agx3_vabi.out[agx3_vabi.nout].loc = AGX3_VPOUT_LOC; agx3_vabi.out[agx3_vabi.nout].comp = 0; agx3_vabi.out[agx3_vabi.nout++].reg = r + 4 + P + key->vs_nvary; }     /* GEO4: the LAST export */
   return 0;
enc:
   snprintf(err, errsz, "general vertex mode: the encoder refuses a fetch instruction");
   return 1;
}

/* the export block for the outputs 0 .. n-1 held in R<reg0> .. R<reg0 + n - 1>.
 * P9HANG.md round 6: by default every group of 7 re-stages U0..U6, i.e. a group's copy into U<i> follows the previous group's export that read U<i> with no wait on it. Apple's export blocks never
 * write a staging word an export has already read (0 of 80 vertex programs in gpudb, 548 U-destination instructions; dwm's pass-9 VS: two groups of 6 on U0..U5 and U6..U11).
 * AGX3C_VSEXP=1 (per process, read at each compile): output k is staged in U<k> (no re-use; tokens and waits as before). Default 0 = the old bytes. */
static bool vs_generic_block(unsigned n, unsigned reg0, bool fetched, uint64_t gg_mask, uint8_t **buf, size_t *len, size_t *cap)
{
   unsigned g0, i, m;
   const char *ve = getenv("AGX3C_VSEXP");
   /* LINKAGE2 (VSEXP, retired): the re-staging form shows word U6 of group g with the value of group g+1 (interface-packing, many-semantics: U0..U5 intact, programs with 7 or fewer exports never wrong).
    * With the bit and more than 7 exports every output gets its own word (Apple vsmany.metal: 36 exports on fresh words U0..U35, never re-staged); 7 or fewer exports: the old bytes. The words above U15 need the 32-word
    * window of the vertex ESL block (agxumd_front.c, same bit). */
   const bool distinct = (ve && strtoul(ve, NULL, 0) != 0) || (n > 7 && n <= 36);
   const unsigned gw = 7u;
   for (g0 = 0; g0 < n; g0 += gw) {
      m = n - g0 < gw ? n - g0 : gw;
      for (i = 0; i < m; i++) {
         uint8_t b[8];
         if (distinct) {
            struct agx3_op ops[5];
            ops[0] = (struct agx3_op){.kind = OPK_UNI, .v = g0 + i, .imm = 4}; ops[1] = OPI(0); ops[2] = OPI((g0 == 0 && fetched ? 0x80000000ull : 0) | (uint64_t)(i + 1) << 20);
            ops[3] = OPR(reg0 + g0 + i, 0); ops[4] = OPI(0x10);
            if (!put_ins(buf, len, cap, 612, 5, ops)) return false;
            continue;
         }
         agx3c_copy8(i, reg0 + g0 + i, i + 1, g0 == 0 && fetched, b);
         if (!join(buf, len, cap, b, 8)) return false;
      }
      for (i = 0; i < m; i++) {
         struct agx3_op ops[4];
         ops[0] = OPI(1ull << (23 + i + 1)); ops[1] = OPI(g0 + i); ops[2] = (struct agx3_op){.kind = OPK_UNI, .v = distinct ? g0 + i : i, .imm = 4}; ops[3] = OPI((uint64_t)(i + 1) << 20 | 0x10);
         if (!put_ins(buf, len, cap, 17766, 4, ops)) return false;
      }
   }
   return true;
}

/* LINKAGE2 (AGX3C_GG_PSINARR): a pixel input array (one multi-row element: `float4 color[3] : COLOR`, dcl_indexrange) is read with load_(interpolated_)input at a row offset.  The back end takes only offset 0.  A
 * constant offset k becomes the slot location + k; a dynamic offset becomes one load per row (num_slots of them) and a select chain on `offset == k` (the hardware sees ordinary interpolations). */
static bool lower_psinarr(nir_shader *s)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   bool prog = false;
   nir_builder b = nir_builder_create(impl);
   nir_foreach_block_safe(blk, impl)
      nir_foreach_instr_safe(ins, blk) {
         if (ins->type != nir_instr_type_intrinsic) continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(ins);
         unsigned oi;
         if (in->intrinsic == nir_intrinsic_load_interpolated_input) oi = 1;
         else if (in->intrinsic == nir_intrinsic_load_input) oi = 0;
         else continue;
         nir_io_semantics sem = nir_intrinsic_io_semantics(in);
         if (nir_src_is_const(in->src[oi])) {
            unsigned k = nir_src_as_uint(in->src[oi]);
            if (!k) continue;
            b.cursor = nir_before_instr(&in->instr);
            sem.location += k; sem.num_slots = 1;
            nir_intrinsic_set_io_semantics(in, sem);
            nir_src_rewrite(&in->src[oi], nir_imm_int(&b, 0));
            prog = true;
            continue;
         }
         unsigned n = sem.num_slots;
         if (n < 2 || n > 32) continue;
         b.cursor = nir_before_instr(&in->instr);
         nir_def *off = in->src[oi].ssa, *r = NULL;
         for (unsigned k = n; k-- > 0;) {
            nir_intrinsic_instr *cl = nir_instr_as_intrinsic(nir_instr_clone(s, &in->instr));
            nir_builder_instr_insert(&b, &cl->instr);
            nir_io_semantics cs = sem;
            cs.location += k; cs.num_slots = 1;
            nir_intrinsic_set_io_semantics(cl, cs);
            nir_src_rewrite(&cl->src[oi], nir_imm_int(&b, 0));
            r = r ? nir_b32csel(&b, nir_ieq32(&b, off, nir_imm_int(&b, (int)k)), &cl->def, r) : &cl->def;
         }
         nir_def_replace(&in->def, r);
         prog = true;
      }
   if (prog)
      nir_progress(true, impl, nir_metadata_none);
   return prog;
}

/* ZONLYPIPE: gl_FragCoord.z of a pixel program is read as an ordinary noperspective varying at VARYING_SLOT_VAR0 + AGX3C_ZPOS_LOC (component 0); the vertex stage exports z / w there (be/agx3_isel.c vert_epilogue).
 * Apple's own binding for z (a CF entry of the position output) is uncaptured; the noperspective varying uses the captured CF shape (r2_f_interp_noperspective). */
#define AGX3C_ZPOS_LOC 31u
static bool lower_zpos_ps(nir_shader *s)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   bool prog = false;
   nir_foreach_block(block, impl)
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_load_frag_coord_z)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         nir_builder b = nir_builder_at(nir_before_instr(instr));
         nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_NOPERSPECTIVE);
         nir_io_semantics sem = {.location = VARYING_SLOT_VAR0 + AGX3C_ZPOS_LOC, .num_slots = 1};
         nir_def *v = nir_load_interpolated_input(&b, 1, 32, bary, nir_imm_int(&b, 0), .base = 0, .component = 0, .dest_type = nir_type_float32, .io_semantics = sem);
         nir_def_rewrite_uses(&in->def, v);
         nir_instr_remove(instr);
         prog = true;
      }
   if (prog)
      nir_progress(true, impl, nir_metadata_none);
   return prog;
}

/* LAYERED4 (GSLAYERPS): SV_RenderTargetArrayIndex read by the pixel stage (load_layer_id) becomes a flat uint input at varying location VAR0 + loc: the geometry shader's record carries the layer in a cell and the
 * passthrough vertex program exports it like any flat varying (Apple's own fragments of g8 / g9 read the layer through a flat varying, `iid`, not through a layer register).  false when the program has none */
static bool lower_layer_ps_i(nir_shader *s, unsigned loc, nir_intrinsic_op op)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   bool prog = false;
   nir_foreach_block(block, impl)
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(instr)->intrinsic != op)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         nir_builder b = nir_builder_at(nir_before_instr(instr));
         nir_io_semantics sem = {.location = VARYING_SLOT_VAR0 + loc, .num_slots = 1};
         nir_def *v = nir_load_input(&b, 1, 32, nir_imm_int(&b, 0), .base = 0, .component = 0, .dest_type = nir_type_uint32, .io_semantics = sem);
         nir_def_rewrite_uses(&in->def, v);
         nir_instr_remove(instr);
         prog = true;
      }
   if (prog)
      nir_progress(true, impl, nir_metadata_none);
   return true;
}

static bool lower_layer_ps(nir_shader *s, unsigned loc) { return lower_layer_ps_i(s, loc, nir_intrinsic_load_layer_id); }
/* GSPOINT (GSPRIMID): SV_PrimitiveID of a pixel program fed by a GS that writes it is the same flat uint varying (the GS's value, D3D11) */
static bool lower_primid_ps(nir_shader *s, unsigned loc) { return lower_layer_ps_i(s, loc, nir_intrinsic_load_primitive_id); }

/* GEO4 (VPARRAY): a pixel program's read of SV_ViewportArrayIndex is an ordinary FLAT uint varying read of user location AGX3C_VPIDX_LOC (Apple g10_vp_psread: `op12704 R0_R1_R2, #0x2000800040, #0x7, #0x0`, no new
 * ISA form); the passthrough vertex program exports the raw index at that slot (agx3c_compile_passthrough_vs).  Refused when the program also reads the user varying at that location. */
static bool lower_vpidx_ps(nir_shader *s, char *err, size_t errsz)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   bool prog = false;
   nir_foreach_block(block, impl)
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic) continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic != nir_intrinsic_load_input && in->intrinsic != nir_intrinsic_load_interpolated_input) continue;
         if (nir_intrinsic_io_semantics(in).location == VARYING_SLOT_VAR0 + AGX3C_VPIDX_LOC) { snprintf(err, errsz, "the pixel program reads user varying location %u, which is the viewport index's slot", AGX3C_VPIDX_LOC); return false; }
      }
   nir_foreach_block(block, impl)
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic) continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic != nir_intrinsic_load_input || nir_intrinsic_io_semantics(in).location != VARYING_SLOT_VIEWPORT) continue;
         nir_io_semantics sem = nir_intrinsic_io_semantics(in);
         sem.location = VARYING_SLOT_VAR0 + AGX3C_VPIDX_LOC;
         nir_intrinsic_set_io_semantics(in, sem);
         prog = true;
      }
   if (prog) {
      nir_foreach_shader_in_variable(var, s)
         if (var->data.location == VARYING_SLOT_VIEWPORT) var->data.location = VARYING_SLOT_VAR0 + AGX3C_VPIDX_LOC;
      s->info.inputs_read &= ~VARYING_BIT_VIEWPORT;
      s->info.inputs_read |= BITFIELD64_BIT(VARYING_SLOT_VAR0 + AGX3C_VPIDX_LOC);
      nir_progress(true, impl, nir_metadata_all);
   }
   return true;
}

/* ---------------------------------------------------------------- GG4SPEC C.2: clip / cull distances of the pixel stage
 * The vertex stage exports each clip component as a smooth varying and each cull component as a noperspective `(c < 0) ? 1 : 0` varying (be/agx3_isel.c store_output).  The pixel stage reads them back here, as
 * ordinary interpolated inputs injected at the head of the program, and discards when any clip value is < 0 or any cull indicator is >= 1 - 2^-10 (Mesa's nir_lower_clip_fs rule: clip distances are linear in clip
 * space, so the interpolated value at a pixel centre is the hardware clipper's per-pixel decision; inside a triangle every barycentric weight is > 0, so the cull indicator only reaches 1 when all three vertices are negative). */
static bool lower_clipcull_ps(nir_shader *s, const struct agx3c_key *key, char *err, size_t errsz)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   if (key->ps_nclip + key->ps_ncull > 8) { snprintf(err, errsz, "clip / cull distances: %u + %u components (limit 8 in total)", key->ps_nclip, key->ps_ncull); return false; }
   {     /* LINKAGE2 CLIPRD: an explicit read of SV_ClipDistance (slots 17 / 18) is the vertex stage's smooth clip varying at VAR0 + clip_loc (+ 1) */
      nir_foreach_block(blk, impl)
         nir_foreach_instr(ins, blk) {
            if (ins->type != nir_instr_type_intrinsic) continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(ins);
            if (in->intrinsic != nir_intrinsic_load_interpolated_input && in->intrinsic != nir_intrinsic_load_input) continue;
            nir_io_semantics sem = nir_intrinsic_io_semantics(in);
            if (sem.location != VARYING_SLOT_CLIP_DIST0 && sem.location != VARYING_SLOT_CLIP_DIST1) continue;
            sem.location = VARYING_SLOT_VAR0 + key->ps_clip_loc + (sem.location - VARYING_SLOT_CLIP_DIST0);
            nir_intrinsic_set_io_semantics(in, sem);
         }
   }
   if (key->ps_cullval_loc) {     /* CULLRD: an explicit read of SV_CullDistance (slots 19 / 20) is the vertex stage's raw smooth value varying at VAR0 + cullval_loc (+ 1) */
      nir_foreach_block(blk, impl)
         nir_foreach_instr(ins, blk) {
            if (ins->type != nir_instr_type_intrinsic) continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(ins);
            if (in->intrinsic != nir_intrinsic_load_interpolated_input && in->intrinsic != nir_intrinsic_load_input) continue;
            nir_io_semantics sem = nir_intrinsic_io_semantics(in);
            if (sem.location != VARYING_SLOT_CULL_DIST0 && sem.location != VARYING_SLOT_CULL_DIST1) continue;
            sem.location = VARYING_SLOT_VAR0 + (key->ps_cullval_loc - 1) + (sem.location - VARYING_SLOT_CULL_DIST0);
            nir_intrinsic_set_io_semantics(in, sem);
         }
   }
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_def *any = NULL;
   for (unsigned pass = 0; pass < 2; pass++) {
      unsigned n = pass ? key->ps_ncull : key->ps_nclip, loc = pass ? key->ps_cull_loc : key->ps_clip_loc;
      for (unsigned k = 0; k < n; k++) {
         nir_def *bary = nir_load_barycentric_pixel(&b, 32, INTERP_MODE_SMOOTH);   /* GEOMISC CLIPCULLU: the cull indicator interpolates smooth (the noperspective cf entry is not proven to carry it) */
         nir_io_semantics sem = {.location = VARYING_SLOT_VAR0 + loc + k / 4, .num_slots = 1};
         nir_def *v = nir_load_interpolated_input(&b, 1, 32, bary, nir_imm_int(&b, 0), .base = 0, .component = k % 4, .dest_type = nir_type_float32, .io_semantics = sem);
         nir_def *c = pass ? nir_fge32(&b, v, nir_imm_float(&b, 1.0f - 1.0f / 32768.0f)) : nir_flt32(&b, v, nir_imm_float(&b, 0.0f));
         any = any ? nir_ior(&b, any, c) : c;
      }
   }
   if (any) nir_terminate_if(&b, any);
   nir_progress(true, impl, nir_metadata_none);
   return true;
}

/* ---------------------------------------------------------------- vertex */
static int compile_vs_nir(nir_shader *pre, const uint32_t *words, size_t nw, const struct agx3c_key *key, struct agx3c_result *out)
{
   int rc = 0;
   nir_shader *s = NULL;
   struct agx3_func fn;
   struct agx3c_prog prog = {0};
   struct agx3c_bytes body = {0};
   uint8_t *main_ = NULL; size_t mlen = 0, mcap = 0;
   char err[512];
   bool ok;
   uint8_t *gfetch = NULL; size_t gflen = 0;
   struct agx3c_pending gpend[1]; unsigned gnpend = 0, goutreg = 0, ggpr = 0;
   if ((unsigned)key->vs_base >= AGX3C_VSB_COUNT) { snprintf(out->error, sizeof out->error, "unknown vertex base %d", (int)key->vs_base); return 1; }
   const struct agx3c_vbase *bs = key->vs_generic ? &agx3c_vbases[AGX3C_VSB_NONE] : &agx3c_vbases[key->vs_base];     /* general mode: the record head of the position-only base (all four have the same preamble) */
   unsigned nin = (key->vs_fetch && !key->vs_generic) ? bs->nabi_in : 0;
   reset_opts(); agx3_opts.gg_mask = key->gg_mask; memcpy(agx3_opts.typed_fmt, key->typed_fmt, sizeof agx3_opts.typed_fmt);
   agx3_opts.vs_layer_max = key->vs_layer_n > 0 ? key->vs_layer_n - 1u : 0xffffu;
   agx3_opts.vs_nclip = key->vs_nclip; agx3_opts.vs_ncull = key->vs_ncull; agx3_opts.vs_clip_loc = key->vs_clip_loc; agx3_opts.vs_cull_loc = key->vs_cull_loc; agx3_opts.vs_cullval_loc = key->vs_cullval_loc;
   s = pre ? pre : agx3c_vert_spirv_to_nir_mem(words, nw, err, sizeof err);
   if (!s) FAIL("%s", err);
   agx3c_minprec = 1;      /* MINPREC (retired) */
   if (!agx3c_run_pipeline(s, false)) FAIL("NIR pipeline failed");
   /* CAPIMPL2 (AGX3C_GG_CAPIMPL, g4_vtex_vb C): a vertex program that samples has U0/8 = texture states, U2/8 = samplers; the vertex buffer pointers and every later word move up by 4 */
   const unsigned ushift = (key->gg_mask & AGX3C_GG_CAPIMPL) && agx3_vert_samples(s) ? 4u : 0u;
   if (ushift && key->vs_fetch && !key->vs_generic) FAIL("vertex textures with the fetch template of a base capture (its U0/8 is fixed; the general vertex mode moves it to U4/8)");
   if (key->vs_generic && vs_generic_setup(key, ushift, &gfetch, &gflen, gpend, &gnpend, &goutreg, &ggpr, err, sizeof err)) FAIL("%s", err);
   for (unsigned k = 0; k < nin; k++) {
      unsigned loc = bs->abi_in[k].loc, nl = 100 + loc;
      for (unsigned m = 0; m < key->nvin; m++) if (key->vin[m].attr_loc == loc) nl = key->vin[m].nir_loc;      /* inverse map; the last entry wins like the Python dict */
      agx3_vabi.in[agx3_vabi.nin].loc = nl; agx3_vabi.in[agx3_vabi.nin].comp = bs->abi_in[k].comp; agx3_vabi.in[agx3_vabi.nin++].reg = bs->abi_in[k].reg;
   }
   for (unsigned k = 0; k < (key->vs_generic ? 0 : bs->nabi_out); k++) {
      unsigned loc = bs->abi_out[k].loc, nl = loc;
      if (loc >= 1) {
         unsigned base = loc - 1, nir = 100 + base;
         for (unsigned m = 0; m < key->nvout; m++) if (key->vout[m].base_varying == base) nir = key->vout[m].nir_slot;
         nl = nir + 1;
      }
      agx3_vabi.out[agx3_vabi.nout].loc = nl; agx3_vabi.out[agx3_vabi.nout].comp = bs->abi_out[k].comp; agx3_vabi.out[agx3_vabi.nout++].reg = bs->abi_out[k].reg;
   }
   if (getenv("AGX3C_NIR_DUMP")) nir_print_shader(s, stderr);       /* coverage diagnosis: the NIR the back end sees */
   agx3_func_init(&fn);
   agx3_opts.no_spill = true;
   agx3_opts.no_near_hint = true;
   struct agx3_shader_info info;
   if (!agx3_compile_shader(s, &fn, &info, err, sizeof err)) { agx3_func_free(&fn); FAIL("%s", err); }
   if (!agx3c_prog_from_func(&prog, &fn)) { agx3_func_free(&fn); FAIL("out of memory"); }
   agx3_func_free(&fn);
   out->nlegalized = agx3c_legalize(&prog, err, sizeof err, &ok);
   if (!ok) FAIL("%s", err);
   agx3c_short_copies(&prog);
   struct agx3c_pending pend[8];
   unsigned npend = key->vs_generic ? gnpend : key->vs_fetch ? bs->nftok : 0;
   for (unsigned k = 0; k < npend; k++) {
      if (key->vs_generic) { pend[k] = gpend[k]; continue; }
      memcpy(pend[k].regs, bs->ftok[k].regs, sizeof pend[k].regs); pend[k].tok = bs->ftok[k].tok;
   }
   agx3c_add_waits(&prog, pend, npend, &ok);
   if (!ok) FAIL("the body contains an instruction with no known operand pattern");
   if (!regs_ok(&prog)) FAIL("regs: a register above the 126 limit");
   agx3c_enc_gg = key->gg_mask;
   if (!agx3c_assemble(&prog, &body, err, sizeof err)) FAIL("%s", err);
   if (key->want_listing || getenv("AGX3C_DEBUG")) out->listing = agx3c_prog_listing(&prog);     /* P9HANG round 6: the vertex body (the fetch / export blocks are not in the listing) */
   if (key->vs_generic) {
      if (gflen && !join(&main_, &mlen, &mcap, gfetch, gflen)) FAIL("out of memory");
   } else if (key->vs_fetch)
      for (unsigned k = 0; k < bs->nfetch; k++) if (!join(&main_, &mlen, &mcap, bs->fetch[k].bytes, bs->fetch[k].len)) FAIL("out of memory");
   if (!join(&main_, &mlen, &mcap, body.data, body.len)) FAIL("out of memory");
   if (key->vs_generic) {
      if (!vs_generic_block(4 + key->vs_nvary + key->vs_vpidx + (key->vs_hwlayer ? 1u : 0u) + (key->vs_points ? 1u : 0u), goutreg, gnpend != 0, key->gg_mask, &main_, &mlen, &mcap)) FAIL("general vertex mode: the encoder refuses an export instruction");
      uint8_t endb[4] = {0x0e, 0, 0, 0};
      if (!join(&main_, &mlen, &mcap, endb, 4)) FAIL("out of memory");
   } else
      for (unsigned k = 0; k < bs->nblock; k++) if (!join(&main_, &mlen, &mcap, bs->block[k].bytes, bs->block[k].len)) FAIL("out of memory");
   if (!ends_with_end(main_, mlen)) FAIL("end: the program does not end with end");
   {
      size_t size = bs->rec_size;
      unsigned grows = 0x80 + mlen > size;
      if (grows) size = (0x80 + mlen + 0x3f) & ~(size_t)0x3f;
      uint8_t *rec = calloc(1, size);
      if (!rec) FAIL("out of memory");
      memcpy(rec, bs->rec_head, 0x80);
      memcpy(rec + 0x80, main_, mlen);
      rec[0] = (uint8_t)size; rec[1] = (uint8_t)(size >> 8);
      out->record = rec; out->record_size = size; out->record_grows = grows;
   }
   out->code = main_; out->code_size = mlen; main_ = NULL;
   out->ninstr = key->vs_generic ? prog.n + 2 * (4 + key->vs_nvary + key->vs_vpidx + (key->vs_hwlayer ? 1u : 0u) + (key->vs_points ? 1u : 0u)) + 1 + (gflen ? 2 + key->vs_nattr : 0) : (key->vs_fetch ? bs->nfetch : 0) + prog.n + bs->nblock;
   if (key->vs_generic) out->nouts = 4 + key->vs_nvary + key->vs_vpidx + (key->vs_hwlayer ? 1u : 0u) + (key->vs_points ? 1u : 0u);
   out->num_gprs = info.num_gprs > ggpr ? info.num_gprs : ggpr; out->nbuf = info.nbuf;
   if (ushift) {      /* CAPIMPL2: the vertex texture map */
      out->vs_tex = 1; out->load_sampler = info.load_smp;
      out->bl_ntex = agx3_opts.bl_ntex; out->bl_nsmp = agx3_opts.bl_nsmp; memcpy(out->bl_tex_reg, agx3_opts.bl_tex_reg, sizeof out->bl_tex_reg); memcpy(out->bl_smp_reg, agx3_opts.bl_smp_reg, sizeof out->bl_smp_reg);
   }
done:
   free(main_);
   free(gfetch);
   agx3c_bytes_free(&body);
   agx3c_prog_free(&prog);
   if (s) ralloc_free(s);
   return rc;
}

/* the sample variants of the fs_tex template (capture g_r_tex9 programs 1..4, r_tex_lod): the 22-byte `smp` (op15677, 13 operands: more than the encoder's operand limit) differs from the plain one only in
 * a few bytes (operand 3 mode bits, operands 4 / 5: the immediate-float code of the lod / bias, or the offset). The differences, taken from the captured bytes:
 *   plain  0f06 1600 4181 6029 0118 0100 0000 0000 0080 0000 0000   (the template's driver-linked flavour has 4180: the same fields)
 *   lod 1  0f04 1600 4181 6029 0100 0100 4000 ...    lod 2 (r_tex_lod, driver-linked)  0f04 1600 4180 6029 0100 0100 8000 ...
 *   bias 4 0f05 1600 4581 6029 0100 0100 0001 ...    offset (1,0)  0f06 1600 4181 6329 0118 0100 0080 0100 0080 ...
 * and are applied as XOR patches to the template's bytes. */
static int tex_variant(uint8_t *tpl, unsigned kind)
{
   uint8_t *t = tpl + agx3c_tex_template_len - 22;
   static const uint8_t plain[22] = {0x0f,0x06,0x16,0x00,0x41,0x80,0x60,0x29,0x01,0x18,0x01,0x00,0,0,0,0,0,0x80,0,0,0,0};
   if (memcmp(t, plain, 22)) return 1;                  /* the template's sample is not the plain one: do not patch what we do not know */
   switch (kind) {
   case 1: t[1] = 0x04; t[9] = 0x00; t[12] = 0x40; break;
   case 2: t[1] = 0x04; t[9] = 0x00; t[12] = 0x80; break;
   case 3: t[1] = 0x05; t[4] = 0x45; t[9] = 0x00; t[13] = 0x01; break;
   case 4: t[6] = 0x63; t[13] = 0x80; t[14] = 0x01; break;
   default: return 1;
   }
   return 0;
}

/* ---------------------------------------------------------------- pixel */
static int compile_ps(const uint32_t *words, size_t nw, const struct agx3c_key *key, struct agx3c_result *out)
{
   int rc = 0;
   nir_shader *s = NULL;
   struct agx3_func fn;
   struct agx3c_prog prog = {0};
   struct agx3c_bytes body = {0};
   uint8_t *main_ = NULL; size_t mlen = 0, mcap = 0;
   char err[512];
   bool ok, tex = false;
   unsigned cslot = 0;
   struct agx3_pipeline_key pk = key->pipeline;
   {     /* MRTNULL0 (S10-W1): a NULL slot 0 with a bound target above it stays NONE: the mixed epilogue stores output i at the bound target's tile offset */
      bool oth = false;
      for (unsigned t = 1; t < AGX3_MAX_RT; t++) if (pk.rt_format[t] != AGX3_RTF_NONE) oth = true;
      if (pk.rt_format[0] == AGX3_RTF_NONE && !((pk.flags & AGX3_PK_MIXED_RT) && oth)) pk.rt_format[0] = AGX3_RTF_RGBA8_UNORM;
   }
   for (int pass = 0; pass < 2; pass++) {
      reset_opts(); agx3_opts.gg_mask = key->gg_mask; memcpy(agx3_opts.typed_fmt, key->typed_fmt, sizeof agx3_opts.typed_fmt);
      agx3_opts.fe_ms = AGX3_PK_SAMPLES(pk.flags);
      if (tex) agx3_opts.frag_texture = agx3_opts.frag_tail = true;
      out->const_words = 0;
      s = agx3c_frag_spirv_to_nir_cbuf(words, nw, err, sizeof err, out->const_data, AGX3C_CONST_WORDS, &out->const_words, &cslot);
      if (!s && !tex && !strncmp(err, "unsupported: texture sample", 27)) { tex = true; continue; }     /* the pixel shader samples: the captured fs_tex template path */
      break;
   }
   if (!s) FAIL("%s", err);
   agx3c_minprec = 1;      /* MINPREC (retired) */
   if (!agx3c_run_pipeline(s, false)) FAIL("NIR pipeline failed");
   if (!lower_clipcull_ps(s, key, err, sizeof err)) FAIL("%s", err);
   if (key->ps_layer && !lower_layer_ps(s, key->ps_layer - 1)) FAIL("layer: no load_layer_id");   /* LAYERED4 (GSLAYERPS) */
   if (key->ps_primid && !lower_primid_ps(s, key->ps_primid - 1)) FAIL("primid: no load_primitive_id");   /* GSPOINT (GSPRIMID) */
   if (key->gg_mask & AGX3C_GG_PSINARR) lower_psinarr(s);
   lower_zpos_ps(s);
   if (key->ps_vpidx && !lower_vpidx_ps(s, err, sizeof err)) FAIL("%s", err);     /* GEO4 VPARRAY */
   if (getenv("AGX3C_NIR_DUMP")) nir_print_shader(s, stderr);       /* coverage diagnosis: the NIR the back end sees */
   agx3_func_init(&fn);
   agx3_opts.no_spill = true;
   struct agx3_shader_info info;
   if (!agx3_compile_shader_key(s, &pk, &fn, &info, err, sizeof err)) { agx3_func_free(&fn); FAIL("%s", err); }
   if (!agx3c_prog_from_func(&prog, &fn)) { agx3_func_free(&fn); FAIL("out of memory"); }
   agx3_func_free(&fn);
   out->nlegalized = agx3c_legalize(&prog, err, sizeof err, &ok);
   if (!ok) FAIL("%s", err);
   if (tex && !info.frag_gentex) {
      struct agx3c_pending pend = {{0xf, 0, 0, 0}, 1};      /* the sample result R0..R3, token 1 (T.SMP_TOKEN) */
      agx3c_add_waits(&prog, &pend, 1, &ok);
      if (!ok) FAIL("the body contains an instruction with no known operand pattern");
      if (!join(&main_, &mlen, &mcap, agx3c_tex_template, agx3c_tex_template_len)) FAIL("out of memory");
      if (info.frag_tex_kind && tex_variant(main_ + mlen - agx3c_tex_template_len, info.frag_tex_kind)) FAIL("the encoder refuses the sample variant");
   }
   if (!regs_ok(&prog)) FAIL("regs: a register above the 126 limit");
   agx3c_enc_gg = key->gg_mask;
   if (!agx3c_assemble(&prog, &body, err, sizeof err)) FAIL("%s", err);
   if (!join(&main_, &mlen, &mcap, body.data, body.len)) FAIL("out of memory");
   if (key->want_listing || getenv("AGX3C_DEBUG")) out->listing = agx3c_prog_listing(&prog);
   if (!ends_with_end(main_, mlen)) { if (getenv("AGX3C_DEBUG") && out->listing) fputs(out->listing, stderr); FAIL("end: the program does not end with end"); }
   {
      size_t rl;
      uint8_t *rec = tex ? code_record(main_, mlen, agx3c_tex_pre, agx3c_tex_pre_len, &rl) : code_record(main_, mlen, agx3c_fs_pre, agx3c_fs_pre_len, &rl);
      if (!rec) FAIL("out of memory");
      out->record = rec; out->record_size = rl;
   }
   out->code = main_; out->code_size = mlen; main_ = NULL;
   out->ninstr = prog.n + (tex && !info.frag_gentex ? 8 : 0);
   out->num_gprs = info.num_gprs; out->nbuf = info.nbuf; out->nouts = info.frag_nouts; out->blend_tile = info.frag_blend_tile; out->ms_loop = info.frag_ms_loop; out->blend_const = info.frag_blend_const;   /* pixel: nbuf > AGX3_PS_CBV_FIRST_SLOT = a constant buffer is read (agx3_binding.h) */
   out->has_tex = info.frag_tex_on; out->tex_loc = info.frag_tex_loc;
   out->tex_reg1 = info.frag_tex_reg1; out->smp_reg1 = info.frag_smp_reg1;   /* D.25 */
   out->ps_zero_word = info.frag_zero_word;
   out->ps_depth_out = info.frag_depth_out;
   out->ps_tmask = info.frag_tmask;
   out->ustage_end = info.ustage_end;      /* section 19: a pixel program staging above U3 (the SampleGrad window U0/32) needs the 8-word pixel window block */
   out->bl_ntex = agx3_opts.bl_ntex; out->bl_nsmp = agx3_opts.bl_nsmp; memcpy(out->bl_tex_reg, agx3_opts.bl_tex_reg, sizeof out->bl_tex_reg); memcpy(out->bl_smp_reg, agx3_opts.bl_smp_reg, sizeof out->bl_smp_reg);   /* BINDLIM */
   out->ps_gentex = info.frag_gentex; if (info.frag_gentex) out->load_sampler = info.load_smp;   /* section 12: textures without the template (no coordinate slots 1, 2) */
   if (out->const_words) {   /* section 16: the constant-data buffer of the local tables is binding class 6 at pixel CBV slot b<cslot> (buffer slot 2 + cslot, the VA pair U(4 + 2 cslot)/8) */
      struct agx3c_cs_binding *e = &out->binding[out->nbindings++];
      e->cls = 6; e->space = 0; e->reg = cslot; e->slot = AGX3_PS_CBV_BUFFER_SLOT(cslot);
   }
   for (unsigned k = 0; k < agx3_opts.ps_uav_n && out->nbindings < AGX3C_MAX_CS_BINDINGS; k++) {   /* PSUAV: u<reg> at pixel buffer slot `slot` (agx3_binding.h AGX3_PS_UAV_BIND0) */
      struct agx3c_cs_binding *e = &out->binding[out->nbindings++];
      e->cls = agx3_opts.ps_uav_reg[k] & 0x80u ? 10 : 1; e->space = 0; e->reg = agx3_opts.ps_uav_reg[k] & 0x7fu; e->slot = agx3_opts.ps_uav_slot[k];   /* S5W1: class 10 = a pixel buffer SRV t<reg> (only loaded) at its pixel buffer cell */
   }
   for (unsigned k = 0; k < agx3_opts.ps_img_n && out->nbindings < AGX3C_MAX_CS_BINDINGS; k++) {   /* CAPIMPL5: RW texture u<reg> = state element k */
      struct agx3c_cs_binding *e = &out->binding[out->nbindings++];
      e->cls = 4; e->space = 0; e->reg = agx3_opts.ps_img_reg[k]; e->slot = k;
   }
   for (unsigned k = 0; k < agx3_opts.ps_roimg_n && out->nbindings < AGX3C_MAX_CS_BINDINGS; k++) {   /* PSIMGRO: u<reg> is the ordinary pixel texture t<slot> (class 11) */
      struct agx3c_cs_binding *e = &out->binding[out->nbindings++];
      e->cls = 11; e->space = 0; e->reg = agx3_opts.ps_roimg_u[k]; e->slot = agx3_opts.ps_roimg_t[k];
   }
   if (agx3_opts.ps_bsz_cell && out->nbindings + 1 + agx3_opts.ps_bsz_n <= AGX3C_MAX_CS_BINDINGS) {   /* PSBUFSZ: class 12 = the size table's cell, class 13 = one entry (reg = key) */
      struct agx3c_cs_binding *e = &out->binding[out->nbindings++];
      e->cls = 12; e->space = 0; e->reg = agx3_opts.ps_bsz_cell - 1; e->slot = AGX3_PS_CBV_BUFFER_SLOT(agx3_opts.ps_bsz_cell - 1);
      for (unsigned k = 0; k < agx3_opts.ps_bsz_n; k++) {
         e = &out->binding[out->nbindings++];
         e->cls = 13; e->space = agx3_opts.ps_bsz_ssbo >> k & 1; e->reg = agx3_opts.ps_bsz_key[k]; e->slot = k;   /* space 1 = PSBUFSZ2: a bytes query */
      }
   }
   out->ps_img = agx3_opts.ps_img_n;
   out->ps_img_form = agx3_opts.ps_img_form;
   if (agx3_opts.ps_uav_side)
      out->ps_uav = 1u | (agx3_opts.ps_uav_early ? 2u : 4u);
   out->nvarying = info.frag_nslots < 32 ? info.frag_nslots : 32;
   for (unsigned k = 0; k < out->nvarying; k++) {
      out->varying[k].slot = k + 1 + info.frag_slot_base; out->varying[k].location = info.frag_slot_loc[k]; out->varying[k].component = info.frag_slot_comp[k];
      out->varying[k].mode = info.frag_slot_mode[k]; out->varying[k].cf = info.frag_slot_cf[k];
   }
done:
   free(main_);
   agx3c_bytes_free(&body);
   agx3c_prog_free(&prog);
   if (s) ralloc_free(s);
   return rc;
}

/* ---------------------------------------------------------------- compute */
static int compile_cs_nir(nir_shader *s, const struct agx3c_key *key, struct agx3c_result *out);
static int compile_cs(const uint32_t *words, size_t nw, const struct agx3c_key *key, struct agx3c_result *out)
{
   int rc = 0;
   nir_shader *s = NULL;
   char err[512];
   reset_opts(); agx3_opts.gg_mask = key->gg_mask; memcpy(agx3_opts.typed_fmt, key->typed_fmt, sizeof agx3_opts.typed_fmt);
#ifdef AGX3C_WITH_DXIL
   unsigned cbind = 0;
   for (unsigned b = 0; b < out->nbindings; b++)
      if (out->binding[b].cls <= 2 && out->binding[b].slot + 1 > cbind) cbind = out->binding[b].slot + 1;
   bool cbuf_ok = key->compact_slots && out->nbindings < AGX3C_MAX_CS_BINDINGS;
   unsigned nb0 = out->nbindings;
   s = agx3c_dxil_cs_to_nir(words, nw, err, sizeof err, cbind, out->const_data, cbuf_ok ? &out->const_words : NULL, key, out);
   if (s && out->nbindings > nb0) cbind++;      /* GG5SPEC T.3: the size table (class 9) took slot cbind, the constant-data buffer is after it */
   if (s && out->const_words) {   /* section 15: the constant-data buffer is binding class 6 at the slot after the kernel's buffers */
      struct agx3c_cs_binding *e = &out->binding[out->nbindings++];
      e->cls = 6; e->space = 0; e->reg = 0; e->slot = cbind;
   }
#else
   (void)words; (void)nw;
   snprintf(err, sizeof err, "compute shaders need the DXIL front end (AGX3C_WITH_DXIL)");
#endif
   if (!s) FAIL("%s", err);
   rc = compile_cs_nir(s, key, out);
   s = NULL;
done:
   return rc;
}

/* the back half of compile_cs: NIR of a compute kernel (consumed) -> code + properties */
static int compile_cs_nir(nir_shader *s, const struct agx3c_key *key, struct agx3c_result *out)
{
   int rc = 0;
   struct agx3_func fn;
   struct agx3c_prog prog = {0};
   struct agx3c_bytes body = {0};
   char err[512];
   (void)key;
   agx3c_minprec = 1;      /* MINPREC (retired) */
   if (key->gg_mask & (AGX3C_GG_OITCHAIN | AGX3C_GG_VKD3DCSLOC)) agx3c_dynidx_lower_cs(s);      /* OITCHAIN part B (OITB-DECODE B3): a dynamically indexed local array becomes if-else trees, as in the pixel / vertex front ends */
   if (!agx3c_run_pipeline(s, false)) FAIL("NIR pipeline failed");
   if (getenv("AGX3C_NIR_DUMP")) nir_print_shader(s, stderr);       /* coverage diagnosis: the NIR the back end sees */
   agx3_func_init(&fn);
   struct agx3_shader_info info;
   if (!agx3_compile_shader(s, &fn, &info, err, sizeof err)) { agx3_func_free(&fn); FAIL("%s", err); }
   if (!agx3c_prog_from_func(&prog, &fn)) { agx3_func_free(&fn); FAIL("out of memory"); }
   agx3_func_free(&fn);
   agx3c_enc_gg = key->gg_mask;
   if (!agx3c_assemble(&prog, &body, err, sizeof err)) FAIL("%s", err);
   if (agx3c_align_end(&prog, &body)) {
      agx3c_bytes_free(&body);
      agx3c_enc_gg = key->gg_mask;
      if (!agx3c_assemble(&prog, &body, err, sizeof err)) FAIL("%s", err);
   }
   if (body.off[prog.n - 1] % 4) FAIL("end is not 4-byte aligned after the rule");
   out->code = body.data; out->code_size = body.len; body.data = NULL;
   out->ninstr = prog.n;
   out->num_gprs = info.num_gprs; out->nbuf = info.nbuf; out->tgmem_bytes = info.tgmem_bytes;
   for (unsigned i = 0; i < 3; i++) out->local_size[i] = s->info.workgroup_size[i]; out->frame_words = info.frame_words; out->uses_barrier = info.uses_barrier;
   out->tex_pairs = info.cs_pairs; out->load_sampler = info.load_smp; out->ustage_end = info.ustage_end;
   if (info.cs_arr_slot && out->nbindings < AGX3C_MAX_CS_BINDINGS) {   /* section 15: the array clamp words (binding class 7, value AGX3_CS_ARR_QWORD; the slot already counts the descriptor pairs) */
      struct agx3c_cs_binding *e = &out->binding[out->nbindings++];
      e->cls = 7; e->space = 0; e->reg = 0; e->slot = info.cs_arr_slot - 1;
   } else if (info.cs_arr_slot)
      FAIL("too many bindings for the array clamp words");
   for (unsigned j = 0; info.cs_img_slot && j < (info.cs_img_nwords + 1) / 2; j++) {   /* UAVATOM1 (AGX3C_GG_CSIMGATOM): the handle words of the RW textures of the image atomics (binding class 10: reg = the pair of words, slot = its pointer-table slot, counts the descriptor pairs) */
      if (out->nbindings >= AGX3C_MAX_CS_BINDINGS) FAIL("too many bindings for the image atomic handle words");
      struct agx3c_cs_binding *e = &out->binding[out->nbindings++];
      e->cls = 10; e->space = 0; e->reg = j; e->slot = info.cs_img_slot - 1 + j;
   }
   {  /* E1: buffer slots follow the descriptor pairs (agx3_binding.h AGX3_CS_PAIR_*); texture / image / sampler entries keep their element index */
      unsigned np = (info.cs_pairs & 1) + (info.cs_pairs >> 1 & 1) + (info.cs_pairs >> 2 & 1);
      for (unsigned b = 0; b < out->nbindings; b++)
         if (out->binding[b].cls <= 2 || out->binding[b].cls == 6 || out->binding[b].cls == 9) out->binding[b].slot += np;
   }
   if (key->want_listing || getenv("AGX3C_DEBUG")) out->listing = agx3c_prog_listing(&prog);
done:
   agx3c_bytes_free(&body);
   agx3c_prog_free(&prog);
   if (s) ralloc_free(s);
   return rc;
}

/* ---- GG6SPEC 7.2 (AGX3C_GG_SO): the vertex shader as a compute kernel (AGX3C_STAGE_VS_CS) and the passthrough vertex program ---- */
struct vscs_ctx { const struct agx3c_key *key; nir_def *vid, *inst, *rec, *t, *i; unsigned nvb, vbslot[16], so_base, cb_base; char *err; size_t errsz; bool bad; };

static nir_def *vscs_param(nir_builder *b, unsigned w)
{
   return nir_load_ssbo(b, 1, 32, nir_imm_int(b, 0), nir_imm_int(b, 4 * w), .align_mul = 4);
}

/* GG6S: the kernel slot layout of a VS_CS key (agx3c.h vscs_so comment): used vertex buffer slots (ascending), then the SO buffers, then b0.. */
static void vscs_slots(const struct agx3c_key *key, struct vscs_ctx *v)
{
   unsigned used = 0;
   for (unsigned a = 0; a < key->vs_nattr; a++) used |= 1u << (key->vs_attr[a].slot & 15);
   v->nvb = 0;
   for (unsigned s = 0; s < 16; s++)
      if (used & (1u << s)) { v->vbslot[s] = v->nvb ? 2 + v->nvb : 1; v->nvb++; }
   v->so_base = 3 + (v->nvb > 1 ? v->nvb - 1 : 0);
   v->cb_base = v->so_base + key->vscs_so_nbuf;
}

/* a small float (half 1-5-10, or 0-5-6 / 0-5-5 of R11G11B10) in the low bits of x -> f32 bits: exponent and mantissa moved under the f32 ones, times 2^112 (normal and denormal values), all-ones exponent -> inf / NaN */
static nir_def *vscs_smallfloat(nir_builder *b, nir_def *x, unsigned mbits, bool sign)
{
   const unsigned em_mask = (1u << (5 + mbits)) - 1, inf = 0x1fu << mbits;
   nir_def *em = nir_iand_imm(b, x, em_mask);
   nir_def *sh = nir_ishl_imm(b, em, 23 - mbits);
   nir_def *f = nir_fmul_imm(b, sh, 0x1p112);
   nir_def *r = nir_bcsel(b, nir_uge_imm(b, em, inf), nir_ior_imm(b, sh, 0x7f800000), f);
   if (sign) r = nir_ior(b, r, nir_ishl_imm(b, nir_iand_imm(b, x, 1u << (5 + mbits)), 31 - (5 + mbits)));
   return r;
}

/* component comp of an attribute (format f) whose element starts at bit `sh` of word w0 (w1 = the next word, 8-byte forms): the 32-bit value the shader sees */
static nir_def *vscs_convert(nir_builder *b, unsigned f, unsigned comp, nir_def *w0, nir_def *w1, unsigned sh)
{
   unsigned bits = 0, q = comp;
   nir_def *w = w0;
   bool sgn = false, intg = false;
   switch (f) {
   case AGX3C_VF_UNORM8X4: case AGX3C_VF_UNORM8X2: case AGX3C_VF_UNORM8X1: bits = 8; break;
   case AGX3C_VF_UNORM8X4_BGRA: bits = 8; q = comp == 0 ? 2 : comp == 2 ? 0 : comp; break;
   case AGX3C_VF_SNORM8X4: case AGX3C_VF_SNORM8X2: case AGX3C_VF_SNORM8X1: bits = 8; sgn = true; break;
   case AGX3C_VF_UINT8X4: case AGX3C_VF_UINT8X2: case AGX3C_VF_UINT8X1: bits = 8; intg = true; break;
   case AGX3C_VF_SINT8X4: case AGX3C_VF_SINT8X2: case AGX3C_VF_SINT8X1: bits = 8; intg = sgn = true; break;
   case AGX3C_VF_UNORM16X2: case AGX3C_VF_UNORM16X4: case AGX3C_VF_UNORM16X1: bits = 16; break;
   case AGX3C_VF_SNORM16X2: case AGX3C_VF_SNORM16X4: case AGX3C_VF_SNORM16X1: bits = 16; sgn = true; break;
   case AGX3C_VF_UINT16X2: case AGX3C_VF_UINT16X4: case AGX3C_VF_UINT16X1: bits = 16; intg = true; break;
   case AGX3C_VF_SINT16X2: case AGX3C_VF_SINT16X4: case AGX3C_VF_SINT16X1: bits = 16; intg = sgn = true; break;
   case AGX3C_VF_HALF1: case AGX3C_VF_HALF2: case AGX3C_VF_HALF4:
      if (q >= 2) { w = w1; q -= 2; }
      return vscs_smallfloat(b, nir_ushr_imm(b, w, sh + 16 * q), 10, true);
   case AGX3C_VF_UNORM10_10_10_2: case AGX3C_VF_UINT10_10_10_2: {
      const unsigned fb = comp < 3 ? 10 : 2;
      nir_def *x = nir_iand_imm(b, nir_ushr_imm(b, w0, 10 * comp), (1u << fb) - 1);
      return f == AGX3C_VF_UINT10_10_10_2 ? x : nir_fmul_imm(b, nir_u2f32(b, x), 1.0 / ((1u << fb) - 1));
   }
   case AGX3C_VF_RG11B10F:
      return vscs_smallfloat(b, nir_ushr_imm(b, w0, 11 * comp), comp < 2 ? 6 : 5, false);
   default: return NULL;
   }
   if (bits * (q + 1) + sh > 32) { w = w1; q -= 32 / bits; }
   const unsigned at = sh + bits * q;
   nir_def *x = sgn ? nir_ishr_imm(b, nir_ishl_imm(b, w, 32 - bits - at), 32 - bits) : nir_iand_imm(b, nir_ushr_imm(b, w, at), (1u << bits) - 1);
   if (intg) return x;
   const unsigned mx = (1u << (sgn ? bits - 1 : bits)) - 1;
   nir_def *fl = nir_fmul_imm(b, sgn ? nir_i2f32(b, x) : nir_u2f32(b, x), 1.0 / mx);
   return sgn ? nir_fmax(b, fl, nir_imm_float(b, -1.0f)) : fl;
}

/* CBIDX (SUBD11): the constant buffer index of a load_ubo as a constant.  dxilconv's cbuffer handle reaches the pass as mov(vec2(1, 0).x), which nir_src_is_const does not see (the kernels run this pass
 * before any folding); with the bit the scalar is resolved through movs / vecs.  Bit clear = nir_src_is_const alone (the old refusal). */
static bool cb_index_const(nir_src s, uint64_t gg_mask, uint32_t *out)
{
   if (nir_src_is_const(s)) { *out = nir_src_as_uint(s); return true; }
   if (!(gg_mask & AGX3C_GG_CBIDX)) return false;
   nir_scalar sc = nir_scalar_resolved(s.ssa, 0);
   if (!nir_scalar_is_const(sc)) return false;
   *out = (uint32_t)nir_scalar_as_uint(sc);
   return true;
}

static unsigned rec_clip_cell(unsigned loc, unsigned nout, unsigned nclip, unsigned ncull);
static bool vscs_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct vscs_ctx *v = data;
   const struct agx3c_key *key = v->key;
   b->cursor = nir_before_instr(&in->instr);
   switch (in->intrinsic) {
   case nir_intrinsic_load_vertex_id:
   case nir_intrinsic_load_vertex_id_zero_base:
      nir_def_replace(&in->def, in->intrinsic == nir_intrinsic_load_vertex_id ? v->vid : nir_isub(b, v->vid, vscs_param(b, AGX3C_VSCS_P_BASEVTX)));
      return true;
   case nir_intrinsic_load_first_vertex:
   case nir_intrinsic_load_base_vertex:
      nir_def_replace(&in->def, vscs_param(b, AGX3C_VSCS_P_BASEVTX));
      return true;
   case nir_intrinsic_load_instance_id:
      nir_def_replace(&in->def, v->inst);
      return true;
   case nir_intrinsic_load_base_instance:
      nir_def_replace(&in->def, vscs_param(b, AGX3C_VSCS_P_FIRSTINST));
      return true;
   case nir_intrinsic_load_ubo:                       /* b<n> -> slot cb_base + n */
      uint32_t cbi;
      if (!cb_index_const(in->src[0], key->gg_mask, &cbi)) { snprintf(v->err, v->errsz, "vs_cs: indirect constant buffer index"); v->bad = true; return false; }
      nir_src_rewrite(&in->src[0], nir_imm_int(b, v->cb_base + cbi));
      return true;
   case nir_intrinsic_load_input: {
      unsigned loc = nir_intrinsic_io_semantics(in).location - VERT_ATTRIB_GENERIC0, comp = nir_intrinsic_component(in);
      int a = -1;
      for (unsigned k = 0; k < key->vs_nattr; k++)
         if (key->vs_attr[k].nir_loc == loc) a = (int)k;
      if (in->def.bit_size != 32 || in->def.num_components != 1 || !nir_src_is_const(in->src[0]) || nir_src_as_uint(in->src[0])) {
         snprintf(v->err, v->errsz, "vs_cs: attribute load of %u x %u bits", in->def.num_components, in->def.bit_size); v->bad = true; return false;
      }
      const unsigned fm = a < 0 ? 0 : key->vs_attr[a].fmt, nc = a < 0 ? 0 : fm == AGX3C_VF_F32 ? key->vs_attr[a].ncomp : vfmt_ncomp[fm];
      if (a < 0 || comp >= nc) {         /* no element / a component the format lacks: the D3D default (0, 0, 0, 1) */
         nir_def_replace(&in->def, nir_imm_int(b, comp == 3 ? (nir_alu_type_get_base_type(nir_intrinsic_dest_type(in)) == nir_type_float ? 0x3f800000 : 1) : 0));
         return true;
      }
      const unsigned sl = key->vs_attr[a].slot & 15, stride = key->vs_nslot ? key->vs_slot[sl].stride : key->vs_stride, step = key->vs_nslot ? key->vs_slot[sl].step : 0;
      const unsigned off = key->vs_attr[a].offset, by = fm == AGX3C_VF_F32 ? 4 * nc : vfmt_bytes[fm];
      if (fm >= AGX3C_VF_COUNT || (fm != AGX3C_VF_F32 && fm > AGX3C_VF_UINT10_10_10_2)) { snprintf(v->err, v->errsz, "vs_cs: attribute %u fetch format %u", loc, fm); v->bad = true; return false; }
      if (step > 4097 || (stride & 3) || (by >= 4 ? (off & 3) : (off & 3) + by > 4)) {
         snprintf(v->err, v->errsz, "vs_cs: attribute %u (format %u) at offset %u, stride %u, step %u is not word aligned", loc, fm, off, stride, step); v->bad = true; return false;
      }
      nir_def *ix = step == 0 ? v->vid : step == 1 ? vscs_param(b, AGX3C_VSCS_P_FIRSTINST)
                  : nir_iadd(b, vscs_param(b, AGX3C_VSCS_P_FIRSTINST), step == 2 ? v->inst : nir_udiv_imm(b, v->inst, step - 1));
      nir_def *base = nir_imul_imm(b, ix, stride), *slot = nir_imm_int(b, (int)v->vbslot[sl]), *val;
      if (fm == AGX3C_VF_F32)
         val = nir_load_ssbo(b, 1, 32, slot, nir_iadd_imm(b, base, off + 4 * comp), .align_mul = 4);
      else {
         nir_def *w0 = nir_load_ssbo(b, 1, 32, slot, nir_iadd_imm(b, base, off & ~3u), .align_mul = 4);
         nir_def *w1 = by == 8 && (comp >= (fm == AGX3C_VF_UNORM16X4 || fm == AGX3C_VF_SNORM16X4 || fm == AGX3C_VF_HALF4 || fm == AGX3C_VF_SINT16X4 || fm == AGX3C_VF_UINT16X4 ? 2u : 4u))
                       ? nir_load_ssbo(b, 1, 32, slot, nir_iadd_imm(b, base, off + 4), .align_mul = 4) : w0;
         val = vscs_convert(b, fm, comp, w0, w1, 8 * (off & 3));
      }
      nir_def_replace(&in->def, val);
      return true;
   }
   case nir_intrinsic_store_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(in);
      unsigned cell = sem.location == VARYING_SLOT_POS ? 0 : sem.location >= VARYING_SLOT_VAR0 ? 1 + sem.location - VARYING_SLOT_VAR0 : ~0u;
      nir_def *val = in->src[0].ssa;
      if (cell == ~0u && (key->rec_nclip || key->rec_ncull) && nir_src_is_const(in->src[1]) && !nir_src_as_uint(in->src[1]))
         cell = rec_clip_cell(sem.location, key->vscs_nout, key->rec_nclip, key->rec_ncull);      /* CLIPGS: the raw clip / cull values are record cells after the register cells */
      if (cell == ~0u) {      /* point size, clip / cull arrays: not record cells (the general vertex mode exports position + varyings only; clip / cull in records is GG6S) */
         nir_instr_remove(&in->instr);
         return true;
      }
      if (key->vscs_drop && cell != ~0u && cell >= key->vscs_nout && key->vscs_nout && val->bit_size == 32 && nir_src_is_const(in->src[1]) && !nir_src_as_uint(in->src[1])) {
         /* GSPOINT: a register above the consumer's inputs (the GS / SO declares fewer input registers than the VS writes: vkd3d geometry.shader_test, GS reads SV_Position only) is not a record cell: nothing reads it, drop the store (GG6G open 3) */
         nir_instr_remove(&in->instr);
         return true;
      }
      if (cell == ~0u || cell >= key->vscs_nout || val->bit_size != 32 || !nir_src_is_const(in->src[1]) || nir_src_as_uint(in->src[1])) {
         snprintf(v->err, v->errsz, "vs_cs: output slot %u is not a record cell (%u cells)", sem.location, key->vscs_nout); v->bad = true; return false;
      }
      nir_def *off = nir_iadd_imm(b, v->rec, 16 * cell + 4 * nir_intrinsic_component(in));
      nir_store_ssbo(b, val, nir_imm_int(b, 0), off, .write_mask = nir_component_mask(val->num_components), .align_mul = 4);
      nir_instr_remove(&in->instr);
      return true;
   }
   default:
      return false;
   }
}

/* GG6S: vertex i of the thread's instance into primitive k at position pos (static count, GG6SPEC 4.1): every entry's components, read back from the thread's record */
static void vscs_so_write(nir_builder *b, struct vscs_ctx *v, nir_def *k, unsigned pos, nir_def *posdyn)
{
   const struct agx3c_key *key = v->key;
   nir_def *prim = nir_iadd(b, nir_imul(b, v->inst, vscs_param(b, AGX3C_VSCS_P_SO_PPI)), k);
   nir_push_if(b, nir_iand(b, nir_ult(b, k, vscs_param(b, AGX3C_VSCS_P_SO_PPI)), nir_ult(b, prim, vscs_param(b, AGX3C_VSCS_P_SO_NPRIM))));
   nir_def *vtx = nir_iadd(b, nir_imul_imm(b, prim, key->vscs_so_prim), posdyn ? posdyn : nir_imm_int(b, (int)pos));
   for (unsigned e = 0; e < key->vscs_nso; e++) {
      const unsigned bf = key->vscs_so[e].buf;
      nir_def *at = nir_iadd(b, vscs_param(b, AGX3C_VSCS_P_SO_OFF0 + bf), nir_iadd_imm(b, nir_imul_imm(b, vtx, key->vscs_so_stride[bf]), key->vscs_so[e].off));
      for (unsigned c = 0; c < key->vscs_so[e].ncomp; c++) {
         nir_def *x = nir_load_ssbo(b, 1, 32, nir_imm_int(b, 0), nir_iadd_imm(b, v->rec, 16 * key->vscs_so[e].cell + 4 * (key->vscs_so[e].comp0 + c)), .align_mul = 4);
         nir_store_ssbo(b, x, nir_imm_int(b, (int)(v->so_base + bf)), nir_iadd_imm(b, at, 4 * c), .write_mask = 1, .align_mul = 4);
      }
   }
   nir_pop_if(b, NULL);
}

static void vscs_so(nir_builder *b, struct vscs_ctx *v)
{
   const struct agx3c_key *key = v->key;
   const unsigned n = key->vscs_so_prim;
   if (!key->vscs_so_strip) {                      /* lists: primitive i / n, position i % n */
      nir_def *k = n == 1 ? v->i : nir_udiv_imm(b, v->i, n);
      vscs_so_write(b, v, k, 0, n == 1 ? NULL : nir_umod_imm(b, v->i, n));
      return;
   }
   for (unsigned d = 0; d < n; d++) {             /* strips: vertex i is position d of primitive i - d (when i >= d); odd triangles swap positions 0 and 1 */
      nir_push_if(b, nir_uge_imm(b, v->i, d));
      nir_def *k = nir_iadd_imm(b, v->i, -(int)d), *pd = NULL;
      if (n == 3 && d < 2) pd = nir_bcsel(b, nir_ieq_imm(b, nir_iand_imm(b, k, 1), 1), nir_imm_int(b, 1 - (int)d), nir_imm_int(b, (int)d));
      vscs_so_write(b, v, k, d, pd);
      nir_pop_if(b, NULL);
   }
}

static bool lower_vs_to_cs(nir_shader *s, const struct agx3c_key *key, char *err, size_t errsz)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   struct vscs_ctx v = {.key = key, .err = err, .errsz = errsz};
   if (!key->vscs_nout || key->vscs_nout > 32) { snprintf(err, errsz, "vs_cs: %u record cells", key->vscs_nout); return false; }
   if (key->vscs_so_prim > 3 || key->vscs_nso > 64 || key->vscs_so_nbuf > 4 || (key->vscs_nso && !key->vscs_so_prim)) { snprintf(err, errsz, "vs_cs: stream output of %u entries, %u vertices per primitive", key->vscs_nso, key->vscs_so_prim); return false; }
   vscs_slots(key, &v);
   if (v.cb_base > 8) { snprintf(err, errsz, "vs_cs: %u vertex buffer slots and %u stream-output buffers exceed the 8 kernel buffer slots", v.nvb, key->vscs_so_nbuf); return false; }
   s->info.stage = MESA_SHADER_COMPUTE;
   s->info.workgroup_size[0] = 64; s->info.workgroup_size[1] = 1; s->info.workgroup_size[2] = 1;
   s->info.workgroup_size_variable = false;
   nir_def *t = nir_iadd(&b, nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0), vscs_param(&b, AGX3C_VSCS_P_BASE));
   nir_def *nvert = vscs_param(&b, AGX3C_VSCS_P_NVERT);
   nir_push_if(&b, nir_uge(&b, t, vscs_param(&b, AGX3C_VSCS_P_COUNT)));
   nir_jump(&b, nir_jump_return);
   nir_pop_if(&b, NULL);
   nir_def *i = nir_umod(&b, t, nvert);
   v.inst = nir_udiv(&b, t, nvert);
   v.t = t; v.i = i;
   nir_def *first = vscs_param(&b, AGX3C_VSCS_P_FIRST);
   if (key->vscs_indexed) {
      nir_def *ix = nir_iadd(&b, first, i);
      nir_def *idx = key->vscs_index16 ? nir_u2u32(&b, nir_load_ssbo(&b, 1, 16, nir_imm_int(&b, 2), nir_ishl_imm(&b, ix, 1), .align_mul = 2))
                                        : nir_load_ssbo(&b, 1, 32, nir_imm_int(&b, 2), nir_ishl_imm(&b, ix, 2), .align_mul = 4);
      v.vid = nir_iadd(&b, idx, vscs_param(&b, AGX3C_VSCS_P_BASEVTX));
   } else
      v.vid = nir_iadd(&b, first, i);
   v.rec = nir_iadd(&b, vscs_param(&b, AGX3C_VSCS_P_OUT), nir_imul_imm(&b, t, 16 * key->vscs_nout));
   nir_shader_intrinsics_pass(s, vscs_instr, nir_metadata_none, &v);
   if (v.bad) return false;
   if (key->vscs_nso) {                           /* after the body: the record holds the outputs */
      b.cursor = nir_after_impl(impl);
      vscs_so(&b, &v);
   }
   nir_lower_returns(s);
   agx3c_lower_idiv(s);
   nir_validate_shader(s, "vs_cs");
   return true;
}

static int compile_vscs(const uint32_t *words, size_t nw, const struct agx3c_key *key, struct agx3c_result *out)
{
   int rc = 0;
   char err[512];
   struct vscs_ctx v = {.key = key};
   reset_opts(); agx3_opts.gg_mask = key->gg_mask; memcpy(agx3_opts.typed_fmt, key->typed_fmt, sizeof agx3_opts.typed_fmt);
   nir_shader *s = agx3c_vert_spirv_to_nir_mem(words, nw, err, sizeof err);
   if (!s) FAIL("%s", err);
   if (!lower_vs_to_cs(s, key, err, sizeof err)) { ralloc_free(s); FAIL("%s", err); }
   vscs_slots(key, &v);
   /* the kernel slot table: u0 heap, t1 the first used vertex buffer slot, t2 the index buffer, t<2 + k> the further used slots, u<1 + b> SO buffer b, b<n> */
   out->nbindings = 0;
   static const unsigned cls[3] = {1, 0, 0};
   for (unsigned k = 0; k < 3; k++) out->binding[out->nbindings++] = (struct agx3c_cs_binding){cls[k], 0, k, k};
   for (unsigned k = 1; k < v.nvb; k++) out->binding[out->nbindings++] = (struct agx3c_cs_binding){0, 0, 2 + k, 2 + k};
   for (unsigned bf = 0; bf < key->vscs_so_nbuf; bf++) out->binding[out->nbindings++] = (struct agx3c_cs_binding){1, 0, 1 + bf, v.so_base + bf};
   for (unsigned n = 0; v.cb_base + n < 8 && out->nbindings < AGX3C_MAX_CS_BINDINGS; n++) out->binding[out->nbindings++] = (struct agx3c_cs_binding){2, 0, n, v.cb_base + n};   /* 8 pointer-table slots */
   rc = compile_cs_nir(s, key, out);
done:
   return rc;
}

int agx3c_compile_passthrough_vs(unsigned nout, const uint8_t *cell_type, const struct agx3c_key *key, struct agx3c_result *out)
{
   int rc = 0;
   struct agx3c_key k = {0};
   memset(out, 0, sizeof *out);
   agx3c_native_init();
   (void)cell_type;
   if (!key) FAIL("the passthrough vertex program needs a key (GG6F)");
   if (nout < 1 || nout > 8) FAIL("passthrough vertex program of %u cells (1..8: the general vertex mode limit)", nout);
   k.stage = AGX3C_STAGE_VS;
   k.gg_mask = key->gg_mask;
   k.want_listing = key->want_listing;
   k.vs_generic = 1;
   k.vs_fetch = 1;
   k.vs_hwlayer = key->vs_hwlayer; k.vs_layer_n = key->vs_layer_n;   /* LAYERED4 GSLAYERHW */
   k.vs_stride = 16 * nout;
   k.vs_nattr = nout;
   for (unsigned i = 0; i < nout; i++) {
      k.vs_attr[i].nir_loc = i; k.vs_attr[i].offset = 16 * i; k.vs_attr[i].ncomp = 4; k.vs_attr[i].fmt = AGX3C_VF_F32;
   }
   /* the exported varyings: every component of cells 1..nout-1 (location i - 1), or (GG6G2, the final draw of a real process) the pixel program's interpolation slots in key->vs_vary;
    * a component the producing stage does not write (location >= nout - 1) reads 0 (D3D11) */
   if (key->vs_nvary || key->vs_ptvs_exact) {
      if (key->vs_nvary > 32) FAIL("passthrough vertex program: %u varying components (32)", key->vs_nvary);
      k.vs_nvary = key->vs_nvary;
      memcpy(k.vs_vary, key->vs_vary, sizeof k.vs_vary);
   } else
      for (unsigned i = 1; i < nout; i++)
         for (unsigned c = 0; c < 4; c++) { k.vs_vary[k.vs_nvary].location = i - 1; k.vs_vary[k.vs_nvary++].component = c; }
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &agx3c_nir_options, "agx_passthrough_vs");
   /* GEO3 (PTVS0): the last ceil4(nclip) + ceil4(ncull) cells of the record are SV_ClipDistance / SV_CullDistance (rec_clip_cell), not registers */
   const unsigned cl4 = key->vs_ptvs_exact ? (key->vs_nclip + 3) / 4 : 0, cu4 = key->vs_ptvs_exact ? (key->vs_ncull + 3) / 4 : 0;
   /* GEO4 (VPARRAY): the record's LAST cell is the viewport index (after the clip / cull cells) */
   const unsigned vp = key->vs_ptvs_exact && key->vs_vpidx ? 1 : 0;
   if (cl4 + cu4 + vp >= nout) FAIL("passthrough vertex program: %u clip / cull / viewport cells in a record of %u", cl4 + cu4 + vp, nout);
   const unsigned nreg = nout - cl4 - cu4 - vp;
   k.vs_vpidx = vp;
   for (unsigned i = 0; i < nreg; i++)
      for (unsigned c = 0; c < 4; c++) {
         nir_def *x = nir_load_input(&b, 1, 32, nir_imm_int(&b, 0), .base = i, .component = c, .dest_type = nir_type_uint32,
                                     .io_semantics = (nir_io_semantics){.location = VERT_ATTRIB_GENERIC0 + i, .num_slots = 1});
         nir_store_output(&b, x, nir_imm_int(&b, 0), .base = i, .component = c, .src_type = nir_type_uint32, .write_mask = 1,
                          .io_semantics = (nir_io_semantics){.location = i ? VARYING_SLOT_VAR0 + i - 1 : VARYING_SLOT_POS, .num_slots = 1});
      }
   for (unsigned v = 0; v < k.vs_nvary; v++) {
      const unsigned loc = k.vs_vary[v].location, comp = k.vs_vary[v].component;
      const bool isclip = cl4 && loc >= key->vs_clip_loc && loc < key->vs_clip_loc + cl4 && (loc - key->vs_clip_loc) * 4 + comp < key->vs_nclip;
      const bool iscull = cu4 && loc >= key->vs_cull_loc && loc < key->vs_cull_loc + cu4 && (loc - key->vs_cull_loc) * 4 + comp < key->vs_ncull;
      if (isclip || iscull) {      /* the PS slot of a clip / cull component: the record cell's value (cull: the indicator (c < 0) ? 1.0 : 0.0, as agx3_isel store_output) */
         unsigned cell = isclip ? nreg + loc - key->vs_clip_loc : nreg + cl4 + loc - key->vs_cull_loc;
         nir_def *x = nir_load_input(&b, 1, 32, nir_imm_int(&b, 0), .base = cell, .component = comp, .dest_type = nir_type_uint32,
                                     .io_semantics = (nir_io_semantics){.location = VERT_ATTRIB_GENERIC0 + cell, .num_slots = 1});
         if (iscull) x = nir_bcsel(&b, nir_flt(&b, x, nir_imm_float(&b, 0.0f)), nir_imm_float(&b, 1.0f), nir_imm_float(&b, 0.0f));
         nir_store_output(&b, x, nir_imm_int(&b, 0), .base = loc + 1, .component = comp, .src_type = nir_type_uint32, .write_mask = 1,
                          .io_semantics = (nir_io_semantics){.location = VARYING_SLOT_VAR0 + loc, .num_slots = 1});
      } else if (vp && loc == AGX3C_VPIDX_LOC && comp == 0) {     /* GEO4: the pixel program's flat read of the viewport index: the raw cell (the clamped value is the last export, below) */
         nir_def *x = nir_load_input(&b, 1, 32, nir_imm_int(&b, 0), .base = nout - 1, .component = 0, .dest_type = nir_type_uint32,
                                     .io_semantics = (nir_io_semantics){.location = VERT_ATTRIB_GENERIC0 + nout - 1, .num_slots = 1});
         nir_store_output(&b, x, nir_imm_int(&b, 0), .base = loc + 1, .component = comp, .src_type = nir_type_uint32, .write_mask = 1,
                          .io_semantics = (nir_io_semantics){.location = VARYING_SLOT_VAR0 + loc, .num_slots = 1});
      } else if (loc + 1 >= nreg)
         nir_store_output(&b, nir_imm_int(&b, 0), nir_imm_int(&b, 0), .base = k.vs_vary[v].location + 1, .component = k.vs_vary[v].component, .src_type = nir_type_uint32, .write_mask = 1,
                          .io_semantics = (nir_io_semantics){.location = VARYING_SLOT_VAR0 + k.vs_vary[v].location, .num_slots = 1});
   }
   if (key->vs_hwlayer) {      /* LAYERED4 GSLAYERHW: the record cell's raw word (a uint) is the hardware layer; the back end clamps it (min with vs_layer_max) and exports it as the last output */
      const unsigned cell = key->vs_hwlayer - 1;
      if (cell < 1 || cell >= nreg) FAIL("passthrough vertex program: hardware layer cell %u of %u register cells", cell, nreg);
      nir_def *x = nir_load_input(&b, 1, 32, nir_imm_int(&b, 0), .base = cell, .component = 0, .dest_type = nir_type_uint32,
                                  .io_semantics = (nir_io_semantics){.location = VERT_ATTRIB_GENERIC0 + cell, .num_slots = 1});
      nir_store_output(&b, x, nir_imm_int(&b, 0), .base = 0, .component = 0, .src_type = nir_type_uint32, .write_mask = 1,
                       .io_semantics = (nir_io_semantics){.location = VARYING_SLOT_LAYER, .num_slots = 1});
   }
   if (vp) {      /* GEO4: the hardware's viewport select = the LAST output (Apple g10_vp_psread: slot 5 of 6).  HARDWARE (M5, hwtry ht1129T150129 vs the unshifted control ht1129T150523): the viewport index is the HIGH half of the select word: umin(index, 0xffff) << 16 (the unshifted word selected viewport 0 for every primitive) */
      nir_def *x = nir_load_input(&b, 1, 32, nir_imm_int(&b, 0), .base = nout - 1, .component = 0, .dest_type = nir_type_uint32,
                                  .io_semantics = (nir_io_semantics){.location = VERT_ATTRIB_GENERIC0 + nout - 1, .num_slots = 1});
      nir_store_output(&b, nir_ishl_imm(&b, nir_umin(&b, x, nir_imm_int(&b, 0xffff)), 16), nir_imm_int(&b, 0), .base = 0, .component = 0, .src_type = nir_type_uint32, .write_mask = 1,
                       .io_semantics = (nir_io_semantics){.location = VARYING_SLOT_VIEWPORT, .num_slots = 1});
   }
   b.shader->info.inputs_read = BITFIELD64_MASK(nout) << VERT_ATTRIB_GENERIC0;
   rc = compile_vs_nir(b.shader, NULL, 0, &k, out);
   out->stage = AGX3C_STAGE_VS;
done:
   return rc;
}

/* ---- GG6G (AGX3C_GG_GS): the geometry shader as a compute kernel (AGX3C_STAGE_GS_CS: main + count), prefix_sum and pre_gs ----
 * Adapted from Mesa src/poly/nir/poly_nir_lower_gs.c (lower_gs_intrinsics, emit_primitive, lower_gs_instancing, calculate_max_indices, create_geometry_count_shader, create_pre_gs),
 * src/poly/prim.h (poly_vertex_id_for_tri_strip_adj, poly_map_vertex_in_tri_strip), src/poly/cl/geometry.cl (poly_vertex_id_for_*_class, poly_pre_gs, poly_pad_index_gs, _poly_write_strip) and
 * src/asahi/libagx (libagx_prefix_sum_geom), Mesa 4b2e064a:
 *    Copyright 2023 Alyssa Rosenzweig, Copyright 2023 Valve Corporation, Copyright 2015 Intel Corporation, Copyright 2025 Collabora Ltd.  SPDX-License-Identifier: MIT
 *    (Permission is hereby granted, free of charge, to any person obtaining a copy of this software ... THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND; the full MIT text is in
 *    tools/agx3c/native/NOTICE.)
 * Our changes (GG6SPEC 7.2): SSBO slot + offset addressing into the prerast heap instead of 64-bit pointers; no rasterisation-shader split ("gs_copy"): EmitVertex stores the vertex as a record
 * and the final draw fetches it with the passthrough vertex program; strips and SO are written when a strip ends (CutStream / the end of the thread), when its length is known; the
 * prefix sum is a shared-memory scan (no subgroup operations in our isel); D3D11 topology numbers and the D3D11 SO overflow rule. */
struct gscs_ctx {
   const struct agx3c_key *key;
   nir_def *t, *prim, *inst, *invoc;
   nir_variable *val[32][4];                       /* the current output values (EmitVertex copies them into the record) */
   nir_variable *vtx[4], *first[4], *xfb[4], *nidx;
   unsigned npv, maxv, win, nrs, rs_of[4], so_base, cb_base;
   int stat[4];
   bool count, probe, bad;                         /* probe: the static-count clone (count words stored once, at the end) */
   char *err; size_t errsz;
};

/* the thread's GS state (vertex counts, strip starts, SO primitives per stream, index position, the current output values) in local variables, as Mesa keeps them.  GG6G2: GG6G kept them in
 * heap words because the interpreter's old stack model of the execution mask took the op595 else of our (hardware-proven, AGX3C_NEST_APPLE) nest amounts for a lane discard; the counter
 * model is now the interpreter's default and the code with locals is correct on it */
enum { GS_ST_VTX = 0, GS_ST_FIRST = 4, GS_ST_XFB = 8, GS_ST_NIDX = 12, GS_ST_VAL = 13 };
static nir_def *gs_param(nir_builder *b, unsigned w);
static nir_variable *gs_st_var(struct gscs_ctx *g, unsigned w)
{
   return w < GS_ST_FIRST ? g->vtx[w] : w < GS_ST_XFB ? g->first[w - GS_ST_FIRST] : w < GS_ST_NIDX ? g->xfb[w - GS_ST_XFB] : w == GS_ST_NIDX ? g->nidx : g->val[(w - GS_ST_VAL) / 4][(w - GS_ST_VAL) % 4];
}
static nir_def *gs_get(nir_builder *b, struct gscs_ctx *g, unsigned w)
{
   return nir_load_var(b, gs_st_var(g, w));
}
static void gs_set(nir_builder *b, struct gscs_ctx *g, unsigned w, nir_def *v)
{
   nir_store_var(b, gs_st_var(g, w), v, 1);
}

static nir_def *gs_param(nir_builder *b, unsigned w) { return nir_load_ssbo(b, 1, 32, nir_imm_int(b, 0), nir_imm_int(b, 4 * w), .align_mul = 4); }
static nir_def *gs_heap_ld(nir_builder *b, nir_def *off) { return nir_load_ssbo(b, 1, 32, nir_imm_int(b, 0), off, .align_mul = 4); }
static void gs_heap_st(nir_builder *b, nir_def *v, nir_def *off) { nir_store_ssbo(b, v, nir_imm_int(b, 0), off, .write_mask = 1, .align_mul = 4); }

/* D3D11 topology -> (Mesa class, vertices of one input primitive) */
static unsigned gs_in_verts(unsigned topo) { return topo == 1 ? 1 : topo == 2 || topo == 3 ? 2 : topo == 4 || topo == 5 ? 3 : topo == 10 || topo == 11 ? 4 : topo == 12 || topo == 13 ? 6 : 0; }

/* Mesa poly_vertex_id_for_*_class with flatshade_first (D3D11: the first vertex provokes); D3D11 has no fans / loops */
static nir_def *gs_vertex_id(nir_builder *b, unsigned topo, nir_def *prim, nir_def *vert, nir_def *nprim)
{
   switch (topo) {
   case 1: return prim;
   case 2: return nir_iadd(b, nir_imul_imm(b, prim, 2), vert);
   case 3: return nir_iadd(b, prim, vert);
   case 4: return nir_iadd(b, nir_imul_imm(b, prim, 3), vert);
   case 5: {   /* poly_map_vertex_in_tri_strip, pv = 0: odd triangles swap vertices 1 and 2 */
      nir_def *odd = nir_ieq_imm(b, nir_iand_imm(b, prim, 1), 1);
      nir_def *v = nir_bcsel(b, nir_iand(b, odd, nir_ine_imm(b, vert, 0)), nir_isub(b, nir_imm_int(b, 3), vert), vert);
      return nir_iadd(b, prim, v);
   }
   case 10: return nir_iadd(b, nir_imul_imm(b, prim, 4), vert);
   case 11: return nir_iadd(b, prim, vert);
   case 12: return nir_iadd(b, nir_imul_imm(b, prim, 6), vert);
   case 13: {  /* poly_vertex_id_for_tri_strip_adj, provoking first */
      nir_def *last = nir_ieq(b, prim, nir_iadd_imm(b, nprim, -1)), *first = nir_ieq_imm(b, prim, 0);
      nir_def *even = nir_ieq_imm(b, nir_iand_imm(b, prim, 1), 0), *eof = nir_ior(b, even, first);
      nir_def *off[6] = {nir_imm_int(b, 0), nir_bcsel(b, first, nir_imm_int(b, 1), nir_bcsel(b, even, nir_imm_int(b, -2), nir_imm_int(b, 3))),
                         nir_bcsel(b, eof, nir_imm_int(b, 2), nir_imm_int(b, 4)), nir_bcsel(b, last, nir_imm_int(b, 5), nir_imm_int(b, 6)),
                         nir_bcsel(b, eof, nir_imm_int(b, 4), nir_imm_int(b, 2)), nir_bcsel(b, eof, nir_imm_int(b, 3), nir_imm_int(b, -2))};
      nir_def *o = off[0];
      for (unsigned i = 1; i < 6; i++) o = nir_bcsel(b, nir_ieq_imm(b, vert, i), off[i], o);
      return nir_iadd(b, nir_imul_imm(b, prim, 2), o);
   }
   default: return prim;
   }
}

static unsigned gs_cell(unsigned loc) { return loc == VARYING_SLOT_POS ? 0 : loc >= VARYING_SLOT_VAR0 && loc < VARYING_SLOT_VAR0 + 31 ? 1 + loc - VARYING_SLOT_VAR0 : ~0u; }

/* GEO3 (PTVS0): record cell of SV_ClipDistance (CLIP_DIST0/1: 4 components per cell) / SV_CullDistance after the register cells of a record of nout cells holding nclip + ncull extra components; ~0u when not one */
static unsigned rec_clip_cell(unsigned loc, unsigned nout, unsigned nclip, unsigned ncull)
{
   unsigned cl4 = (nclip + 3) / 4, cu4 = (ncull + 3) / 4, nreg = nout - cl4 - cu4;
   if (!(cl4 + cu4) || nout <= cl4 + cu4) return ~0u;
   if (loc >= VARYING_SLOT_CLIP_DIST0 && loc < VARYING_SLOT_CLIP_DIST0 + 2 && loc - VARYING_SLOT_CLIP_DIST0 < cl4) return nreg + loc - VARYING_SLOT_CLIP_DIST0;
   if (loc >= VARYING_SLOT_CULL_DIST0 && loc < VARYING_SLOT_CULL_DIST0 + 2 && loc - VARYING_SLOT_CULL_DIST0 < cu4) return nreg + cl4 + loc - VARYING_SLOT_CULL_DIST0;
   return ~0u;
}
/* byte offset of vertex v (a nir value) of record area a of the thread in the GS records */
static nir_def *gs_rec_off(nir_builder *b, struct gscs_ctx *g, unsigned a, nir_def *v)
{
   nir_def *slot = nir_iadd(b, nir_imul_imm(b, nir_iadd_imm(b, nir_imul_imm(b, g->t, g->nrs), a), g->maxv), v);
   return nir_iadd(b, gs_param(b, AGX3C_GSCS_P_GSOUT), nir_imul_imm(b, slot, 16 * g->key->gscs_nout));
}

/* the SO primitive base of the thread in stream s: static count -> t * count; dynamic -> the inclusive prefix sum of thread t - 1 (Mesa poly_previous_xfb_primitives) */
static nir_def *gs_so_base(nir_builder *b, struct gscs_ctx *g, unsigned s)
{
   if (g->stat[s] >= 0) return nir_imul_imm(b, g->t, g->stat[s]);
   nir_def *tm1 = nir_umax(b, nir_iadd_imm(b, g->t, -1), nir_imm_int(b, 0));
   nir_def *c = gs_heap_ld(b, nir_iadd(b, gs_param(b, AGX3C_GSCS_P_COUNTS), nir_iadd_imm(b, nir_imul_imm(b, tm1, 16), 4 * s)));
   return nir_bcsel(b, nir_ieq_imm(b, g->t, 0), nir_imm_int(b, 0), c);
}

/* Mesa rewrite_intrinsics / emit_primitive, written without loops (our isel nests loops only shallowly): EmitVertex stores the vertex's record, its index (the rasterised stream: at the
 * strip's position in the thread's window) and, once the vertex completes a primitive, that primitive's SO (lists, D3D11 order; odd triangles of a strip as (p, p + 2, p + 1), provoking first
 * like the input assembly); CutStream writes the restart after a complete strip (a degenerate strip's indices are overwritten by the next strip or the final padding) */
static void gs_emit(nir_builder *b, struct gscs_ctx *g, unsigned s)
{
   const struct agx3c_key *key = g->key;
   const unsigned n = g->npv;
   nir_def *cnt = gs_get(b, g, GS_ST_VTX + s), *first = gs_get(b, g, GS_ST_FIRST + s), *xfb = gs_get(b, g, GS_ST_XFB + s);
   nir_def *ok = nir_ult_imm(b, cnt, g->maxv), *i = nir_isub(b, cnt, first);
   nir_def *done = nir_iand(b, ok, nir_uge_imm(b, i, n - 1));     /* the vertex completes primitive i - (n - 1) of its strip */
   bool so = false;
   for (unsigned e = 0; e < key->vscs_nso; e++) so |= key->gscs_buf_stream[key->vscs_so[e].buf] == s;
   if (!g->count && (g->rs_of[s] != ~0u || s == key->gscs_rast)) {
      nir_push_if(b, ok);
      if (g->rs_of[s] != ~0u) {
         nir_def *rec = gs_rec_off(b, g, g->rs_of[s], cnt);
         for (unsigned c = 0; c < key->gscs_nout; c++)
            for (unsigned k = 0; k < 4; k++) gs_heap_st(b, gs_get(b, g, GS_ST_VAL + 4 * (c) + (k)), nir_iadd_imm(b, rec, 16 * c + 4 * k));
      }
      if (s == key->gscs_rast) {
         nir_def *pos = nir_iadd(b, nir_imul_imm(b, g->t, g->win), nir_iadd(b, gs_get(b, g, GS_ST_NIDX), n == 1 ? nir_imm_int(b, 0) : i));
         gs_heap_st(b, nir_iadd(b, nir_imul_imm(b, nir_imul_imm(b, g->t, g->nrs), g->maxv), cnt), nir_iadd(b, gs_param(b, AGX3C_GSCS_P_IB), nir_ishl_imm(b, pos, 2)));
      }
      nir_pop_if(b, NULL);
   }
   if (!g->count && so) {
      nir_def *p = nir_iadd_imm(b, i, -(int)(n - 1));
      nir_def *gp = nir_iadd(b, gs_so_base(b, g, s), xfb);
      nir_push_if(b, nir_iand(b, nir_iand(b, done, nir_ult(b, g->t, gs_param(b, AGX3C_GSCS_P_COUNT))), nir_ult(b, gp, gs_param(b, AGX3C_GSCS_P_SO_LIM0 + s))));
      for (unsigned q = 0; q < n; q++) {
         nir_def *vq = nir_imm_int(b, (int)q);
         if (n == 3 && q) vq = nir_bcsel(b, nir_ieq_imm(b, nir_iand_imm(b, p, 1), 1), nir_imm_int(b, 3 - (int)q), vq);
         nir_def *rec = gs_rec_off(b, g, g->rs_of[s], nir_iadd(b, first, nir_iadd(b, p, vq)));
         for (unsigned e = 0; e < key->vscs_nso; e++) {
            const unsigned bf = key->vscs_so[e].buf;
            if (key->gscs_buf_stream[bf] != s) continue;
            nir_def *at = nir_iadd(b, gs_param(b, AGX3C_GSCS_P_SO_OFF0 + bf), nir_iadd_imm(b, nir_imul_imm(b, nir_iadd_imm(b, nir_imul_imm(b, gp, n), q), key->vscs_so_stride[bf]), key->vscs_so[e].off));
            for (unsigned c = 0; c < key->vscs_so[e].ncomp; c++) {
               nir_def *x = gs_heap_ld(b, nir_iadd_imm(b, rec, 16 * key->vscs_so[e].cell + 4 * (key->vscs_so[e].comp0 + c)));
               nir_store_ssbo(b, x, nir_imm_int(b, (int)(g->so_base + bf)), nir_iadd_imm(b, at, 4 * c), .write_mask = 1, .align_mul = 4);
            }
         }
      }
      nir_pop_if(b, NULL);
   }
   gs_set(b, g, GS_ST_XFB + s, nir_iadd(b, xfb, nir_b2i32(b, done)));
   gs_set(b, g, GS_ST_VTX + s, nir_iadd(b, cnt, nir_b2i32(b, ok)));
   if (g->count && !g->probe)                     /* the count word of the stream, rewritten at every Emit (stores at the end of a shader that ends in a loop land in its break arm) */
      gs_heap_st(b, gs_get(b, g, GS_ST_XFB + s), nir_iadd(b, gs_param(b, AGX3C_GSCS_P_COUNTS), nir_iadd_imm(b, nir_imul_imm(b, g->t, 16), 4 * s)));
   if (n == 1) {                                  /* points: every vertex is its own strip */
      if (s == key->gscs_rast) gs_set(b, g, GS_ST_NIDX, nir_iadd(b, gs_get(b, g, GS_ST_NIDX), nir_b2i32(b, ok)));
      gs_set(b, g, GS_ST_FIRST + s, gs_get(b, g, GS_ST_VTX + s));
   }
}

static void gs_cut(nir_builder *b, struct gscs_ctx *g, unsigned s)
{
   if (g->npv == 1) return;
   nir_def *total = gs_get(b, g, GS_ST_VTX + s), *len = nir_isub(b, total, gs_get(b, g, GS_ST_FIRST + s));
   if (!g->count && s == g->key->gscs_rast) {
      nir_def *full = nir_uge_imm(b, len, g->npv), *nidx = gs_get(b, g, GS_ST_NIDX);
      nir_def *pos = nir_iadd(b, nir_imul_imm(b, g->t, g->win), nir_umin(b, nir_iadd(b, nidx, nir_bcsel(b, full, len, nir_imm_int(b, 0))), nir_imm_int(b, (int)g->win - 1)));
      gs_heap_st(b, nir_imm_int(b, -1), nir_iadd(b, gs_param(b, AGX3C_GSCS_P_IB), nir_ishl_imm(b, pos, 2)));
      gs_set(b, g, GS_ST_NIDX, nir_iadd(b, nidx, nir_bcsel(b, full, nir_iadd_imm(b, len, 1), nir_imm_int(b, 0))));
   }
   gs_set(b, g, GS_ST_FIRST + s, total);
}

static bool gs_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct gscs_ctx *g = data;
   const struct agx3c_key *key = g->key;
   b->cursor = nir_before_instr(&in->instr);
   switch (in->intrinsic) {
   case nir_intrinsic_load_per_vertex_input: {    /* the input assembly: record of vertex (instance, vertex id) of the VS_CS records */
      nir_io_semantics sem = nir_intrinsic_io_semantics(in);
      if (!nir_src_is_const(in->src[1]) || in->def.bit_size != 32 || in->def.num_components != 1) { snprintf(g->err, g->errsz, "gs_cs: indirect / non-32-bit input load"); g->bad = true; return false; }
      unsigned cell = gs_cell(sem.location + nir_src_as_uint(in->src[1]));
      if (cell == ~0u && (key->gscs_in_nclip || key->gscs_in_ncull))     /* CLIPGS: SV_ClipDistance / SV_CullDistance of the input record */
         cell = rec_clip_cell(sem.location + nir_src_as_uint(in->src[1]), key->gscs_vs_nout, key->gscs_in_nclip, key->gscs_in_ncull);
      if (cell == ~0u || cell >= key->gscs_vs_nout) { snprintf(g->err, g->errsz, "gs_cs: input slot %u is not a VS record cell (%u cells)", sem.location, key->gscs_vs_nout); g->bad = true; return false; }
      nir_def *vid = gs_vertex_id(b, key->gscs_in_topo, g->prim, in->src[0].ssa, gs_param(b, AGX3C_GSCS_P_NPRIM));
      nir_def *rec = nir_iadd(b, nir_imul(b, g->inst, gs_param(b, AGX3C_GSCS_P_NVERT)), vid);
      nir_def *off = nir_iadd(b, gs_param(b, AGX3C_GSCS_P_VSOUT), nir_iadd_imm(b, nir_imul_imm(b, rec, 16 * key->gscs_vs_nout), 16 * cell + 4 * nir_intrinsic_component(in)));
      nir_def_replace(&in->def, gs_heap_ld(b, off));
      return true;
   }
   case nir_intrinsic_load_primitive_id: nir_def_replace(&in->def, g->prim); return true;
   case nir_intrinsic_load_ubo:
      uint32_t cbi;
      if (!cb_index_const(in->src[0], g->key->gg_mask, &cbi)) { snprintf(g->err, g->errsz, "gs_cs: indirect constant buffer index"); g->bad = true; return false; }
      nir_src_rewrite(&in->src[0], nir_imm_int(b, g->cb_base + cbi));
      return true;
   case nir_intrinsic_store_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(in);
      unsigned cell = gs_cell(sem.location);
      if (cell == ~0u && (key->rec_nclip || key->rec_ncull)) {
         if (!nir_src_is_const(in->src[1]) || nir_src_as_uint(in->src[1])) { snprintf(g->err, g->errsz, "gs_cs: indirect / offset clip distance store"); g->bad = true; return false; }
         cell = rec_clip_cell(sem.location, key->gscs_nout - key->rec_vp, key->rec_nclip, key->rec_ncull);
      }
      if (sem.location == VARYING_SLOT_LAYER && key->gscs_layer && key->gscs_layer - 1 < key->gscs_nout && !g->count) {   /* LAYERED4 (GSLAYER): SV_RenderTargetArrayIndex is one raw uint word of a record cell; the final draw's passthrough VS carries it as a flat varying (GSLAYERPS) and, for a layered target, as the hardware layer (GSLAYERHW) */
         if (!nir_src_is_const(in->src[1]) || nir_src_as_uint(in->src[1]) || in->src[0].ssa->bit_size != 32 || in->src[0].ssa->num_components != 1) { snprintf(g->err, g->errsz, "gs_cs: indirect / non-32-bit SV_RenderTargetArrayIndex store"); g->bad = true; return false; }
         gs_set(b, g, GS_ST_VAL + 4 * (key->gscs_layer - 1) + 0, in->src[0].ssa);
         nir_instr_remove(&in->instr);
         return true;
      }
      if (sem.location == VARYING_SLOT_PRIMITIVE_ID && key->gscs_primid && key->gscs_primid - 1 < key->gscs_nout) {   /* GSPOINT (GSPRIMID): the GS's SV_PrimitiveID is one raw uint word of a record cell, exported by the passthrough VS as a flat varying (the GSLAYER shape) */
         if (g->count) { nir_instr_remove(&in->instr); return true; }
         if (!nir_src_is_const(in->src[1]) || nir_src_as_uint(in->src[1]) || in->src[0].ssa->bit_size != 32 || in->src[0].ssa->num_components != 1) { snprintf(g->err, g->errsz, "gs_cs: indirect / non-32-bit SV_PrimitiveID store"); g->bad = true; return false; }
         gs_set(b, g, GS_ST_VAL + 4 * (key->gscs_primid - 1) + 0, in->src[0].ssa);
         nir_instr_remove(&in->instr);
         return true;
      }
      if (sem.location == VARYING_SLOT_LAYER && key->gscs_layer && g->count) { nir_instr_remove(&in->instr); return true; }   /* the count kernel needs no record */
      if (sem.location == VARYING_SLOT_VIEWPORT && key->rec_vp && key->gscs_nout >= 2) {      /* GEO4 (VPARRAY): SV_ViewportArrayIndex = the record's last cell (a uint, component 0) */
         if (!nir_src_is_const(in->src[1]) || nir_src_as_uint(in->src[1]) || nir_intrinsic_component(in) || in->src[0].ssa->bit_size != 32) {
            snprintf(g->err, g->errsz, "gs_cs: indirect / non-32-bit / offset viewport index store"); g->bad = true; return false;
         }
         cell = key->gscs_nout - 1;
      } else if (sem.location == VARYING_SLOT_LAYER || sem.location == VARYING_SLOT_VIEWPORT || sem.location == VARYING_SLOT_PRIMITIVE_ID) {
         snprintf(g->err, g->errsz, "gs_cs: SV_RenderTargetArrayIndex / SV_ViewportArrayIndex / SV_PrimitiveID outputs are GG6X"); g->bad = true; return false;
      }
      if (cell == ~0u) { nir_instr_remove(&in->instr); return true; }   /* clip / cull distances: not record cells (as VS_CS) */
      if (cell >= key->gscs_nout || !nir_src_is_const(in->src[1]) || nir_src_as_uint(in->src[1]) || in->src[0].ssa->bit_size != 32) {
         snprintf(g->err, g->errsz, "gs_cs: output slot %u is not a record cell (%u cells)", sem.location, key->gscs_nout); g->bad = true; return false;
      }
      nir_def *v = in->src[0].ssa;
      for (unsigned c = 0; c < v->num_components; c++)
         if (nir_intrinsic_write_mask(in) & (1u << c)) gs_set(b, g, GS_ST_VAL + 4 * (cell) + (nir_intrinsic_component(in) + c), nir_channel(b, v, c));
      nir_instr_remove(&in->instr);
      return true;
   }
   case nir_intrinsic_emit_vertex:
      gs_emit(b, g, nir_intrinsic_stream_id(in));
      nir_instr_remove(&in->instr);
      return true;
   case nir_intrinsic_end_primitive:
      gs_cut(b, g, nir_intrinsic_stream_id(in));
      nir_instr_remove(&in->instr);
      return true;
   case nir_intrinsic_emit_vertex_with_counter: case nir_intrinsic_end_primitive_with_counter:
      snprintf(g->err, g->errsz, "gs_cs: counter forms of EmitVertex"); g->bad = true; return false;
   default:
      return false;
   }
}

/* Mesa lower_gs_instancing: [instance(n)] -> a loop in the thread, the loop counter is SV_GSInstanceID */
static bool gs_rewrite_invoc(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_load_invocation_id) return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def, nir_u2uN(b, data, in->def.bit_size));
   return true;
}

static void gs_instancing(nir_shader *gs)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(gs);
   nir_cf_list list;
   nir_cf_extract(&list, nir_before_impl(impl), nir_after_impl(impl));
   nir_builder b = nir_builder_at(nir_after_block(nir_start_block(impl)));
   nir_variable *i = nir_local_variable_create(impl, glsl_uint_type(), NULL);
   nir_store_var(&b, i, nir_imm_int(&b, 0), 1);
   nir_def *index;
   nir_loop *loop = nir_push_loop(&b);
   {
      index = nir_load_var(&b, i);
      nir_break_if(&b, nir_uge_imm(&b, index, gs->info.gs.invocations));
      b.cursor = nir_cf_reinsert(&list, b.cursor);
      nir_store_var(&b, i, nir_iadd_imm(&b, index, 1), 1);
      u_foreach_bit(st, gs->info.gs.active_stream_mask) nir_end_primitive(&b, .stream_id = st);   /* the strip ends between invocations */
   }
   nir_pop_loop(&b, loop);
   nir_progress(true, impl, nir_metadata_none);
   nir_shader_intrinsics_pass(gs, gs_rewrite_invoc, nir_metadata_control_flow, index);
}

static bool gs_lower_resource(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)data;
   if (in->intrinsic == nir_intrinsic_vulkan_resource_index) {
      b->cursor = nir_before_instr(&in->instr);
      nir_def_replace(&in->def, nir_imm_ivec2(b, nir_intrinsic_binding(in), 0));
      return true;
   }
   if (in->intrinsic == nir_intrinsic_load_vulkan_descriptor) { nir_def_replace(&in->def, in->src[0].ssa); return true; }
   return false;
}

static unsigned gs_type_size_vec4(const struct glsl_type *t, bool bindless) { (void)bindless; return glsl_count_attribute_slots(t, false); }

static nir_shader *gs_spirv_to_nir(const uint32_t *words, size_t nw, char *err, size_t errsz)
{
   struct spirv_to_nir_options so = {
      .environment = NIR_SPIRV_VULKAN, .ssbo_addr_format = nir_address_format_32bit_index_offset, .ubo_addr_format = nir_address_format_32bit_index_offset,
      .global_addr_format = nir_address_format_64bit_global, .shared_addr_format = nir_address_format_32bit_offset, .temp_addr_format = nir_address_format_32bit_offset,
      .constant_addr_format = nir_address_format_64bit_global, .push_const_addr_format = nir_address_format_32bit_offset,
   };
   nir_shader *nir = spirv_to_nir(words, nw, NULL, MESA_SHADER_GEOMETRY, "main", &so, &agx3c_nir_options);
   if (!nir) { snprintf(err, errsz, "spirv_to_nir failed (not a geometry shader with an entry point `main`?)"); return NULL; }
   nir_split_per_member_structs(nir);
   nir_lower_variable_initializers(nir, nir_var_function_temp | nir_var_shader_out);
   nir_lower_returns(nir);
   nir_inline_functions(nir);
   nir_remove_non_entrypoints(nir);
   nir_opt_deref(nir);
   nir_lower_vars_to_ssa(nir);
   nir_lower_io_vars_to_temporaries(nir, nir_shader_get_entrypoint(nir), nir_var_shader_out);   /* geometry: the outputs are copied out before every EmitVertex */
   nir_lower_global_vars_to_local(nir);
   nir_split_var_copies(nir);
   nir_lower_var_copies(nir);
   nir_lower_vars_to_ssa(nir);
   nir_lower_explicit_io(nir, nir_var_mem_ssbo | nir_var_mem_ubo, nir_address_format_32bit_index_offset);
   nir_shader_intrinsics_pass(nir, gs_lower_resource, nir_metadata_control_flow, NULL);
   nir_lower_system_values(nir);
   agx3c_lower_const_arrays(nir);
   nir_lower_io(nir, nir_var_shader_in | nir_var_shader_out, gs_type_size_vec4, 0);
   nir_lower_io_to_scalar(nir, nir_var_shader_in | nir_var_shader_out, NULL, NULL);
   nir_opt_constant_folding(nir);
   nir_opt_dce(nir);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   nir_validate_shader(nir, "geometry lowered");
   if (getenv("AGX3C_GS_NIR")) nir_print_shader(nir, stderr);
   return nir;
}

/* the GS NIR (consumed into a compute kernel): counters as locals, Emit / Cut lowered, the instancing loop; g->stat[] must be set (static counts, -1 = dynamic) */
static bool lower_gs_to_cs(nir_shader *s, struct gscs_ctx *g)
{
   const struct agx3c_key *key = g->key;
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   if (s->info.gs.invocations > 1) gs_instancing(s);
   else {
      nir_builder b0 = nir_builder_at(nir_before_impl(nir_shader_get_entrypoint(s)));
      nir_shader_intrinsics_pass(s, gs_rewrite_invoc, nir_metadata_control_flow, nir_imm_int(&b0, 0));
   }
   impl = nir_shader_get_entrypoint(s);
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_def *zero = nir_imm_int(&b, 0);
   /* no early return (a loop inside the if it would open nests too deep for our isel): threads past the count run on the last primitive's inputs and write the planner's spare areas of
    * the launch's last group; their SO writes are masked */
   g->t = nir_iadd(&b, nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0), gs_param(&b, AGX3C_GSCS_P_BASE));
   nir_def *tc = nir_umin(&b, g->t, nir_iadd_imm(&b, gs_param(&b, AGX3C_GSCS_P_COUNT), -1));
   nir_def *np = gs_param(&b, AGX3C_GSCS_P_NPRIM);
   g->prim = nir_umod(&b, tc, np);
   g->inst = nir_udiv(&b, tc, np);
   for (unsigned c = 0; c < key->gscs_nout; c++)
      for (unsigned k = 0; k < 4; k++) { g->val[c][k] = nir_local_variable_create(impl, glsl_uint_type(), NULL); gs_set(&b, g, GS_ST_VAL + 4 * (c) + (k), zero); }
   for (unsigned st = 0; st < 4; st++) {
      g->vtx[st] = nir_local_variable_create(impl, glsl_uint_type(), NULL); g->first[st] = nir_local_variable_create(impl, glsl_uint_type(), NULL); g->xfb[st] = nir_local_variable_create(impl, glsl_uint_type(), NULL);
      gs_set(&b, g, GS_ST_VTX + st, zero); gs_set(&b, g, GS_ST_FIRST + st, zero); gs_set(&b, g, GS_ST_XFB + st, zero);
   }
   g->nidx = nir_local_variable_create(impl, glsl_uint_type(), NULL);
   gs_set(&b, g, GS_ST_NIDX, zero);
   if (g->count && !g->probe) {                    /* the count buffer: SO primitives of streams 0..3 of the thread, 0 until an Emit completes one */
      nir_def *cb = nir_iadd(&b, gs_param(&b, AGX3C_GSCS_P_COUNTS), nir_imul_imm(&b, g->t, 16));
      for (unsigned st = 0; st < 4; st++) gs_heap_st(&b, zero, nir_iadd_imm(&b, cb, 4 * st));
   }
   b.cursor = nir_after_impl(impl);
   u_foreach_bit(st, s->info.gs.active_stream_mask) nir_end_primitive(&b, .stream_id = st);   /* Mesa: every primitive ends at the end of the shader */
   nir_shader_intrinsics_pass(s, gs_instr, nir_metadata_none, g);
   if (g->bad) return false;
   b.cursor = nir_after_impl(impl);
   if (g->probe) {
      nir_def *cb = nir_iadd(&b, gs_param(&b, AGX3C_GSCS_P_COUNTS), nir_imul_imm(&b, g->t, 16));
      for (unsigned st = 0; st < 4; st++) gs_heap_st(&b, gs_get(&b, g, GS_ST_XFB + st), nir_iadd_imm(&b, cb, 4 * st));
   } else if (!g->count && key->gscs_rast < 4) {               /* Mesa poly_pad_index_gs: the rest of the thread's window is restart */
      nir_variable *iv = nir_local_variable_create(impl, glsl_uint_type(), NULL);
      nir_store_var(&b, iv, gs_get(&b, g, GS_ST_NIDX), 1);
      nir_def *ib = nir_iadd(&b, gs_param(&b, AGX3C_GSCS_P_IB), nir_imul_imm(&b, g->t, 4 * g->win));
      nir_push_loop(&b);
      {
         nir_def *i = nir_load_var(&b, iv);
         nir_break_if(&b, nir_uge_imm(&b, i, g->win));
         gs_heap_st(&b, nir_imm_int(&b, -1), nir_iadd(&b, ib, nir_ishl_imm(&b, i, 2)));
         nir_store_var(&b, iv, nir_iadd_imm(&b, i, 1), 1);
      }
      nir_pop_loop(&b, NULL);
   }
   if (key->gscs_in_nclip || key->gscs_in_ncull)       /* CLIPGS: the compact clip / cull input arrays (arrayed GS io) are dead after the loads became heap reads; a compute shader has no arrayed io */
      nir_remove_dead_variables(s, nir_var_shader_in, NULL);
   s->info.stage = MESA_SHADER_COMPUTE;
   s->info.workgroup_size[0] = 64; s->info.workgroup_size[1] = 1; s->info.workgroup_size[2] = 1;
   s->info.workgroup_size_variable = false;
   nir_lower_returns(s);
   nir_lower_vars_to_ssa(s);
   agx3c_lower_idiv(s);
   nir_validate_shader(s, "gs_cs");
   return true;
}

/* the SO primitives of each stream one thread emits, when constant (Mesa nir_gs_count_vertices_and_primitives on the count kernel): the count kernel of a clone, folded */
static void gs_static_counts(const nir_shader *gs, struct gscs_ctx *g0, int out[4])
{
   static nir_shader_compiler_options unroll_opts;
   for (unsigned st = 0; st < 4; st++) out[st] = -1;
   nir_shader *s = nir_shader_clone(NULL, gs);
   struct gscs_ctx g = *g0;
   const unsigned inv = s->info.gs.invocations;
   g.count = g.probe = true;
   for (unsigned st = 0; st < 4; st++) g.stat[st] = 0;
   unroll_opts = agx3c_nir_options;                /* the clone only: loops with a constant trip count are unrolled so that the Emit count folds */
   unroll_opts.max_unroll_iterations = 64;
   s->options = &unroll_opts;
   s->info.gs.invocations = 1;                     /* one invocation; [instance(n)] multiplies (the loop of lower_gs_instancing) */
   for (unsigned i = 0; i < 8; i++) {
      bool p = false;
      NIR_PASS(p, s, nir_lower_vars_to_ssa); NIR_PASS(p, s, nir_opt_copy_prop); NIR_PASS(p, s, nir_opt_dce); NIR_PASS(p, s, nir_opt_constant_folding); NIR_PASS(p, s, nir_opt_algebraic);
      NIR_PASS(p, s, nir_opt_if, 0); NIR_PASS(p, s, nir_opt_dead_cf); NIR_PASS(p, s, nir_opt_remove_phis); NIR_PASS(p, s, nir_opt_loop_unroll);
      if (!p) break;
   }
   if (!lower_gs_to_cs(s, &g)) { ralloc_free(s); return; }
   for (unsigned i = 0; i < 8; i++) {
      bool p = false;
      NIR_PASS(p, s, nir_opt_copy_prop); NIR_PASS(p, s, nir_opt_dce); NIR_PASS(p, s, nir_opt_constant_folding); NIR_PASS(p, s, nir_opt_algebraic);
      NIR_PASS(p, s, nir_opt_if, 0); NIR_PASS(p, s, nir_opt_dead_cf); NIR_PASS(p, s, nir_opt_remove_phis);
      if (!p) break;
   }
   /* the count kernel stores nothing but the 4 count words of the thread (stream order): their values are the counts */
   nir_def *val[4];
   unsigned st = 0;
   nir_foreach_block(block, nir_shader_get_entrypoint(s))
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_store_ssbo) continue;
         if (st < 4) val[st] = nir_instr_as_intrinsic(instr)->src[0].ssa;
         st++;
      }
   if (st == 4)
      for (unsigned k = 0; k < 4; k++) out[k] = nir_scalar_is_const(nir_get_scalar(val[k], 0)) ? (int)(nir_scalar_as_uint(nir_get_scalar(val[k], 0)) * inv) : -1;
   ralloc_free(s);
}

static int compile_gscs(const uint32_t *words, size_t nw, const struct agx3c_key *key, struct agx3c_result *out)
{
   int rc = 0;
   char err[512];
   struct gscs_ctx g = {.key = key, .err = err, .errsz = sizeof err};
   nir_shader *s = NULL;
   if (!gs_in_verts(key->gscs_in_topo)) FAIL("gs_cs: input topology %u is not a geometry shader input (D3D11 1..5, 10..13)", key->gscs_in_topo);
   if (!key->gscs_vs_nout || key->gscs_vs_nout > 33 || !key->gscs_nout || key->gscs_nout > 32) FAIL("gs_cs: %u input / %u output record cells", key->gscs_vs_nout, key->gscs_nout);
   if (key->gscs_rast > 4 || key->vscs_nso > 64 || key->vscs_so_nbuf > 4) FAIL("gs_cs: rasterised stream %u, %u SO entries, %u SO buffers", key->gscs_rast, key->vscs_nso, key->vscs_so_nbuf);
   for (unsigned e = 0; e < key->vscs_nso; e++)
      if (key->vscs_so[e].buf >= key->vscs_so_nbuf || key->gscs_buf_stream[key->vscs_so[e].buf] > 3 || key->vscs_so[e].cell >= key->gscs_nout || key->vscs_so[e].comp0 + key->vscs_so[e].ncomp > 4)
         FAIL("gs_cs: SO entry %u (buffer %u, cell %u)", e, key->vscs_so[e].buf, key->vscs_so[e].cell);
   reset_opts(); agx3_opts.gg_mask = key->gg_mask; memcpy(agx3_opts.typed_fmt, key->typed_fmt, sizeof agx3_opts.typed_fmt);
   s = gs_spirv_to_nir(words, nw, err, sizeof err);
   if (!s) FAIL("%s", err);
   if (gs_in_verts(key->gscs_in_topo) != mesa_vertices_per_prim(s->info.gs.input_primitive)) {
      ralloc_free(s); FAIL("gs_cs: the draw topology %u gives %u vertices per primitive, the shader takes %u", key->gscs_in_topo, gs_in_verts(key->gscs_in_topo), mesa_vertices_per_prim(s->info.gs.input_primitive));
   }
   g.npv = s->info.gs.output_primitive == MESA_PRIM_POINTS ? 1 : s->info.gs.output_primitive == MESA_PRIM_LINE_STRIP ? 2 : 3;
   {
      unsigned inv = s->info.gs.invocations ? s->info.gs.invocations : 1;
      s->info.gs.invocations = inv;
      g.maxv = s->info.gs.vertices_out * inv;
      g.win = g.npv == 1 ? g.maxv : g.maxv + g.maxv / g.npv;   /* calculate_max_indices */
      out->gs_maxvert = s->info.gs.vertices_out; out->gs_invocations = inv;
   }
   /* record areas: the rasterised stream (area 0, even when it emits nothing: the index values assume it), then each other stream an SO buffer reads */
   for (unsigned st = 0; st < 4; st++) g.rs_of[st] = ~0u;
   g.nrs = 0;
   if (key->gscs_rast < 4) g.rs_of[key->gscs_rast] = g.nrs++;
   for (unsigned e = 0; e < key->vscs_nso; e++) {
      unsigned st = key->gscs_buf_stream[key->vscs_so[e].buf];
      if (g.rs_of[st] == ~0u) g.rs_of[st] = g.nrs++;
   }
   if (!g.nrs) g.nrs = 1;
   g.so_base = 1; g.cb_base = 1 + key->vscs_so_nbuf;
   if (!s->info.gs.vertices_out) { ralloc_free(s); FAIL("gs_cs: maxvertexcount 0"); }
   gs_static_counts(s, &g, g.stat);
   g.count = key->gscs_count != 0;
   out->gs_out_prim = g.npv; out->gs_stream_mask = s->info.gs.active_stream_mask; out->gs_in_verts = gs_in_verts(key->gscs_in_topo);
   out->gs_maxv = g.maxv; out->gs_win = g.win; out->gs_nrs = g.nrs;
   for (unsigned st = 0; st < 4; st++) out->gs_static[st] = g.stat[st];
   if (!lower_gs_to_cs(s, &g)) { ralloc_free(s); FAIL("%s", err); }
   out->nbindings = 0;
   out->binding[out->nbindings++] = (struct agx3c_cs_binding){1, 0, 0, 0};
   for (unsigned bf = 0; bf < key->vscs_so_nbuf; bf++) out->binding[out->nbindings++] = (struct agx3c_cs_binding){1, 0, 1 + bf, g.so_base + bf};
   for (unsigned n = 0; g.cb_base + n < 8 && out->nbindings < AGX3C_MAX_CS_BINDINGS; n++) out->binding[out->nbindings++] = (struct agx3c_cs_binding){2, 0, n, g.cb_base + n};
   rc = compile_cs_nir(s, key, out);
   s = NULL;
done:
   return rc;
}

/* libagx_prefix_sum_geom as a shared-memory scan: one group of 64 threads, for each stream the count words become inclusive sums, 64 at a time (Hillis-Steele in shared memory + a carry) */
static nir_shader *build_prefix_sum(void)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &agx3c_nir_options, "agx_gs_prefix_sum");
   b.shader->info.workgroup_size[0] = 64; b.shader->info.workgroup_size[1] = 1; b.shader->info.workgroup_size[2] = 1;
   b.shader->info.shared_size = 64 * 4;
   nir_def *lid = nir_channel(&b, nir_load_local_invocation_id(&b), 0);
   nir_def *n = gs_param(&b, AGX3C_PS_P_N), *cnt = gs_param(&b, AGX3C_PS_P_COUNTS);
   for (unsigned st = 0; st < 4; st++) {
      nir_variable *base = nir_local_variable_create(b.impl, glsl_uint_type(), NULL), *carry = nir_local_variable_create(b.impl, glsl_uint_type(), NULL);
      nir_store_var(&b, base, nir_imm_int(&b, 0), 1);
      nir_store_var(&b, carry, nir_imm_int(&b, 0), 1);
      nir_push_loop(&b);
      {
         nir_def *bs = nir_load_var(&b, base);
         nir_break_if(&b, nir_uge(&b, bs, n));
         nir_def *i = nir_iadd(&b, bs, lid), *in = nir_ult(&b, i, n);
         /* lanes past the end read / write a scratch word after the count buffer (the planner's 64 spare bytes): no if scope around the barriers */
         nir_def *at = nir_iadd(&b, cnt, nir_iadd_imm(&b, nir_imul_imm(&b, nir_bcsel(&b, in, i, n), 16), 4 * st));
         nir_def *x = nir_bcsel(&b, in, gs_heap_ld(&b, at), nir_imm_int(&b, 0));
         nir_def *sh = nir_ishl_imm(&b, lid, 2);
         for (unsigned d = 1; d < 64; d *= 2) {
            nir_store_shared(&b, x, sh, .align_mul = 4);
            nir_barrier(&b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP, .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
            nir_def *y = nir_load_shared(&b, 1, 32, nir_ishl_imm(&b, nir_bcsel(&b, nir_uge_imm(&b, lid, d), nir_iadd_imm(&b, lid, -(int)d), nir_imm_int(&b, 0)), 2), .align_mul = 4);
            x = nir_iadd(&b, x, nir_bcsel(&b, nir_uge_imm(&b, lid, d), y, nir_imm_int(&b, 0)));
            nir_barrier(&b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP, .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
         }
         nir_def *c = nir_load_var(&b, carry);
         nir_store_shared(&b, x, sh, .align_mul = 4);
         nir_barrier(&b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP, .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
         nir_def *tot = nir_load_shared(&b, 1, 32, nir_imm_int(&b, 63 * 4), .align_mul = 4);
         nir_def *xc = nir_iadd(&b, x, c);
         gs_heap_st(&b, xc, at);
         nir_barrier(&b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP, .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
         nir_store_var(&b, carry, nir_iadd(&b, c, tot), 1);
         nir_store_var(&b, base, nir_iadd_imm(&b, bs, 64), 1);
      }
      nir_pop_loop(&b, NULL);
   }
   nir_lower_vars_to_ssa(b.shader);
   return b.shader;
}

/* Mesa poly_pre_gs (the SO part) with the D3D11 overflow rule; one thread */
static nir_shader *build_pre_gs(void)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &agx3c_nir_options, "agx_gs_pre_gs");
   b.shader->info.workgroup_size[0] = 1; b.shader->info.workgroup_size[1] = 1; b.shader->info.workgroup_size[2] = 1;
   nir_def *n = gs_param(&b, AGX3C_PG_P_N), *cnt = gs_param(&b, AGX3C_PG_P_COUNTS), *gp = gs_param(&b, AGX3C_PG_P_GSPARAM), *res = gs_param(&b, AGX3C_PG_P_RESULT), *npv = gs_param(&b, AGX3C_PG_P_NPV);
   nir_def *last = nir_iadd(&b, cnt, nir_imul_imm(&b, nir_umax(&b, nir_iadd_imm(&b, n, -1), nir_imm_int(&b, 0)), 16));
   nir_def *gen[4], *wr[4], *fit[4];
   for (unsigned st = 0; st < 4; st++) {
      nir_def *stat = gs_param(&b, AGX3C_PG_P_STATIC0 + st);
      nir_def *dyn = nir_bcsel(&b, nir_ieq_imm(&b, n, 0), nir_imm_int(&b, 0), gs_heap_ld(&b, nir_iadd_imm(&b, last, 4 * st)));
      gen[st] = nir_bcsel(&b, nir_ieq_imm(&b, stat, -1), dyn, nir_imul(&b, n, stat));
      fit[st] = nir_imm_int(&b, -1);
   }
   for (unsigned bf = 0; bf < 4; bf++) {
      nir_def *bs = gs_param(&b, AGX3C_PG_P_BUFSTREAM0 + bf), *per = nir_imul(&b, npv, gs_param(&b, AGX3C_PG_P_STRIDE0 + bf));
      nir_def *f = nir_udiv(&b, gs_param(&b, AGX3C_PG_P_ROOM0 + bf), nir_umax(&b, per, nir_imm_int(&b, 1)));
      for (unsigned st = 0; st < 4; st++) fit[st] = nir_bcsel(&b, nir_ieq_imm(&b, bs, st), nir_umin(&b, fit[st], f), fit[st]);
   }
   for (unsigned st = 0; st < 4; st++) {
      wr[st] = nir_umin(&b, gen[st], fit[st]);
      gs_heap_st(&b, wr[st], nir_iadd_imm(&b, gp, 4 * (AGX3C_GSCS_P_SO_LIM0 + st)));
      gs_heap_st(&b, gen[st], nir_iadd_imm(&b, res, 4 * st));
      gs_heap_st(&b, wr[st], nir_iadd_imm(&b, res, 16 + 4 * st));
      gs_heap_st(&b, nir_b2i32(&b, nir_ult(&b, wr[st], gen[st])), nir_iadd_imm(&b, res, 32 + 4 * st));
   }
   for (unsigned bf = 0; bf < 4; bf++) {
      nir_def *bs = gs_param(&b, AGX3C_PG_P_BUFSTREAM0 + bf), *w = nir_imm_int(&b, 0);
      for (unsigned st = 0; st < 4; st++) w = nir_bcsel(&b, nir_ieq_imm(&b, bs, st), wr[st], w);
      gs_heap_st(&b, nir_imul(&b, nir_imul(&b, w, npv), gs_param(&b, AGX3C_PG_P_STRIDE0 + bf)), nir_iadd_imm(&b, res, 48 + 4 * bf));
   }
   agx3c_lower_idiv(b.shader);
   return b.shader;
}

int agx3c_compile_gs_internal(unsigned kind, const struct agx3c_key *key, struct agx3c_result *out)
{
   int rc = 0;
   memset(out, 0, sizeof *out);
   agx3c_native_init();
   if (!key) FAIL("the GS chain kernels need a key (GG6G)");
   if (kind > AGX3C_GSK_PRE_GS) FAIL("GS chain kernel %u", kind);
   reset_opts(); agx3_opts.gg_mask = key->gg_mask; memcpy(agx3_opts.typed_fmt, key->typed_fmt, sizeof agx3_opts.typed_fmt);
   nir_shader *s = kind == AGX3C_GSK_PREFIX_SUM ? build_prefix_sum() : build_pre_gs();
   out->stage = AGX3C_STAGE_CS;
   out->nbindings = 1;
   out->binding[0] = (struct agx3c_cs_binding){1, 0, 0, 0};
   rc = compile_cs_nir(s, key, out);
done:
   return rc;
}

/* ---- GG6T (AGX3C_GG_TESS): the tessellator kernels (tools/agx3c/tess: Microsoft's D3D11 reference tessellator as adapted by Mesa, MIT; built by tess/build.sh into agx3c_tess_spv.h) ----
 * OpenCL C with 32-bit pointers: the kernel's one argument is the heap pointer, which is 0 here (the heap is slot 0 and every address is a heap byte offset), so global loads / stores become
 * SSBO accesses of slot 0 at the 32-bit address. */
#include "agx3c_tess_spv.h"

static bool tess_global_to_ssbo(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)data;
   b->cursor = nir_before_instr(&in->instr);
   switch (in->intrinsic) {
   case nir_intrinsic_load_kernel_input: case nir_intrinsic_load_base_global_invocation_id: case nir_intrinsic_load_base_workgroup_id:   /* the heap pointer argument (0) / the CL global offset (0) */
      nir_def_replace(&in->def, nir_imm_zero(b, in->def.num_components, in->def.bit_size)); return true;
   case nir_intrinsic_load_global: case nir_intrinsic_load_global_constant: {
      nir_def *v = nir_load_ssbo(b, in->def.num_components, in->def.bit_size, nir_imm_int(b, 0), in->src[0].ssa, .align_mul = nir_intrinsic_align_mul(in), .align_offset = nir_intrinsic_align_offset(in));
      nir_def_replace(&in->def, v);
      return true;
   }
   case nir_intrinsic_store_global:
      nir_store_ssbo(b, in->src[0].ssa, nir_imm_int(b, 0), in->src[1].ssa, .write_mask = nir_intrinsic_write_mask(in), .align_mul = nir_intrinsic_align_mul(in), .align_offset = nir_intrinsic_align_offset(in));
      nir_instr_remove(&in->instr);
      return true;
   default: return false;
   }
}

/* `(T *)array` decays of private arrays (CL initialisers and array arguments): (cast of an array of T)[i] -> array[i], a load / store of the cast itself -> array[0], so that vars_to_ssa takes them */
static bool tess_array_casts(nir_shader *s)
{
   bool progress = false;
   nir_foreach_function_impl(impl, s) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl)
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_deref) continue;
            nir_deref_instr *d = nir_instr_as_deref(instr);
            if (d->deref_type != nir_deref_type_cast) continue;
            nir_deref_instr *par = nir_src_as_deref(d->parent);
            if (par && par->type == d->type && nir_deref_mode_is(par, nir_var_function_temp)) {   /* a cast to its own type */
               nir_def_replace(&d->def, &par->def);
               progress = true;
               continue;
            }
            if (!par || !glsl_type_is_array(par->type) || glsl_get_array_element(par->type) != d->type) continue;
            nir_foreach_use_safe(use, &d->def) {
               nir_instr *ui = nir_src_use_instr(use);
               b.cursor = nir_before_instr(ui);
               if (ui->type == nir_instr_type_deref && nir_instr_as_deref(ui)->deref_type == nir_deref_type_ptr_as_array) {
                  nir_deref_instr *pa = nir_instr_as_deref(ui);
                  nir_def_replace(&pa->def, &nir_build_deref_array(&b, par, pa->arr.index.ssa)->def);
                  progress = true;
               } else if (ui->type == nir_instr_type_intrinsic) {
                  nir_src_rewrite(use, &nir_build_deref_array_imm(&b, par, 0)->def);
                  progress = true;
               }
            }
         }
      nir_progress(progress, impl, nir_metadata_control_flow);
   }
   return progress;
}

static void tess_opt(nir_shader *s)
{
   for (unsigned i = 0; i < 16; i++) {
      bool p = false;
      NIR_PASS(p, s, nir_opt_copy_prop); NIR_PASS(p, s, nir_opt_copy_prop_vars); NIR_PASS(p, s, nir_opt_deref); NIR_PASS(p, s, nir_opt_dce); NIR_PASS(p, s, nir_opt_undef);
      NIR_PASS(p, s, nir_opt_constant_folding); NIR_PASS(p, s, nir_opt_cse); NIR_PASS(p, s, nir_split_var_copies); NIR_PASS(p, s, nir_lower_var_copies); NIR_PASS(p, s, nir_lower_vars_to_ssa);
      NIR_PASS(p, s, nir_opt_algebraic); NIR_PASS(p, s, nir_opt_if, 0); NIR_PASS(p, s, nir_opt_dead_cf); NIR_PASS(p, s, nir_opt_remove_phis); NIR_PASS(p, s, nir_opt_loop_unroll);
      NIR_PASS(p, s, nir_remove_dead_variables, nir_var_function_temp, NULL);
      NIR_PASS(p, s, tess_array_casts);
      if (!p) break;
   }
}

/* CL bool truncations (u2u1 / i2i1: the low bit) -> (x & 1) != 0 */
static bool tess_lower_to_bool(nir_builder *b, nir_alu_instr *a, void *data)
{
   (void)data;
   if (a->def.num_components != 1) return false;
   b->cursor = nir_before_instr(&a->instr);
   if (a->op == nir_op_b2i8 || a->op == nir_op_b2i16) {   /* a bool stored as a CL char: 0 / 1 */
      nir_def_replace(&a->def, nir_u2uN(b, nir_b2i32(b, nir_ssa_for_alu_src(b, a, 0)), a->def.bit_size));
      return true;
   }
   if (a->op != nir_op_u2u1 && a->op != nir_op_i2i1) return false;
   nir_def *x = nir_ssa_for_alu_src(b, a, 0);
   nir_def_replace(&a->def, nir_ine_imm(b, nir_iand_imm(b, x, 1), 0));
   return true;
}

/* a 1-bit phi -> a phi of 0 / 1 words and a compare after it (our back end takes no boolean phis) */
static bool tess_bool_phis(nir_shader *s)
{
   bool progress = false;
   nir_foreach_function_impl(impl, s) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl)
         nir_foreach_phi_safe(phi, block) {
            if (phi->def.bit_size != 1) continue;
            nir_foreach_phi_src(src, phi) {
               b.cursor = nir_after_block_before_jump(src->pred);
               nir_src_rewrite(&src->src, nir_b2i32(&b, src->src.ssa));
            }
            phi->def.bit_size = 32;
            b.cursor = nir_after_phis(block);
            nir_def *t = nir_ine_imm(&b, &phi->def, 0);
            nir_def_rewrite_uses_after(&phi->def, t);
            progress = true;
         }
      nir_progress(progress, impl, nir_metadata_control_flow);
   }
   return progress;
}

static unsigned tess_bit_size(const nir_instr *instr, void *data)
{
   (void)data;
   if (instr->type == nir_instr_type_phi) return nir_instr_as_phi((nir_instr *)instr)->def.bit_size < 32 ? 32 : 0;
   if (instr->type != nir_instr_type_alu) return 0;
   const nir_alu_instr *a = nir_instr_as_alu(instr);
   if (nir_op_infos[a->op].is_conversion || a->op == nir_op_mov || a->op == nir_op_vec2 || a->op == nir_op_vec3 || a->op == nir_op_vec4) return 0;
   if (a->def.bit_size == 8 || a->def.bit_size == 16) return 32;
   return a->def.bit_size == 1 && nir_op_infos[a->op].num_inputs && nir_src_bit_size(a->src[0].src) < 32 && nir_src_bit_size(a->src[0].src) > 1 ? 32 : 0;
}

static nir_shader *tess_kernel_nir(unsigned kind, char *err, size_t errsz)
{
   static const char *const entry[AGX3C_TSK_N] = {"agx_tess_tri_count", "agx_tess_tri_emit", "agx_tess_quad_count", "agx_tess_quad_emit", "agx_tess_isoline_count", "agx_tess_isoline_emit", "agx_tess_quad_emit_idx"};
   struct spirv_to_nir_options so = {
      .environment = NIR_SPIRV_OPENCL, .global_addr_format = nir_address_format_32bit_global, .constant_addr_format = nir_address_format_32bit_global,
      .shared_addr_format = nir_address_format_32bit_offset, .temp_addr_format = nir_address_format_32bit_offset,
   };
   nir_shader *nir = spirv_to_nir(agx3c_tess_spv, sizeof agx3c_tess_spv / 4, NULL, MESA_SHADER_KERNEL, entry[kind], &so, &agx3c_nir_options);
   if (!nir) { snprintf(err, errsz, "spirv_to_nir of the tessellator kernel %s failed", entry[kind]); return NULL; }
   NIR_PASS(_, nir, nir_lower_goto_ifs);
   NIR_PASS(_, nir, nir_opt_dead_cf);
   NIR_PASS(_, nir, nir_lower_variable_initializers, nir_var_function_temp);
   NIR_PASS(_, nir, nir_lower_returns);
   NIR_PASS(_, nir, nir_inline_functions);
   nir_remove_non_entrypoints(nir);
   tess_opt(nir);
   NIR_PASS(_, nir, nir_split_struct_vars, nir_var_function_temp);
   NIR_PASS(_, nir, nir_split_array_vars, nir_var_function_temp);
   tess_opt(nir);
   /* private arrays with a dynamic index (the per-edge factor contexts): if-ladders, then registers */
   NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees, nir_var_function_temp, UINT32_MAX);
   tess_opt(nir);
   NIR_PASS(_, nir, nir_split_struct_vars, nir_var_function_temp);
   NIR_PASS(_, nir, nir_split_array_vars, nir_var_function_temp);
   tess_opt(nir);
   NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_mem_global | nir_var_uniform, glsl_get_cl_type_size_align);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global, nir_address_format_32bit_global);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_uniform, nir_address_format_32bit_offset);
   nir_shader_intrinsics_pass(nir, tess_global_to_ssbo, nir_metadata_control_flow, NULL);
   NIR_PASS(_, nir, nir_lower_system_values);
   nir_shader_intrinsics_pass(nir, tess_global_to_ssbo, nir_metadata_control_flow, NULL);
   tess_opt(nir);
   NIR_PASS(_, nir, nir_lower_bit_size, tess_bit_size, NULL);   /* CL bools / chars in private structs: 32-bit values */
   tess_opt(nir);
   NIR_PASS(_, nir, nir_shader_alu_pass, tess_lower_to_bool, nir_metadata_control_flow, NULL);
   tess_opt(nir);
   NIR_PASS(_, nir, tess_bool_phis);
   NIR_PASS(_, nir, nir_opt_dce);
   nir->info.stage = MESA_SHADER_COMPUTE;
   nir->info.workgroup_size[0] = 64; nir->info.workgroup_size[1] = 1; nir->info.workgroup_size[2] = 1;
   nir->info.workgroup_size_variable = false;
   agx3c_lower_idiv(nir);
   nir_validate_shader(nir, "tess kernel");
   if (getenv("AGX3C_TESS_NIR")) nir_print_shader(nir, stderr);
   return nir;
}

int agx3c_compile_tess_internal(unsigned kind, const struct agx3c_key *key, struct agx3c_result *out)
{
   int rc = 0;
   char err[512];
   memset(out, 0, sizeof *out);
   agx3c_native_init();
   if (!key) FAIL("the tessellator kernels need a key");
   if (kind >= AGX3C_TSK_N) FAIL("tessellator kernel %u", kind);
   reset_opts(); agx3_opts.gg_mask = key->gg_mask; memcpy(agx3_opts.typed_fmt, key->typed_fmt, sizeof agx3_opts.typed_fmt);
   nir_shader *s = tess_kernel_nir(kind, err, sizeof err);
   if (!s) FAIL("%s", err);
   out->stage = AGX3C_STAGE_CS;
   out->nbindings = 1;
   out->binding[0] = (struct agx3c_cs_binding){1, 0, 0, 0};
   rc = compile_cs_nir(s, key, out);
done:
   return rc;
}

/* ---- GG6T (AGX3C_GG_TESS): hull / domain shaders as compute (AGX3C_STAGE_HS_CS / DS_CS) ----
 * After Mesa src/poly/nir/poly_nir_lower_tess.c (poly_nir_lower_tcs / poly_nir_lower_tes with hw = false; Copyright 2023 Alyssa Rosenzweig, SPDX-License-Identifier: MIT; the MIT text is in
 * tools/agx3c/native/NOTICE): the HS runs one workgroup per patch with one thread per output control point (barrier between the control-point and patch-constant phases as in dxil-spirv's TCS),
 * its outputs go to the patch's HS output area in the heap; the DS runs one thread per tessellated point, reads its patch's HS outputs and writes a vertex record.  Our changes: SSBO slot + offset
 * addressing into the prerast heap, D3D11 register-indexed records (AGX3C key ts_* layout), the tessellator's factor layout at the start of the patch area. */
static nir_shader *ts_spirv_to_nir(const uint32_t *words, size_t nw, mesa_shader_stage st, uint64_t gg_mask, char *err, size_t errsz)
{
   struct spirv_to_nir_options so = {
      .environment = NIR_SPIRV_VULKAN, .ssbo_addr_format = nir_address_format_32bit_index_offset, .ubo_addr_format = nir_address_format_32bit_index_offset,
      .global_addr_format = nir_address_format_64bit_global, .shared_addr_format = nir_address_format_32bit_offset, .temp_addr_format = nir_address_format_32bit_offset,
      .constant_addr_format = nir_address_format_64bit_global, .push_const_addr_format = nir_address_format_32bit_offset,
   };
   nir_shader *nir = spirv_to_nir(words, nw, NULL, st, "main", &so, &agx3c_nir_options);
   if (!nir) { snprintf(err, errsz, "spirv_to_nir failed (not a %s shader with an entry point `main`?)", st == MESA_SHADER_TESS_CTRL ? "hull" : "domain"); return NULL; }
   nir_split_per_member_structs(nir);
   nir_lower_variable_initializers(nir, nir_var_function_temp | nir_var_shader_out);
   nir_lower_returns(nir);
   nir_inline_functions(nir);
   nir_remove_non_entrypoints(nir);
   nir_opt_deref(nir);
   nir_lower_vars_to_ssa(nir);
   if (st == MESA_SHADER_TESS_EVAL) nir_lower_io_vars_to_temporaries(nir, nir_shader_get_entrypoint(nir), nir_var_shader_out);   /* the DS reads its outputs back; stored once at the end */
   nir_lower_global_vars_to_local(nir);
   nir_split_var_copies(nir);
   nir_lower_var_copies(nir);
   nir_lower_vars_to_ssa(nir);
   nir_lower_explicit_io(nir, nir_var_mem_ssbo | nir_var_mem_ubo, nir_address_format_32bit_index_offset);
   nir_shader_intrinsics_pass(nir, gs_lower_resource, nir_metadata_control_flow, NULL);
   nir_lower_system_values(nir);
   agx3c_lower_const_arrays(nir);
   if (gg_mask & AGX3C_GG_TSLOOP) {    /* GEO2: dxilconv's fork phases are loops over the instance id whose index is the row of the patch-constant store (one per tess-factor edge / inside factor); unrolled
                                        * (constant trip count) BEFORE the I/O lowering (after it a compact tess-level array index is a slot offset, not a component), the stores get constant offsets that ts_patch_word needs; plain pass calls, not NIR_PASS (the debug validator) */
      static nir_shader_compiler_options unroll_opts;

      unroll_opts = agx3c_nir_options;
      unroll_opts.max_unroll_iterations = 64;
      nir->options = &unroll_opts;
      for (unsigned i = 0; i < 8; i++) {
         bool p = false;
         p |= nir_lower_vars_to_ssa(nir); p |= nir_opt_copy_prop(nir); p |= nir_opt_dce(nir); p |= nir_opt_constant_folding(nir); p |= nir_opt_algebraic(nir);
         p |= nir_opt_if(nir, 0); p |= nir_opt_dead_cf(nir); p |= nir_opt_remove_phis(nir); p |= nir_opt_loop_unroll(nir);
         if (!p) break;
      }
      nir_remove_dead_variables(nir, nir_var_shader_in, NULL);   /* an unread compact clip-distance input array (float[32][1]) trips the debug validator once the loops are gone */
      nir->options = &agx3c_nir_options;
   }
   nir_lower_io(nir, nir_var_shader_in | nir_var_shader_out, gs_type_size_vec4, 0);
   nir_lower_io_to_scalar(nir, nir_var_shader_in | nir_var_shader_out, NULL, NULL);
   nir_opt_constant_folding(nir);
   nir_opt_dce(nir);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   nir_validate_shader(nir, "hull / domain lowered");
   if (getenv("AGX3C_TS_NIR")) nir_print_shader(nir, stderr);
   return nir;
}

struct tscs_ctx {
   const struct agx3c_key *key;
   bool hs, bad;
   nir_def *patch, *pin, *inst, *t, *tc, *area;
   unsigned ncp_in, ncp_out, cp_nout, npc, stride, nout, domain;
   unsigned ncb;      /* TSTEX: the highest constant buffer register used + 1 (a kernel with textures lists only these CBV slots: the 8 kernel slots also hold the descriptor pairs) */
   unsigned cp_sel;   /* HSSPLIT (key ts_cp_sel): 0 = the whole HS, k + 1 = control-point phase of output control point k only, 0xffff = patch-constant phase only (outputs go through the heap area) */
   char *err; size_t errsz;
};

static unsigned ts_pc_cell(unsigned loc) { return loc >= VARYING_SLOT_PATCH0 && loc < VARYING_SLOT_PATCH0 + 32 ? loc - VARYING_SLOT_PATCH0 : ~0u; }
static bool ts_bad(struct tscs_ctx *c, const char *m, unsigned v) { snprintf(c->err, c->errsz, "%s_cs: %s %u", c->hs ? "hs" : "ds", m, v); c->bad = true; return false; }

/* the byte offset of a word in the thread's patch area (tess factors / patch constants / control points), relative to the area */
static nir_def *ts_patch_word(nir_builder *b, struct tscs_ctx *c, nir_intrinsic_instr *in, nir_def *vtx)
{
   nir_io_semantics sem = nir_intrinsic_io_semantics(in);
   unsigned comp = nir_intrinsic_component(in);
   if (!nir_src_is_const(*nir_get_io_offset_src(in))) { ts_bad(c, "indirect output / input slot at location", sem.location); return NULL; }
   unsigned loc = sem.location + nir_src_as_uint(*nir_get_io_offset_src(in));
   if (vtx) {
      unsigned cell = gs_cell(loc);
      if (cell == ~0u || cell >= c->cp_nout) { ts_bad(c, "control-point slot outside the record cells, location", loc); return NULL; }
      nir_def *slot = nir_iadd_imm(b, nir_imul_imm(b, vtx, c->cp_nout), cell);
      return nir_iadd_imm(b, nir_imul_imm(b, slot, 16), 32 + 16 * c->npc + 4 * comp);
   }
   if (loc == VARYING_SLOT_TESS_LEVEL_OUTER) return nir_imm_int(b, 4 * comp);
   if (loc == VARYING_SLOT_TESS_LEVEL_INNER) return nir_imm_int(b, 16 + 4 * comp);
   unsigned cell = ts_pc_cell(loc);
   if (cell == ~0u || cell >= c->npc) { ts_bad(c, "patch-constant slot outside the patch cells, location", loc); return NULL; }
   return nir_imm_int(b, 32 + 16 * cell + 4 * comp);
}

static bool ts_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct tscs_ctx *c = data;
   const struct agx3c_key *key = c->key;
   b->cursor = nir_before_instr(&in->instr);
   switch (in->intrinsic) {
   case nir_intrinsic_load_per_vertex_input:
      if (in->def.bit_size != 32 || in->def.num_components != 1) return ts_bad(c, "non-32-bit input of components", in->def.num_components);
      if (c->hs) {   /* the VS_CS record of input control point v of the patch */
         nir_io_semantics sem = nir_intrinsic_io_semantics(in);
         if (!nir_src_is_const(in->src[1])) return ts_bad(c, "indirect input slot at location", sem.location);
         unsigned cell = gs_cell(sem.location + nir_src_as_uint(in->src[1]));
         if (cell == ~0u || cell >= key->ts_vs_nout) return ts_bad(c, "input slot is not a VS record cell, location", sem.location);
         nir_def *rec = nir_iadd(b, nir_imul(b, c->inst, gs_param(b, AGX3C_HS_P_NVERT)), nir_iadd(b, nir_imul_imm(b, c->pin, c->ncp_in), in->src[0].ssa));
         nir_def_replace(&in->def, gs_heap_ld(b, nir_iadd(b, gs_param(b, AGX3C_HS_P_VSOUT), nir_iadd_imm(b, nir_imul_imm(b, rec, 16 * key->ts_vs_nout), 16 * cell + 4 * nir_intrinsic_component(in)))));
         return true;
      } else {       /* an HS output control point */
         nir_def *off = ts_patch_word(b, c, in, in->src[0].ssa);
         if (!off) return false;
         nir_def_replace(&in->def, gs_heap_ld(b, nir_iadd(b, c->area, off)));
         return true;
      }
   case nir_intrinsic_load_per_vertex_output: case nir_intrinsic_load_output: case nir_intrinsic_load_input: {
      if (in->intrinsic != nir_intrinsic_load_per_vertex_output && !(c->hs ? in->intrinsic == nir_intrinsic_load_output : in->intrinsic == nir_intrinsic_load_input)) return false;
      nir_def *off = ts_patch_word(b, c, in, in->intrinsic == nir_intrinsic_load_per_vertex_output ? in->src[0].ssa : NULL);
      if (!off) return false;
      /* HS: its outputs are read from the group's shared copy of the patch area (the phase barrier is a workgroup barrier over shared memory, the proven form); a split HS reads the heap area */
      nir_def_replace(&in->def, c->hs && !c->cp_sel ? nir_load_shared(b, 1, 32, off, .align_mul = 4) : gs_heap_ld(b, nir_iadd(b, c->area, off)));
      return true;
   }
   case nir_intrinsic_store_per_vertex_output: case nir_intrinsic_store_output: {
      nir_def *v = in->src[0].ssa;
      if (v->bit_size != 32 || v->num_components != 1) return ts_bad(c, "non-32-bit output of components", v->num_components);
      if (!c->hs) {  /* the DS record (cell 0 = SV_Position, 1 + n = register n); clip / cull distances are not cells */
         nir_io_semantics sem = nir_intrinsic_io_semantics(in);
         unsigned cell = gs_cell(sem.location);
         if (cell == ~0u && (key->rec_nclip || key->rec_ncull)) {
            if (!nir_src_is_const(in->src[1]) || nir_src_as_uint(in->src[1])) return ts_bad(c, "indirect / offset clip distance store, location", sem.location);
            cell = rec_clip_cell(sem.location, key->ts_nout, key->rec_nclip, key->rec_ncull);
         }
         if (cell == ~0u) { nir_instr_remove(&in->instr); return true; }
         if (cell >= key->ts_nout || !nir_src_is_const(in->src[1]) || nir_src_as_uint(in->src[1])) return ts_bad(c, "output slot is not a record cell, location", sem.location);
         nir_def *off = nir_iadd(b, gs_param(b, AGX3C_DS_P_OUT), nir_iadd_imm(b, nir_imul_imm(b, c->t, 16 * key->ts_nout), 16 * cell + 4 * nir_intrinsic_component(in)));
         gs_heap_st(b, v, off);
         nir_instr_remove(&in->instr);
         return true;
      }
      if (c->cp_sel && (in->intrinsic == nir_intrinsic_store_per_vertex_output) == (c->cp_sel == 0xffffu)) { nir_instr_remove(&in->instr); return true; }   /* HSSPLIT: the other phase's store */
      nir_def *off = ts_patch_word(b, c, in, in->intrinsic == nir_intrinsic_store_per_vertex_output ? in->src[1].ssa : NULL);
      if (!off) return false;
      gs_heap_st(b, v, nir_iadd(b, c->area, off));
      if (!c->cp_sel) nir_store_shared(b, v, off, .align_mul = 4);
      nir_instr_remove(&in->instr);
      return true;
   }
   case nir_intrinsic_load_tess_level_outer: case nir_intrinsic_load_tess_level_inner: {
      nir_def *w[4];
      for (unsigned k = 0; k < in->def.num_components; k++) {
         unsigned o = (in->intrinsic == nir_intrinsic_load_tess_level_inner ? 16 : 0) + 4 * k;
         w[k] = c->hs && !c->cp_sel ? nir_load_shared(b, 1, 32, nir_imm_int(b, o), .align_mul = 4) : gs_heap_ld(b, nir_iadd_imm(b, c->area, o));
      }
      nir_def_replace(&in->def, nir_vec(b, w, in->def.num_components));
      return true;
   }
   case nir_intrinsic_load_tess_coord: {   /* the point's 16.16 fixed-point u / v (exact in a float); a triangle's w = 1 - u - v */
      nir_def *pt = nir_iadd(b, gs_param(b, AGX3C_DS_P_POINTS), nir_imul_imm(b, c->tc, 16));
      nir_def *u = nir_fmul_imm(b, nir_u2f32(b, gs_heap_ld(b, pt)), 1.0 / 65536.0), *v = nir_fmul_imm(b, nir_u2f32(b, gs_heap_ld(b, nir_iadd_imm(b, pt, 4))), 1.0 / 65536.0);
      nir_def *w = c->domain == 0 ? nir_fsub(b, nir_fsub_imm(b, 1.0, u), v) : nir_imm_float(b, 0.0);
      nir_def_replace(&in->def, nir_vec3(b, u, v, w));
      return true;
   }
   case nir_intrinsic_load_invocation_id: nir_def_replace(&in->def, c->cp_sel ? nir_imm_int(b, c->cp_sel == 0xffffu ? 0 : c->cp_sel - 1) : nir_channel(b, nir_load_local_invocation_id(b), 0)); return true;
   case nir_intrinsic_load_primitive_id: nir_def_replace(&in->def, c->hs ? c->pin : c->patch); return true;
   case nir_intrinsic_load_patch_vertices_in: nir_def_replace(&in->def, nir_imm_int(b, c->hs ? c->ncp_in : c->ncp_out)); return true;
   case nir_intrinsic_barrier:   /* HSSPLIT: the phases are separate dispatches, the dispatch boundary orders them */
      if (c->cp_sel) { nir_instr_remove(&in->instr); return true; }
      /* the control-point / patch-constant phase barrier: the outputs other threads read are in shared memory */
      if (nir_intrinsic_memory_modes(in) & nir_var_shader_out) {
         nir_intrinsic_set_memory_modes(in, (nir_intrinsic_memory_modes(in) & ~nir_var_shader_out) | nir_var_mem_shared);
         nir_intrinsic_set_memory_scope(in, SCOPE_WORKGROUP);
      }
      return true;
   case nir_intrinsic_load_ubo:
      uint32_t cbi;
      if (!cb_index_const(in->src[0], c->key->gg_mask, &cbi)) return ts_bad(c, "indirect constant buffer index", 0);
      if (cbi + 1 > c->ncb) c->ncb = cbi + 1;
      nir_src_rewrite(&in->src[0], nir_imm_int(b, 1 + cbi));
      return true;
   default:
      return false;
   }
}

/* the HS's control-point / patch-constant cells (the highest written + 1) */
static void ts_hs_cells(nir_shader *s, unsigned *cp, unsigned *pc)
{
   *cp = *pc = 0;
   nir_foreach_block(block, nir_shader_get_entrypoint(s))
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic) continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic != nir_intrinsic_store_per_vertex_output && in->intrinsic != nir_intrinsic_store_output) continue;
         unsigned loc = nir_intrinsic_io_semantics(in).location + (nir_src_is_const(*nir_get_io_offset_src(in)) ? nir_src_as_uint(*nir_get_io_offset_src(in)) : 0);
         unsigned cell = in->intrinsic == nir_intrinsic_store_output ? ts_pc_cell(loc) : gs_cell(loc);
         if (cell == ~0u) continue;
         if (in->intrinsic == nir_intrinsic_store_output) *pc = MAX2(*pc, cell + 1); else *cp = MAX2(*cp, cell + 1);
      }
}

static int compile_tscs(const uint32_t *words, size_t nw, enum agx3c_stage stage, const struct agx3c_key *key, struct agx3c_result *out)
{
   int rc = 0;
   char err[512];
   struct tscs_ctx c = {.key = key, .hs = stage == AGX3C_STAGE_HS_CS, .err = err, .errsz = sizeof err};
   reset_opts(); agx3_opts.gg_mask = key->gg_mask; memcpy(agx3_opts.typed_fmt, key->typed_fmt, sizeof agx3_opts.typed_fmt);
   nir_shader *s = ts_spirv_to_nir(words, nw, c.hs ? MESA_SHADER_TESS_CTRL : MESA_SHADER_TESS_EVAL, key->gg_mask, err, sizeof err);
   if (!s) FAIL("%s", err);
   c.domain = s->info.tess._primitive_mode == TESS_PRIMITIVE_TRIANGLES ? 0 : s->info.tess._primitive_mode == TESS_PRIMITIVE_QUADS ? 1 : 2;
   if (c.hs) {
      c.ncp_in = key->ts_ncp_in; c.ncp_out = s->info.tess.tcs_vertices_out;
      ts_hs_cells(s, &c.cp_nout, &c.npc);
      if (key->ts_cp_nout) c.cp_nout = key->ts_cp_nout;
      if (key->ts_npc) c.npc = key->ts_npc;
      if (!c.ncp_in || c.ncp_in > 32 || !c.ncp_out || c.ncp_out > 32 || !key->ts_vs_nout || key->ts_vs_nout > 33) { ralloc_free(s); FAIL("hs_cs: %u input / %u output control points, %u VS record cells", c.ncp_in, c.ncp_out, key->ts_vs_nout); }
   } else {
      c.ncp_out = key->ts_hs_ncp_out; c.cp_nout = key->ts_cp_nout; c.npc = key->ts_npc;
      if (!c.ncp_out || c.ncp_out > 32 || !key->ts_nout || key->ts_nout > 32 || c.cp_nout > 33 || c.npc > 32) { ralloc_free(s); FAIL("ds_cs: %u control points of %u cells, %u patch cells, %u output cells", c.ncp_out, c.cp_nout, c.npc, key->ts_nout); }
   }
   if (key->ts_cp_sel) {   /* HSSPLIT */
      if (!c.hs || (key->ts_cp_sel != 0xffffu && key->ts_cp_sel > c.ncp_out)) { ralloc_free(s); FAIL("ts_cp_sel %u: only an hs_cs key, 1..%u (a control point) or 0xffff (the patch constants)", key->ts_cp_sel, c.ncp_out); }
      c.cp_sel = key->ts_cp_sel;
   }
   c.stride = 32 + 16 * c.npc + 16 * c.ncp_out * c.cp_nout;
   out->ts_domain = c.domain;
   out->ts_part = s->info.tess.spacing == TESS_SPACING_FRACTIONAL_ODD ? 0 : s->info.tess.spacing == TESS_SPACING_FRACTIONAL_EVEN ? 1 : 2;
   out->ts_points = s->info.tess.point_mode; out->ts_ccw = s->info.tess.ccw;
   out->ts_ncp_out = c.ncp_out; out->ts_cp_nout = c.cp_nout; out->ts_npc = c.npc; out->ts_hs_stride = c.stride;
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   if (c.hs) {         /* one group per patch: patch = group + base, (instance, patch of the instance) */
      c.patch = nir_iadd(&b, nir_channel(&b, nir_load_workgroup_id(&b), 0), gs_param(&b, AGX3C_HS_P_BASE));
      nir_def *ppi = gs_param(&b, AGX3C_HS_P_PPI);
      c.pin = nir_umod(&b, c.patch, ppi); c.inst = nir_udiv(&b, c.patch, ppi);
      c.area = nir_iadd(&b, gs_param(&b, AGX3C_HS_P_OUT), nir_imul_imm(&b, c.patch, c.stride));
   } else {            /* one thread per point; threads past the count read the last point and write the planner's spare records */
      c.t = nir_iadd(&b, nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0), gs_param(&b, AGX3C_DS_P_BASE));
      c.tc = nir_umin(&b, c.t, nir_iadd_imm(&b, gs_param(&b, AGX3C_DS_P_COUNT), -1));
      if (key->ts_ds_ib)   /* GG6T2: a thread per index (the DS before a GS): the point is the index buffer's word */
         c.tc = gs_heap_ld(&b, nir_iadd(&b, gs_param(&b, AGX3C_DS_P_IB), nir_imul_imm(&b, c.tc, 4)));
      c.patch = gs_heap_ld(&b, nir_iadd_imm(&b, nir_iadd(&b, gs_param(&b, AGX3C_DS_P_POINTS), nir_imul_imm(&b, c.tc, 16)), 8));
      c.area = nir_iadd(&b, gs_param(&b, AGX3C_DS_P_HSOUT), nir_imul_imm(&b, c.patch, c.stride));
   }
   nir_shader_intrinsics_pass(s, ts_instr, nir_metadata_none, &c);
   if (c.bad) { ralloc_free(s); FAIL("%s", err); }
   if (c.cp_sel) {   /* HSSPLIT: the constant invocation id folds the switch to one arm, the other phase's stores are gone: drop the dead code now (plain pass calls, as the TSLOOP unroll) */
      for (unsigned i = 0; i < 8; i++) {
         bool p = false;
         p |= nir_lower_vars_to_ssa(s); p |= nir_opt_copy_prop(s); p |= nir_opt_dce(s); p |= nir_opt_constant_folding(s); p |= nir_opt_algebraic(s);
         p |= nir_opt_if(s, 0); p |= nir_opt_dead_cf(s); p |= nir_opt_remove_phis(s);
         if (!p) break;
      }
   }
   s->info.stage = MESA_SHADER_COMPUTE;
   s->info.workgroup_size[0] = c.hs && !c.cp_sel ? c.ncp_out : c.cp_sel ? 1 : 64; s->info.workgroup_size[1] = 1; s->info.workgroup_size[2] = 1;
   s->info.workgroup_size_variable = false;
   if (c.hs && !c.cp_sel) s->info.shared_size = c.stride;
   nir_lower_vars_to_ssa(s);
   agx3c_lower_idiv(s);
   nir_validate_shader(s, c.hs ? "hs_cs" : "ds_cs");
   struct agx3c_cs_binding texb[AGX3C_MAX_CS_BINDINGS]; unsigned ntexb = 0;     /* TSTEX (compact_slots == 2): the front end's texture / sampler entries (cls 3..5) survive the reset */
   for (unsigned i = 0; i < out->nbindings; i++) if (out->binding[i].cls >= 3 && out->binding[i].cls <= 5) texb[ntexb++] = out->binding[i];
   out->nbindings = 0;
   out->binding[out->nbindings++] = (struct agx3c_cs_binding){1, 0, 0, 0};
   for (unsigned n = 0; 1 + n < 8 && (!ntexb || n < c.ncb) && out->nbindings < AGX3C_MAX_CS_BINDINGS; n++) out->binding[out->nbindings++] = (struct agx3c_cs_binding){2, 0, n, 1 + n};
   for (unsigned i = 0; i < ntexb && out->nbindings < AGX3C_MAX_CS_BINDINGS; i++) out->binding[out->nbindings++] = texb[i];
   rc = compile_cs_nir(s, key, out);
done:
   return rc;
}

int agx3c_compile(const void *bin, size_t len, enum agx3c_input kind, const struct agx3c_key *key, struct agx3c_result *out)
{
   int rc = 0;
   uint32_t *owned = NULL;
   const uint32_t *words = NULL;
   size_t nw = 0;
   enum agx3c_stage stage = key->stage;
   memset(out, 0, sizeof *out);
   agx3c_native_init();
   if (kind == AGX3C_INPUT_SPIRV) {
      if (len % 4 || !len) FAIL("not a SPIR-V image");
      words = bin; nw = len / 4;
      if (stage == AGX3C_STAGE_AUTO) FAIL("SPIR-V input needs the stage in the key");
   } else {
#ifdef AGX3C_WITH_DXIL
      int st = 0;
      if (agx3c_dxil_to_spirv(bin, len, key->uav_base, key->compact_slots, (int)key->io_by_semantic, &owned, &nw, &st, out->error, sizeof out->error, out, key->gg_mask)) return 1;
      words = owned;
      if (stage == AGX3C_STAGE_VS_CS && st != DXIL_SPV_STAGE_VERTEX) FAIL("AGX3C_STAGE_VS_CS needs a vertex shader (the container is stage %d)", st);
      if (stage == AGX3C_STAGE_GS_CS && st != DXIL_SPV_STAGE_GEOMETRY) FAIL("AGX3C_STAGE_GS_CS needs a geometry shader (the container is stage %d)", st);
      if (stage == AGX3C_STAGE_HS_CS && st != DXIL_SPV_STAGE_HULL) FAIL("AGX3C_STAGE_HS_CS needs a hull shader (the container is stage %d)", st);
      if (stage == AGX3C_STAGE_DS_CS && st != DXIL_SPV_STAGE_DOMAIN) FAIL("AGX3C_STAGE_DS_CS needs a domain shader (the container is stage %d)", st);
      if (stage == AGX3C_STAGE_AUTO) stage = st == DXIL_SPV_STAGE_VERTEX ? AGX3C_STAGE_VS : st == DXIL_SPV_STAGE_PIXEL ? AGX3C_STAGE_PS : st == DXIL_SPV_STAGE_COMPUTE ? AGX3C_STAGE_CS : AGX3C_STAGE_AUTO;
      if (stage == AGX3C_STAGE_AUTO) FAIL("shader stage %d is not supported", st);
#else
      FAIL("this build has no DXIL front end (AGX3C_WITH_DXIL); pass SPIR-V");
#endif
   }
   out->stage = stage;
   rc = stage == AGX3C_STAGE_HS_CS || stage == AGX3C_STAGE_DS_CS ? compile_tscs(words, nw, stage, key, out) : stage == AGX3C_STAGE_GS_CS ? compile_gscs(words, nw, key, out) : stage == AGX3C_STAGE_VS_CS ? compile_vscs(words, nw, key, out) : stage == AGX3C_STAGE_VS ? compile_vs_nir(NULL, words, nw, key, out) : stage == AGX3C_STAGE_PS ? compile_ps(words, nw, key, out) : compile_cs(words, nw, key, out);
done:
   free(owned);
   if (rc) { free(out->code); free(out->record); free(out->listing); out->code = out->record = NULL; out->listing = NULL; out->code_size = out->record_size = 0; }
   return rc;
}

void agx3c_result_free(struct agx3c_result *r) { free(r->code); free(r->record); free(r->listing); r->code = r->record = NULL; r->listing = NULL; }
