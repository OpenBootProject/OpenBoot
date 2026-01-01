// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_rtc.h - runtime compilation of the shaders of a pipeline through the native compiler library (libagx3c, headers in third_party/agx3c).  Portable C (a lock, no other OS calls).
 *
 * agx_rtc_get() turns the DXIL container the runtime handed to CreateVertexShader / CreatePixelShader plus the pipeline (render-target format, input layout and the signatures of the
 * container) into the program record and the program bytes, once per (shader bytes, compile key): the result is cached for the life of the device and handed out by pointer.  A refusal is
 * a result too (reason text, never an abort): the caller falls back to the program pack or fails the pipeline creation.
 *
 * Without -DAGXUMD_WITH_AGX3C the module still builds (host tests without the compiler, the DLL variant without the library): agx_rtc_available() is 0 and every request is refused with
 * "compiler not built in".  The key derivation (agx_rtc_vs_key / agx_rtc_ps_key) is plain code and always present.
 * Thread safety: agx_rtc_get takes the cache lock for the whole call (a second thread asking for the same key waits and gets the first one's result: one compile per key).
 */
#ifndef AGXUMD_RTC_H
#define AGXUMD_RTC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Big-stack worker (INTEGRATION.md 152).  The compiler chain (dxilconv, dxil-spirv, NIR, the encoder) has frames of 20 .. 55 KB (parseDXBCIR 51 KB, compileShaderToIr 35 KB, agx_g1 builders 55 KB), so it can
 * not run on a host-application thread of unknown stack size (dwm died with 0xc00000fd in __chkstk on its own thread, run 151).  agx_bigstack_run calls fn(arg) on a fresh thread with a 16 MiB stack
 * RESERVATION (committed on demand) and waits for it; no queue, no lock is taken here (so no deadlock with a lock the job needs: the caller only blocks in the join).  Called from inside such a job it runs
 * fn inline.  Returns 0 = ran on the worker, 1 = ran inline on the caller (nested call, or the thread could not be created: counted in the stats, never a failure). */
#define AGX_BIGSTACK_BYTES (16u << 20)
int agx_bigstack_run(void (*fn)(void *), void *arg);
/* The same, but only when the calling thread has less than `need` bytes of stack left (the list execution: frames of 14 / 23 / 56 KB in series, agx_front_execute); enough room = fn runs inline,
 * return 2.  Where the stack limits are not known (not Windows or Linux) it dispatches always. */
int agx_bigstack_run_if_low(void (*fn)(void *), void *arg, size_t need);
/* stats for the logs and the tests: jobs run on a worker, inline fallbacks (thread creation failed), the largest committed stack of any job in bytes (0 = not measured on this platform) */
void agx_bigstack_stats(uint32_t *jobs, uint32_t *fallbacks, size_t *peak_used);

typedef enum agx_rtc_stage { AGX_RTC_VS = 1, AGX_RTC_PS = 2, AGX_RTC_CS = 3, AGX_RTC_VSCS = 4 /* GG6S (AGX_GG_SO): a vertex shader as a prerast compute kernel (AGX3C_STAGE_VS_CS) */,
                              AGX_RTC_GSCS = 5 /* GG6G2 (AGX_GG_GS): a geometry shader as a prerast compute kernel (AGX3C_STAGE_GS_CS, main or count) */,
                              AGX_RTC_GSK = 6 /* GG6G2 (AGX_GG_GS): an internal kernel of the GS chain (agx3c_compile_gs_internal); the shader bytes are agx_rtc_gsk_bytes */,
                              AGX_RTC_HSCS = 7 /* GG6T (AGX_GG_TESS): a hull shader as a prerast compute kernel (AGX3C_STAGE_HS_CS) */,
                              AGX_RTC_DSCS = 8 /* GG6T (AGX_GG_TESS): a domain shader as a prerast compute kernel (AGX3C_STAGE_DS_CS) */,
                              AGX_RTC_TSK = 9 /* GG6T (AGX_GG_TESS): a tessellator kernel (agx3c_compile_tess_internal, kind in AGX_RTC_X_GSK); the shader bytes are agx_rtc_gsk_bytes */ } agx_rtc_stage;

/* GG3B (AGX_GG_MRT extended): the blend state of one render target 1..7 (agx3_binding.h struct agx3_blend: D3D12_BLEND / D3D12_BLEND_OP numbers, write mask bit 0 = red; all zero = no blending, full mask) */
typedef struct agx_rtc_blend_rt { uint32_t enable, op, op_alpha, src, dst, src_alpha, dst_alpha, write_mask; } agx_rtc_blend_rt;

/* what the compile key of a stage is made of (the fields of agx3c_key that the UMD sets, in a form that needs no compiler header) */
#define AGX_RTC_MAX_MAP 8u
#define AGX_RTC_MAX_BINDINGS 16u            /* = AGX3C_MAX_CS_BINDINGS */
#define AGX_RTC_MAX_ATTR 16u       /* GG4U2 V.2 (AGX_GG_VSLOTS): vertex attributes of a table-mode program (8 without the bit) */
typedef struct agx_rtc_key {
    agx_rtc_stage stage;
    uint32_t rt_format[8];             /* pixel: agx3_rt_format values (AGX3_RTF_*) */
    uint32_t mixed_rt;                 /* GG3R R.2 (AGX_GG_MRT): AGX3_PK_MIXED_RT: targets of different formats / NULL slots (rt_format 0 between targets) / several targets of any epilogue format */
    uint32_t no_depth_out;             /* pixel (CAPTURE-G-COMPILER 19): no depth buffer or depth test off: an SV_Depth output is dropped (agx3_binding.h AGX3_PK_NO_DEPTH_OUT) */
    /* pixel: render target 0 blending (struct agx3_blend of agx3_binding.h: D3D12_BLEND / D3D12_BLEND_OP numbers, write mask bit 0 = red); all zero = no blending, full mask */
    uint32_t blend_enable, blend_op, blend_op_alpha, blend_src, blend_dst, blend_src_alpha, blend_dst_alpha, write_mask;
    uint32_t vs_base;                  /* vertex: agx3c_vs_base */
    uint32_t vs_fetch;                 /* 1: the program reads vertex attributes (an input layout), 0: SV_VertexID only */
    uint32_t nvin, vin[AGX_RTC_MAX_MAP][2];     /* NIR input location (= input register), base attribute location */
    uint32_t nvout, vout[AGX_RTC_MAX_MAP][2];   /* NIR varying slot (= output register), base varying location */
    /* general vertex mode (VARYINGS.md): vs_generic = 1 replaces vs_base / vin / vout by the lists below */
    uint32_t vs_generic;
    uint32_t vs_stride;                         /* bytes per vertex of vertex buffer slot 0 (baked into the fetch address arithmetic) */
    uint32_t ndefaulted;                        /* D.17: vertex inputs with no input-layout element: not fetched, the program reads the D3D defaults (0, 0, 0, 1); logged by the front */
    uint32_t nattr; struct { uint32_t nir_loc, offset, ncomp, fmt; } attr[AGX_RTC_MAX_ATTR];   /* attributes: NIR input location (= input register), byte offset, components fetched, fmt = enum agx3c_vfmt (0: 32-bit words) */
    uint32_t nvary; struct { uint32_t location, component; } vary[32];                    /* exported varying components in output order = the pixel stage's interpolation slot order */
    uint32_t compact_slots;            /* compute: 1 = every SRV / UAV / CBV takes the next kernel buffer slot in declaration order (agx_rtc_cs_key sets it) */
    /* P9HANG round 23: vertex buffer slot 1 (agx3c_key.vs_slot1_mask / vs_stride1 / vs_inst1): bit a of slot1_mask = attr[a] is in slot 1, fetched at (instance or vertex id) * vs_stride1 + U6/8 */
    uint32_t slot1_mask, vs_stride1, vs_inst1;
    /* GG3B (AGX_GG_MRT): blending / write mask of the targets 1..7 (entry 0 unused: target 0 is blend_* / write_mask above); all zero without the bit.  LAST on purpose: the front hashes a key with it all zero
     * over the bytes in front of it only (agx_rtc_key_hash_len), so the shader keys of package 183's pipelines stay the same */
    agx_rtc_blend_rt blend_t[8];
    uint32_t typed_fmt[24];            /* GG5SPEC T.1 (AGX_GG_UAVTEX, compute): DXGI format of the typed buffer views, t<n> = n, u<n> = 16 + n (agx3c_key.typed_fmt); all zero = package 184's key.  Hashed with the key only when set */
    /* GG4U2 V.2 (AGX_GG_VSLOTS): the vertex slot table (agx3c_key.vs_nslot / vs_slot / vs_attr[].slot).  vs_tbl = 0: the slot-0 program of 184 (everything below zero).  Hashed with the key only when set (agx_rtc_key_hash_len) */
    uint32_t vs_tbl, vs_nslot, vs_slot_stride[16], vs_slot_step[16], attr_slot[AGX_RTC_MAX_ATTR];
    uint32_t ms_flags;                 /* MSAAFIX3 (AGX_GG_MSAAFIX3, pixel) + MSCOLOR (AGX_GG_MSAA: the sample count in bits 24..27): AGX3_PK_A2C / AGX3_PK_SMASK / AGX3_PK_SMASK_OUT | mask << AGX3_PK_SMASK_SHIFT, ORed into the pipeline key's flags.  Hashed with the key only when set */
    /* GG6S (AGX_RTC_VSCS only, agx3c_key.vscs_*): record cells, index pull, the static-count stream output (vertices per primitive, strip, buffers, strides, entries).  A VSCS key is hashed whole */
    uint32_t vscs_nout, vscs_indexed, vscs_index16, vscs_so_prim, vscs_so_strip, vscs_so_nbuf, vscs_so_stride[4], vscs_nso;
    struct { uint32_t buf, cell, comp0, ncomp, off; } vscs_so[64];
    /* GEOMISC (AGX_GG_CLIPCULLU, VS / PS keys): SV_ClipDistance / SV_CullDistance components lowered to varyings (agx3c_key.vs_nclip / ps_nclip ...); LAST: hashed only when set (agx_rtc_key_hash_len) */
    uint32_t nclip, ncull, clip_loc, cull_loc;
    /* LAYERED4 (GSLAYERPS / GSLAYERHW): PS key: layer_loc = 1 + the varying location the pixel program reads SV_RenderTargetArrayIndex from (flat uint); passthrough VS key: hwlayer = 1 + the record cell whose
     * min(v, 0xffff) is the hardware layer (the last output slot); LAST: hashed only when set (agx_rtc_key_hash_len) */
    uint32_t layer_loc, hwlayer;
    /* GEO4 (AGX_GG_VPARRAY): 1 = SV_ViewportArrayIndex travels through the GS record's last cell (GSCS key), the passthrough vertex program (VS key: reads that cell, exports the raw index at user location 30 and the clamped hardware viewport select as its LAST output)
     * and the pixel program (PS key: its read of the index is the flat varying at location 30); LAST: hashed only when set (agx_rtc_key_hash_len) */
    uint32_t vpidx;
    /* GSPOINT: vscs_drop = 1 (VSDROP, VSCS key, hashed whole) drops VS_CS outputs above the record's cells; primid_loc = 1 + the flat varying location of the GS's SV_PrimitiveID (GSPRIMID: PS key,
     * passthrough VS key); LAST: hashed only when set (agx_rtc_key_hash_len) */
    uint32_t vscs_drop, primid_loc;
    uint32_t cullval_loc;              /* CULLRD (VS and PS keys): 1 + the varying location of the raw SV_CullDistance values (0 = off); set with ncull */
    uint32_t vs_points;                /* GSPOINT (POINTS, VS key): the draw is a point list, the program exports a constant 1.0f point size after position (agx3c_key.vs_points; general mode only) */
} agx_rtc_key;
/* GG6G2: the fields of an AGX_RTC_GSCS / AGX_RTC_GSK key and of the passthrough vertex key live in vin[] (a base-mode vertex map: unused by these keys), so agx_rtc_key keeps its size and every
 * other key its hash (a PTVS key is a general-mode key with nvin 0, so vin[] is free there).  GSCS: agx3c_key.gscs_count / in_topo / vs_nout / nout / rast / buf_stream[4] (SO entries in vscs_*); GSK: the kernel (AGX3C_GSK_*); PTVS: the cells of the passthrough program */
/* GG6T: HSCS / DSCS keys: agx3c_key.ts_vs_nout / ncp_in / cp_nout / npc / hs_ncp_out / nout (the GS fields' places: these keys have none) */
enum { AGX_RTC_X_TS_VS_NOUT = 0, AGX_RTC_X_TS_NCP_IN, AGX_RTC_X_TS_CP_NOUT, AGX_RTC_X_TS_NPC, AGX_RTC_X_TS_NCP_OUT, AGX_RTC_X_TS_NOUT, AGX_RTC_X_TS_DS_IB /* GG6T2: agx3c_key.ts_ds_ib */, AGX_RTC_X_TS_CP_SEL /* HSSPLIT: agx3c_key.ts_cp_sel (HSCS keys) */ };
enum { AGX_RTC_X_GS_COUNT = 0, AGX_RTC_X_GS_IN_TOPO, AGX_RTC_X_GS_VS_NOUT, AGX_RTC_X_GS_NOUT, AGX_RTC_X_GS_RAST, AGX_RTC_X_GS_BS0, AGX_RTC_X_GSK = AGX_RTC_X_GS_BS0 + 4, AGX_RTC_X_PTVS, AGX_RTC_X_GS_LAYER /* LAYERED4 GSLAYER: 1 + the GS output cell of SV_RenderTargetArrayIndex (GSCS keys) */, AGX_RTC_X_GS_PRIMID /* GSPOINT GSPRIMID: 1 + the GS output cell of SV_PrimitiveID (GSCS keys) */, AGX_RTC_X_GS_IN_CLIP /* CLIPGS: nclip | ncull << 8 of the GS INPUT signature (GSCS keys; the VS_CS key carries them in nclip / ncull) */ };
#define AGX_RTC_KX(k, i) ((k)->vin[(i) >> 1][(i) & 1])
/* the shader bytes of the bodiless keys (GSK kernels, the passthrough vertex program): a fixed marker, hashed like any shader */
extern const uint8_t agx_rtc_gsk_bytes[8];

/* MSAAFIX3: the values of agx_rtc_key.ms_flags = agx3_binding.h AGX3_PK_A2C / AGX3_PK_SMASK / AGX3_PK_SMASK_OUT / AGX3_PK_SMASK_SHIFT (agxumd_rtc.c checks them against the compiler header when it is linked) */
#define AGX_RTC_MS_A2C 0x4u
#define AGX_RTC_MS_SMASK 0x8u
#define AGX_RTC_MS_SMASK_OUT 0x10u
#define AGX_RTC_MS_SMASK_SHIFT 16u
#define AGX_RTC_MS_SAMPLES_SHIFT 24u      /* MSCOLOR: the render target's sample count (2 / 4 / 8) in bits 24..27 of ms_flags (agx3_binding.h AGX3_PK_SAMPLES_SHIFT) */

/* the number of bytes of a key that name the shader (agx_shader_key): all of it when a target > 0 has a blend state, else the bytes of package 183's key */
size_t agx_rtc_key_hash_len(const agx_rtc_key *k);

/* the pipeline facts the keys need */
typedef struct agx_rtc_pso {
    uint32_t num_rt;
    uint32_t rtv_format[8];            /* DXGI_FORMAT of every render target */
    uint32_t blend_enable, logic_enable, independent_blend, alpha_to_coverage;
    uint32_t blend_op, blend_op_alpha, blend_src, blend_dst, blend_src_alpha, blend_dst_alpha;   /* D3D12DDI_BLEND(_OP) of render target 0 */
    uint32_t write_mask;               /* 4 bits of render target 0; 0 = not given (all) */
    agx_rtc_blend_rt blend_t[8];       /* GG3B (AGX_GG_MRT): targets 1..7 (D3D12DDI numbers, write_mask 0 = not given); filled by the front only with the bit */
    uint32_t dsv_format, depth_enable; /* CAPTURE-G-COMPILER 19: the depth target and the depth test decide whether an SV_Depth output is kept */
    uint32_t typed_fmt[24];            /* PSTBUF: typed buffer formats of the pixel UAV views, u<n> = 16 + n */
    uint32_t sample_count, sample_mask;   /* MSAAFIX3: the pipeline's sample count (0 / 1 = single sample) and D3D sample mask; filled by the front only with AGX_GG_MSAAFIX3 */
} agx_rtc_pso;

/* a compiled program (immutable after agx_rtc_get returns; lives until agx_rtc_destroy) */
typedef struct agx_rtc_prog {
    uint8_t *code;   size_t code_size; /* the program bytes */
    uint8_t *record; size_t record_size;   /* the USC code record (u16 size, preamble, program at +0x80) */
    unsigned num_gprs, nouts, nvarying, ninstr, record_grows;
    unsigned blend_const;              /* pixel: the equation reads the blend constant: the pixel ESL block is the r_bl_const one and D5 + 0xba0 holds the (clamped) constant */
    unsigned blend_tile;               /* pixel: the program reads the tile colour (lldcol): the pass type of the pipeline is Translucent (BLEND.md) */
    unsigned frame_words;              /* per-thread stack frame in 32-bit words (agx3c_result.frame_words; 0 for the render stages today) */
    unsigned nbuf;                     /* highest buffer slot + 1 (vertex: slot 0 = vertex buffer, CBV bN = slot N + 1; pixel: CBV bN = slot 2 + N) */
    struct { unsigned slot, location, component, mode, cf; } varying[32];   /* pixel: interpolation slots (agx3c_result.varying) */
    unsigned has_tex, tex_loc;         /* pixel: the program samples; the template's coordinate varying (slots 1, 2) is location tex_loc */
    unsigned vs_tex;                   /* CAPIMPL2 (agx3c_result.vs_tex): the vertex program samples (U0/8 states, U2/8 samplers, the other words 4 up) */
    unsigned bl_ntex, bl_nsmp;         /* BINDLIM (agx3c_result.bl_*): the dense texture / sampler map of a graphics program; 0 = element = register */
    unsigned char bl_tex_reg[128], bl_smp_reg[16];
    unsigned tex_reg1, smp_reg1;       /* pixel (D.25): the template's sample names t<tex_reg1 - 1> / s<smp_reg1 - 1> (0 = not known) */
    /* compute (AGX_RTC_CS; COMPUTE.md section 1): record is empty, code = the kernel body */
    unsigned tgmem_bytes;
    unsigned local[3];                 /* numthreads */
    unsigned nbindings;
    struct { unsigned cls, space, reg, slot; } binding[16]; /* cls 0 = SRV (tN), 1 = UAV (uN), 2 = CBV (bN); slot = the kernel's pointer-table slot; 3 = SRV texture, 4 = UAV texture (slot = texture index), 5 = sampler (slot = sampler index) */
    unsigned const_words; uint32_t const_data[64];   /* compute (agx3c_result, section 15): the constant-data buffer of binding class 6 (local constant tables); cdisp copies it into that slot's root-constant pool */
    unsigned tex_pairs, load_sampler;      /* compute (agx3c_result): descriptor pairs AGX_CS_PAIR_*, the Load sampler element (pixel with ps_gentex too: the element the Load instructions name) */
    unsigned ustage_end;                   /* compute (agx3c_result.ustage_end, IMGSTORE.md 6): highest uniform staging word + 1; LDSHDR sizes byte 1 = ustage_end >> 3 */
    unsigned ps_img_form;                  /* pixel (PSUAVF, G7IMPLB2): agx3c_result.ps_img_form, AGX3_PSF_* of agx3_binding.h */
    unsigned ps_img;                       /* pixel (CAPIMPL5): agx3c_result.ps_img, the RW textures (binding class 4: u register -> state element) */
    unsigned ps_uav;                       /* pixel: agx3c_result.ps_uav (PSUAV: bit 0 side effects, bit 1 early-test frame, bit 2 late depth frame); its UAVs are binding class 1 */
    unsigned ps_tmask;                     /* pixel: agx3c_result.ps_tmask (MSAADEC203) */
    unsigned ms_loop;                      /* pixel, MSLOOP4: agx3c_result.ms_loop = Apple's 4x per-sample loop frame (oracle atom_s4 / scol_s4): PppFs word 6 = 3, PppOs unk_19 = 4, user +0x64d / +0x838 of g10_ms4_psatom */
    unsigned ps_depth_out;                 /* pixel: agx3c_result.ps_depth_out (CAPTURE-G-COMPILER 19: the depth frame; PunchThrough + flag_26, conservative depth 0, the coverage ESL words) */
    unsigned ps_zero_word;                 /* pixel: agx3c_result.ps_zero_word (the program has the discard frame; INTEGRATION 026: it reads no uniform for it) */
    unsigned ps_gentex;                    /* pixel: textures through the general path (agx3c_result.ps_gentex): the texture-state / sampler arrays are indexed by t / s register */
    unsigned ovr_pre;                  /* P9HANG.md round 12: the record's preamble came from an override `<hash>.ps.pre` */
    unsigned ovr_uni_n; uint32_t ovr_uni[28];   /* pixel, shader override `<hash>.ps.uni` (P9HANG.md round 4): words for U4.. of the pixel window (Apple's preloaded constants); 0 = none */
    int gs_static[4];                  /* GG6G2 (AGX_RTC_GSCS): agx3c_result.gs_static (SO primitives of one GS thread per stream, -1 = data dependent) */
    unsigned ts[8];                    /* GG6T (AGX_RTC_HSCS / DSCS): agx3c_result.ts_domain, ts_part, ts_points, ts_ccw, ts_ncp_out, ts_cp_nout, ts_npc, ts_hs_stride */
} agx_rtc_prog;

typedef void (*agx_rtc_log_fn)(void *user, const char *line);
typedef struct agx_rtc agx_rtc;

agx_rtc *agx_rtc_create(agx_rtc_log_fn log, void *log_user);   /* NULL only for out of memory */
void agx_rtc_destroy(agx_rtc *r);
/* INTEGRATION.md 013: the shader override directory ("" or NULL = off); agx_rtc_get then replaces a compiled program by <dir>/<hash>.<vs|ps|cs>.bin when that file exists */
void agx_rtc_set_override_dir(agx_rtc *r, const char *dir);
int agx_rtc_apply_override(agx_rtc *r, uint64_t hash, int stage, agx_rtc_prog *p);   /* 0 no file, 1 replaced, -1 unusable file (logged); the .bin, .gprs and .uni (pixel) files are independent */
/* P9HANG.md round 4: the words of a `.uni` file (whitespace / comma separated; 0x.. = the raw word, anything else a float), at most `max`; the count, or -1 for a token that is neither */
int agx_rtc_parse_uni(const char *text, uint32_t *words, unsigned max);
int agx_rtc_available(void);                                   /* the compiler library is linked in */
/* counters for the tests: compiles that reached the library / cache hits */
uint32_t agx_rtc_compiles(const agx_rtc *r);
uint32_t agx_rtc_hits(const agx_rtc *r);
/* SHADERCACHE (AGX_GG_SHADERCACHE, SHADERCACHE.md): results also go to / come from the on-disk cache in `dir` (agxumd_dcache.c; `fallback` when dir is not writable; cap_bytes 0 = default).  The caller
 * calls this only with the bit set: without it no file is touched.  build_id NULL = the binary's own (agx_dcache_module_id + the compiler stamp); tests pass their own.  dir NULL / "" = off.
 * 0 = on, -1 = no usable directory (off, logged).  A disk hit is not a compile (agx_rtc_compiles); it is counted by agx_rtc_disk_hits. */
int agx_rtc_set_disk_cache(agx_rtc *r, const char *dir, const char *fallback, uint64_t cap_bytes, const char *build_id);
uint32_t agx_rtc_disk_hits(const agx_rtc *r);

/* DXGI render-target format -> agx3_rt_format value, or -1 (not a format of the binding contract) */
int agx_rtc_rt_format(uint32_t dxgi_format);
/* The keys.  0, or -1 with a reason in why (a semantic the bases do not have, more varyings than a base carries, a format the contract does not list, a container without signatures ...). */
int agx_rtc_vs_key(const void *dxil, size_t len, agx_rtc_key *out, char *why, size_t whycap);
/* The same with the input layout: shaders that came through dxilconv's ConvertInDriver have no semantic names (the D3D12 DDI signature has registers only), their vertex inputs are
 * matched by input register: attribute = the element of that register (byte offset 0 / 16 / 32 of the base vertex).  lay may be NULL (register k = attribute k). */
typedef struct agx_rtc_vs_elem { uint32_t input_register, offset; } agx_rtc_vs_elem;
/* out_mask (may be NULL): the component mask of every VS output register from the DDI signature (index = register, 16 entries).  A register-named output with a 3 or 4 component mask is the base's
 * colour varying, one with 1 or 2 components the uv varying (two registers: the lower one is the colour); without a mask register 1 is the colour and register 2 the uv. */
int agx_rtc_vs_key_ex(const void *dxil, size_t len, const agx_rtc_vs_elem *lay, uint32_t nlay, const uint8_t *out_mask, agx_rtc_key *out, char *why, size_t whycap);
int agx_rtc_ps_key(const agx_rtc_pso *pso, agx_rtc_key *out, char *why, size_t whycap);
/* GG1 (GLOBALGEN 5.1 item 6): a render target with no alpha channel (BGRX8, R*, RG*, R11G11B10, R9G9B9E5, ...) reads destination alpha as 1: DEST_ALPHA (7) -> ONE (2), INV_DEST_ALPHA (8) -> ZERO (1) in the
 * colour and alpha factors of render target 0.  Applied to the pipeline's rp before agx_rtc_ps_key; returns 1 when a factor was rewritten */
int agx_rtc_pso_noalpha_blend(agx_rtc_pso *pso);
/* the key of a compute shader: stage CS, compact slots (nothing else the pipeline could change) */
void agx_rtc_cs_key(agx_rtc_key *out);

/* General vertex key (VARYINGS.md): attributes from the input layout by input register, varyings from the pixel program's interpolation slots (what it reads, in slot order), the stride of
 * the layout.  `vs_elem` carries what the base derivation needs plus the DXGI format; the first `vs_stride` rule: the layout of the captured base vertex (float4 @0, float4 @16, float2 @32) is 48, else
 * the end of the last element of slot 0.  0, or -1 with the reason (a format that is not float32, an element in another slot, more attributes than the compiler's list ...). */
typedef struct agx_rtc_attr_elem { uint32_t input_register, offset, dxgi_format, slot, per_instance, step_rate; } agx_rtc_attr_elem;
typedef struct agx_rtc_ps_slot { uint32_t slot, location, component; } agx_rtc_ps_slot;
int agx_rtc_vs_key_general(const void *dxil, size_t len, const agx_rtc_attr_elem *lay, uint32_t nlay, const agx_rtc_ps_slot *ps, uint32_t nps, uint32_t ps_has_tex, uint32_t ps_tex_loc, agx_rtc_key *out, char *why, size_t whycap);
/* GG4U2 V.2: the same with the bound strides of the 16 vertex buffer slots (NULL / 0 = the extent of the slot's elements, AGX_RTC_STRIDE_ZERO = bound with stride 0: every vertex reads element 0 = a constant slot).
 * With AGX_GG_VSLOTS set and a layout the slot-0 program cannot serve (a used slot > 0, per-instance data in slot 0, a stride 0 slot), the key is in table mode (vs_tbl) */
#define AGX_RTC_STRIDE_ZERO 0xffffffffu
int agx_rtc_vs_key_slots(const void *dxil, size_t len, const agx_rtc_attr_elem *lay, uint32_t nlay, const uint32_t *slot_stride, const agx_rtc_ps_slot *ps, uint32_t nps, uint32_t ps_has_tex, uint32_t ps_tex_loc, agx_rtc_key *out, char *why, size_t whycap);
/* GG6G2: the key of the passthrough vertex program of nout cells (R32G32B32A32 at 16 * i, stride 16 * nout) exporting the pixel program's interpolation slots (as agx_rtc_vs_key_slots) */
int agx_rtc_ptvs_key(uint32_t nout, const agx_rtc_ps_slot *ps, uint32_t nps, uint32_t ps_has_tex, uint32_t ps_tex_loc, agx_rtc_key *out, char *why, size_t whycap);
/* DXGI format -> float32 components (1..4), 0 for any other format */
uint32_t agx_rtc_float_comps(uint32_t dxgi_format);
/* DXGI format -> the compiler's vertex fetch format (enum agx3c_vfmt: 0 = 32-bit words, no conversion) with its component count and element size in bytes; -1 for a format with no fetch form */
int agx_rtc_vfmt(uint32_t dxgi_format, uint32_t *ncomp, uint32_t *bytes);

/* The compiled program of (container bytes, key): 0 and *out (owned by the cache), or -1 with the reason in why.  A refusal is not cached (the library may be called again), a success is. */
int agx_rtc_get(agx_rtc *r, const void *dxil, size_t len, uint64_t hash, const agx_rtc_key *key, const agx_rtc_prog **out, char *why, size_t whycap);

#ifdef __cplusplus
}
#endif
#endif
