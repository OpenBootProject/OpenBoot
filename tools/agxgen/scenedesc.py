#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen scene description: dataclasses, JSON Schema generator, validator, load/dump.

A scene description is what a graphics driver knows at the API level about ONE render pass (API-neutral names,
nothing about GPU byte offsets).  The dataclasses below are the single source of truth: the JSON Schema file
schema/scene.schema.json is generated from them (`python3 scenedesc.py --emit-schema`), and a test checks that the
committed file equals the generated one.  Validation is done by a small JSON-Schema validator of our own (no external
library) that reads the schema file; `load()` validates and then builds the dataclasses.

Python 3 standard library only.
"""
import dataclasses
import json
import os
import sys
import typing
from dataclasses import dataclass, field
from typing import Any, Dict, List, Literal, Optional

SCHEMA_ID = "agxgen-scene/1"
HERE = os.path.dirname(os.path.abspath(__file__))
SCHEMA_PATH = os.path.join(HERE, "schema", "scene.schema.json")

# API-neutral format names -> MTLPixelFormat enum values (public Metal values; see SCENES.md for how they were checked)
FORMATS: Dict[str, int] = {
    "r8_unorm": 10, "r16_unorm": 20, "r16_float": 25, "rg8_unorm": 30, "r32_uint": 53, "r32_float": 55,
    "rg16_unorm": 60, "rg16_float": 65, "rgba8_unorm": 70, "rgba8_unorm_srgb": 71, "rgba8_snorm": 72,
    "rgba8_uint": 73, "bgra8_unorm": 80, "rgb10a2_unorm": 90, "rg11b10_float": 92, "rgba16_unorm": 110,
    "rgba16_float": 115, "rgba32_sint": 124, "rgba32_float": 125,
    "bc1_rgba": 130, "bc3_rgba": 134, "bc4_r_unorm": 140, "bc5_rg_unorm": 142, "bc6h_rgb_ufloat": 151,
    "bc7_rgba_unorm": 152, "eac_r11_unorm": 170, "eac_rg11_unorm": 174, "eac_rgba8": 178, "etc2_rgb8": 180,
    "astc_4x4_ldr": 204, "astc_8x8_ldr": 212, "astc_8x8_hdr": 230,
    "depth16_unorm": 250, "depth32_float": 252, "stencil8": 253, "depth24_unorm_stencil8": 255,
    "depth32_float_stencil8": 260,
}
VERTEX_FORMATS = ["float", "float2", "float3", "float4", "half2", "half4", "uchar4_norm", "char4_norm",
                  "ushort2_norm", "short2", "int", "uint", "uint1010102_norm", "uchar4", "short4_norm"]
SHADER_STAGES = ["vertex", "fragment", "object", "mesh", "tile", "kernel"]
COMPARE = ["never", "less", "equal", "less_equal", "greater", "not_equal", "greater_equal", "always"]
STENCIL_OPS = ["keep", "zero", "replace", "increment_clamp", "decrement_clamp", "invert", "increment_wrap",
               "decrement_wrap"]
BLEND_FACTORS = ["zero", "one", "src_color", "one_minus_src_color", "src_alpha", "one_minus_src_alpha", "dst_color",
                 "one_minus_dst_color", "dst_alpha", "one_minus_dst_alpha", "src_alpha_saturated", "blend_color",
                 "one_minus_blend_color", "blend_alpha", "one_minus_blend_alpha", "src1_color",
                 "one_minus_src1_color", "src1_alpha", "one_minus_src1_alpha"]
BLEND_OPS = ["add", "subtract", "reverse_subtract", "min", "max"]
LOAD = ["clear", "load", "dontcare"]
STORE = ["store", "dontcare", "resolve", "store_and_resolve"]
ADDRESS = ["clamp_to_edge", "repeat", "mirror_repeat", "clamp_to_border", "mirror_clamp_to_edge", "clamp_to_zero"]
USAGE = ["shader_read", "shader_write", "render_target"]
PRIMITIVES = ["points", "lines", "line_strip", "triangles", "triangle_strip"]


def _enum(values):
    return field(metadata={"enum": list(values)})


# --------------------------------------------------------------------------------------------- provenance / setup
@dataclass(kw_only=True)
class Provenance:
    source_file: str                # e.g. tools/agxcap/obcap_render.h (in the gpu-cap3 worktree)
    source_line: int                # line of the scene's table row (or of the R2add/R3add call)
    table: str                      # which table / loop defines the scene
    run_function: str               # run_render, run_render2, run_tess, run_mesh, run_r3_geom, run_r3_tess, ...
    why: Optional[str]              # the scene's "why" text (null for corpus-1 table scenes: they have none)
    gate: Optional[str]
    table_row: Dict[str, Any]       # the preset numbers of the table row as the program logs them (for cross-checks)
    captured_pass: str              # which Metal pass this description is (the armed one)
    notes: List[str]


@dataclass(kw_only=True)
class SetupStep:
    kind: Literal["prefill_pass", "compute_pass", "acceleration_structure_build", "readback"]
    description: str
    detail: Dict[str, Any]


# --------------------------------------------------------------------------------------------- targets
@dataclass(kw_only=True)
class TextureInfo:
    name: str
    type: Literal["2d", "2d_multisample", "2d_array", "cube", "3d"]
    format: str = _enum(FORMATS)
    width: int = 0
    height: int = 0
    depth: int = 1
    array_length: int = 1
    mip_levels: int = 1
    samples: int = 1
    storage: Literal["shared", "private"] = "shared"
    usage: List[str] = _enum(USAGE)
    allow_gpu_optimized_contents: bool = True
    compression: Literal["lossless", "lossy"] = "lossless"


@dataclass(kw_only=True)
class Initial:
    kind: Literal["undefined", "prefill_pass"]   # contents of the attachment before the captured pass
    value: Optional[List[float]]                 # what the prefill pass wrote (colour rgba / [depth] / [stencil])


@dataclass(kw_only=True)
class ColorAttachment:
    index: int
    format: str = _enum(FORMATS)
    width: int = 0                  # extent of the rendered level
    height: int = 0
    samples: int = 1
    load: str = _enum(LOAD)
    store: str = _enum(STORE)
    clear: List[float] = field(default_factory=list)
    texture: Optional[TextureInfo]     # texture the pass renders to (the multisample one when samples > 1)
    resolve: Optional[TextureInfo]     # resolve target
    spare_resolve: Optional[TextureInfo] = None     # the 1x texture the harness created for the resolve and did NOT attach (storeAction Store): allocated by the driver, named by no pointer of the pass (r3_ms4_store)
    level: int = 0
    slice: int = 0
    depth_plane: int = 0
    initial: Optional[Initial]


@dataclass(kw_only=True)
class DepthAttachment:
    format: str = _enum(FORMATS)
    width: int = 0
    height: int = 0
    samples: int = 1
    load: str = _enum(LOAD)
    store: str = _enum(STORE)
    clear: float = 0.0
    texture: Optional[TextureInfo]
    initial: Optional[Initial]


@dataclass(kw_only=True)
class StencilAttachment:
    format: str = _enum(FORMATS)
    width: int = 0
    height: int = 0
    samples: int = 1
    load: str = _enum(LOAD)
    store: str = _enum(STORE)
    clear: int = 0
    texture: Optional[TextureInfo]
    initial: Optional[Initial]


@dataclass(kw_only=True)
class VisibilityBuffer:
    name: str
    size: int
    fill_byte: int


@dataclass(kw_only=True)
class Targets:
    width: int                      # render area = extent of the rendered level of the attachments
    height: int
    layers: int
    render_target_array_length: Optional[int]
    color: List[ColorAttachment]
    depth: Optional[DepthAttachment]
    stencil: Optional[StencilAttachment]
    visibility_buffer: Optional[VisibilityBuffer]


# --------------------------------------------------------------------------------------------- resources
@dataclass(kw_only=True)
class Fill:
    byte: int
    count: int


@dataclass(kw_only=True)
class Segment:
    """One run of buffer bytes.  Exactly one key is present.  Values are little endian."""
    f32: Optional[List[float]] = None
    f16: Optional[List[float]] = None       # values exactly representable as IEEE half
    u32: Optional[List[int]] = None
    u16: Optional[List[int]] = None
    u8: Optional[List[int]] = None
    i32: Optional[List[int]] = None
    i16: Optional[List[int]] = None
    i8: Optional[List[int]] = None
    zero: Optional[int] = None              # n zero bytes
    fill: Optional[Fill] = None             # count bytes of one value


@dataclass(kw_only=True)
class Buffer:
    name: str
    size: int
    storage: Literal["shared", "private"]
    contents: List[Segment]                 # concatenated; the sum of the segment sizes equals size
    note: Optional[str] = None


@dataclass(kw_only=True)
class TexContents:
    generator: str                          # a rule named in SCENES.md / the description text
    params: Dict[str, Any]
    description: str                        # the rule stated precisely


@dataclass(kw_only=True)
class Texture:
    name: str
    type: Literal["2d", "2d_array", "3d", "cube"]
    format: str = _enum(FORMATS)
    width: int = 0
    height: int = 0
    depth: int = 1
    array_length: int = 1
    mip_levels: int = 1
    usage: List[str] = _enum(USAGE)
    storage: Literal["shared", "private"] = "shared"
    contents: Optional[TexContents]


@dataclass(kw_only=True)
class Sampler:
    name: str
    min_filter: Literal["nearest", "linear"]
    mag_filter: Literal["nearest", "linear"]
    mip_filter: Literal["none", "nearest", "linear"]
    address_s: str = _enum(ADDRESS)
    address_t: str = _enum(ADDRESS)
    address_r: str = _enum(ADDRESS)
    max_anisotropy: int = 1
    lod_min_clamp: float = 0.0
    lod_max_clamp: float = 0.0
    compare: str = _enum(COMPARE)
    border_color: Literal["transparent_black", "opaque_black", "opaque_white"] = "transparent_black"
    normalized_coordinates: bool = True


@dataclass(kw_only=True)
class AccelStruct:
    name: str
    description: str
    geometry: Dict[str, Any]
    size: Optional[int]
    unknown: bool
    note: Optional[str] = None


@dataclass(kw_only=True)
class Resources:
    buffers: List[Buffer]
    textures: List[Texture]
    samplers: List[Sampler]
    acceleration_structures: List[AccelStruct]


@dataclass(kw_only=True)
class Shader:
    stage: str = _enum(SHADER_STAGES)
    entry: str = ""
    source: str = ""                        # MSL text of the function (library) as written in the .h
    prelude: str = ""                       # text the program prepended to `source` before compiling
    language_version: Literal["default", "3.0"] = "default"
    fast_math: bool = True


# --------------------------------------------------------------------------------------------- state objects
@dataclass(kw_only=True)
class Viewport:
    x: float
    y: float
    w: float
    h: float
    znear: float
    zfar: float


@dataclass(kw_only=True)
class Rect:
    x: int
    y: int
    w: int
    h: int


@dataclass(kw_only=True)
class DepthBias:
    constant: float
    slope: float
    clamp: float


@dataclass(kw_only=True)
class RasterState:
    viewports: List[Viewport]
    scissors: Optional[List[Rect]]          # null = not set (Metal default: the whole render target)
    cull: Literal["none", "front", "back"]
    front_face: Literal["cw", "ccw"]
    fill: Literal["fill", "lines"]
    depth_clip: Literal["clip", "clamp"]
    depth_bias: Optional[DepthBias]         # null = not set (zero)
    rasterization_enabled: bool


@dataclass(kw_only=True)
class StencilFace:
    compare: str = _enum(COMPARE)
    fail_op: str = _enum(STENCIL_OPS)
    depth_fail_op: str = _enum(STENCIL_OPS)
    pass_op: str = _enum(STENCIL_OPS)
    read_mask: int = 0
    write_mask: int = 0


@dataclass(kw_only=True)
class DepthStencilState:
    depth_compare: str = _enum(COMPARE)
    depth_write: bool = False
    front_stencil: Optional[StencilFace]
    back_stencil: Optional[StencilFace]


# --------------------------------------------------------------------------------------------- pipelines
@dataclass(kw_only=True)
class Blend:
    enabled: bool
    rgb_op: str = _enum(BLEND_OPS)
    alpha_op: str = _enum(BLEND_OPS)
    src_rgb: str = _enum(BLEND_FACTORS)
    dst_rgb: str = _enum(BLEND_FACTORS)
    src_alpha: str = _enum(BLEND_FACTORS)
    dst_alpha: str = _enum(BLEND_FACTORS)


@dataclass(kw_only=True)
class PipelineColor:
    index: int
    format: str = _enum(FORMATS)
    blend: Optional[Blend]
    write_mask: str = ""                    # subset of "rgba" in that order, e.g. "rgba", "ra", ""


@dataclass(kw_only=True)
class VertexAttribute:
    index: int
    format: str = _enum(VERTEX_FORMATS)
    offset: int = 0
    buffer: int = 0


@dataclass(kw_only=True)
class VertexBufferLayout:
    buffer: int
    stride: int
    step_function: Literal["per_vertex", "per_instance", "per_patch", "per_patch_control_point", "constant"]
    step_rate: int


@dataclass(kw_only=True)
class VertexLayout:
    attributes: List[VertexAttribute]
    layouts: List[VertexBufferLayout]


@dataclass(kw_only=True)
class Tessellation:
    patch_type: Literal["triangle", "quad"]
    control_points: int
    partition: Literal["pow2", "integer", "fractional_odd", "fractional_even"]
    max_factor: int
    factor_step_function: Literal["constant", "per_patch", "per_instance", "per_patch_and_per_instance"]
    output_winding: Literal["cw", "ccw"]
    control_point_index_type: Literal["none", "uint16", "uint32"]


@dataclass(kw_only=True)
class MeshParams:
    object_function: Optional[str]
    mesh_function: str
    max_vertices: int
    max_primitives: int
    topology: Literal["point", "line", "triangle"]
    payload: Optional[Dict[str, Any]]


@dataclass(kw_only=True)
class Pipeline:
    name: str
    kind: Literal["render", "mesh", "tile"]
    vs: Optional[str]                       # vertex function name (null for mesh and tile pipelines)
    fs: Optional[str]                       # fragment function name (null for depth-only)
    tile_function: Optional[str]
    vertex_layout: Optional[VertexLayout]   # null: the shader reads buffers directly
    color_attachments: List[PipelineColor]
    depth_format: Optional[str]
    stencil_format: Optional[str]
    sample_count: int
    alpha_to_coverage: bool
    input_primitive_topology: Literal["unspecified", "point", "line", "triangle"]
    tessellation: Optional[Tessellation]
    mesh: Optional[MeshParams]
    threadgroup_size_matches_tile_size: Optional[bool]


# --------------------------------------------------------------------------------------------- draws
@dataclass(kw_only=True)
class Binding:
    stage: Literal["vertex", "fragment", "object", "mesh", "tile"]
    kind: Literal["buffer", "bytes", "texture", "sampler", "acceleration_structure"]
    slot: int
    resource: Optional[str]                 # buffer / texture / sampler / acceleration structure name; null = bound nil
    offset: Optional[int]                   # buffers: byte offset
    data: Optional[Segment]                 # kind "bytes": inline constant data
    unknown: Optional[bool] = None
    note: Optional[str] = None


@dataclass(kw_only=True)
class Index:
    type: Literal["u16", "u32"]
    buffer: str
    offset: int
    count: Optional[int]                    # null with an indirect draw (the count is in the argument buffer)
    primitive_restart: bool


@dataclass(kw_only=True)
class Indirect:
    buffer: str
    offset: int
    arguments: Dict[str, Any]               # the argument record as the buffer contents define it


@dataclass(kw_only=True)
class Visibility:
    mode: Literal["boolean", "counting"]
    offset: int


@dataclass(kw_only=True)
class PatchDraw:
    control_points: int
    patch_start: int
    patch_count: int
    patch_index_buffer: Optional[str]
    instance_count: int
    base_instance: int
    tess_factor_buffer: str
    tess_factor_offset: int
    tess_factor_instance_stride: int


@dataclass(kw_only=True)
class MeshDraw:
    threadgroups_per_grid: List[int]
    threads_per_object_threadgroup: List[int]
    threads_per_mesh_threadgroup: List[int]


@dataclass(kw_only=True)
class TileDispatch:
    threads_per_tile: List[int]


@dataclass(kw_only=True)
class Draw:
    kind: Literal["draw", "draw_indexed", "draw_patches", "draw_mesh", "dispatch_tile"]
    pipeline: str
    raster: str
    depth_stencil: str
    stencil_ref: int
    blend_constant: List[float]
    primitive: Optional[Literal["points", "lines", "line_strip", "triangles", "triangle_strip"]]
    vertex_count: Optional[int]             # null with an indirect draw and for non-vertex draw kinds
    first_vertex: int
    instance_count: Optional[int]
    base_instance: int
    base_vertex: int
    index: Optional[Index]
    indirect: Optional[Indirect]
    visibility: Optional[Visibility]
    bindings: List[Binding]
    patches: Optional[PatchDraw] = None
    mesh_draw: Optional[MeshDraw] = None
    tile_dispatch: Optional[TileDispatch] = None
    note: Optional[str] = None


@dataclass(kw_only=True)
class SceneDesc:
    schema: Literal["agxgen-scene/1"]
    name: str
    provenance: Provenance
    # the order in which the scene program creates its API objects (source order of the Metal program, the open-questions list Q13 B): the vertex / index / indirect MTLBuffers ("buffers"), the render-target
    # textures ("targets"), the render pipeline state(s) ("pipelines") and the command queue ("queue").  It decides where the device small-allocation heap puts the buffer data (builder: inline at
    # CONST+0 when the buffers are created first, else after the driver's 0x2d00 record and 8 KiB table)
    creation_order: List[str] = field(metadata={"enum": ["buffers", "targets", "pipelines", "queue"]})
    setup: List[SetupStep]
    targets: Targets
    resources: Resources
    shaders: Dict[str, Shader]
    raster_states: Dict[str, RasterState]
    depth_stencil_states: Dict[str, DepthStencilState]
    pipelines: List[Pipeline]
    draws: List[Draw]
    after_pass: List[SetupStep]
    notes: List[str]


# =============================================================================================== schema generation
def _is_dc(tp):
    return dataclasses.is_dataclass(tp) and isinstance(tp, type)


def _schema_of(tp, defs, fmeta=None):
    origin = typing.get_origin(tp)
    args = typing.get_args(tp)
    if origin is typing.Union:
        non_none = [a for a in args if a is not type(None)]
        sub = [_schema_of(a, defs, fmeta) for a in non_none]
        one = sub[0] if len(sub) == 1 else {"anyOf": sub}
        return {"anyOf": [one, {"type": "null"}]}
    if origin is list:
        return {"type": "array", "items": _schema_of(args[0], defs)}
    if origin is dict:
        return {"type": "object", "additionalProperties": _schema_of(args[1], defs)}
    if origin is Literal:
        return {"enum": list(args)}
    if tp is Any:
        return {}
    if tp is str:
        d = {"type": "string"}
        if fmeta and "enum" in fmeta:
            d["enum"] = fmeta["enum"]
        return d
    if tp is bool:
        return {"type": "boolean"}
    if tp is int:
        return {"type": "integer"}
    if tp is float:
        return {"type": "number"}
    if _is_dc(tp):
        defs_name = tp.__name__
        if defs_name not in defs:
            defs[defs_name] = None          # placeholder against recursion
            defs[defs_name] = _dc_schema(tp, defs)
        return {"$ref": "#/$defs/" + defs_name}
    raise TypeError("unsupported type %r" % (tp,))


def _dc_schema(cls, defs):
    hints = typing.get_type_hints(cls)
    props, req = {}, []
    for f in dataclasses.fields(cls):
        tp = hints[f.name]
        s = _schema_of(tp, defs, f.metadata)
        # a field whose type is a str with enum metadata inside an Optional is not used; keep simple
        props[f.name] = s
        has_default = f.default is not dataclasses.MISSING or f.default_factory is not dataclasses.MISSING
        # fields declared with a placeholder default (via _enum metadata or 0/'' defaults) are still required in JSON,
        # only fields whose default is None (omit-when-None) are optional
        if not (f.default is None):
            req.append(f.name)
    d = {"type": "object", "properties": props, "required": req, "additionalProperties": False}
    if cls is Segment:
        d["minProperties"] = 1
        d["maxProperties"] = 1
    doc = (cls.__doc__ or "").strip()
    if doc and not doc.startswith(cls.__name__ + "("):
        d["description"] = doc.split("\n")[0]
    return d


def generate_schema():
    defs = {}
    root = _schema_of(SceneDesc, defs)
    ref = root["$ref"].split("/")[-1]
    out = {"$schema": "https://json-schema.org/draft/2020-12/schema", "$id": "agxgen-scene.schema.json",
           "title": "agxgen scene description (one render pass)", "$ref": root["$ref"], "$defs": dict(sorted(defs.items()))}
    return out


# =============================================================================================== validator
class ValidationError(Exception):
    pass


def _type_ok(t, v):
    if t == "object":
        return isinstance(v, dict)
    if t == "array":
        return isinstance(v, list)
    if t == "string":
        return isinstance(v, str)
    if t == "boolean":
        return isinstance(v, bool)
    if t == "integer":
        return isinstance(v, int) and not isinstance(v, bool)
    if t == "number":
        return isinstance(v, (int, float)) and not isinstance(v, bool)
    if t == "null":
        return v is None
    raise ValueError(t)


def _check(schema, v, root, path, errs):
    if "$ref" in schema:
        node = root
        for part in schema["$ref"][2:].split("/"):
            node = node[part]
        _check(node, v, root, path, errs)
        return
    if "anyOf" in schema:
        for s in schema["anyOf"]:
            e2 = []
            _check(s, v, root, path, e2)
            if not e2:
                break
        else:
            errs.append("%s: matches none of anyOf (%r)" % (path, _short(v)))
        return
    if "type" in schema and not _type_ok(schema["type"], v):
        errs.append("%s: expected %s, got %s" % (path, schema["type"], type(v).__name__))
        return
    if "enum" in schema and v not in schema["enum"]:
        errs.append("%s: %r not in enum %s" % (path, _short(v), schema["enum"][:12]))
    if "const" in schema and v != schema["const"]:
        errs.append("%s: %r != const" % (path, v))
    if isinstance(v, dict):
        props = schema.get("properties")
        for k in schema.get("required", []):
            if k not in v:
                errs.append("%s: missing required key %r" % (path, k))
        if "minProperties" in schema and len(v) < schema["minProperties"]:
            errs.append("%s: fewer than %d properties" % (path, schema["minProperties"]))
        if "maxProperties" in schema and len(v) > schema["maxProperties"]:
            errs.append("%s: more than %d properties" % (path, schema["maxProperties"]))
        addl = schema.get("additionalProperties", True)
        for k, x in v.items():
            if props is not None and k in props:
                _check(props[k], x, root, path + "." + k, errs)
            elif addl is False:
                errs.append("%s: unexpected key %r" % (path, k))
            elif isinstance(addl, dict):
                _check(addl, x, root, path + "." + k, errs)
    elif isinstance(v, list):
        if "items" in schema:
            for i, x in enumerate(v):
                _check(schema["items"], x, root, "%s[%d]" % (path, i), errs)


def _short(v):
    s = repr(v)
    return s if len(s) < 60 else s[:57] + "..."


_SCHEMA_CACHE = None


def load_schema(path=SCHEMA_PATH):
    global _SCHEMA_CACHE
    if path == SCHEMA_PATH and _SCHEMA_CACHE is not None:
        return _SCHEMA_CACHE
    with open(path) as f:
        s = json.load(f)
    if path == SCHEMA_PATH:
        _SCHEMA_CACHE = s
    return s


def validate(data, schema=None):
    """Return a list of error strings (empty = valid)."""
    schema = schema or load_schema()
    errs = []
    _check(schema, data, schema, "$", errs)
    return errs


# =============================================================================================== dataclass <-> dict
def _from(tp, v):
    origin = typing.get_origin(tp)
    args = typing.get_args(tp)
    if origin is typing.Union:
        if v is None:
            return None
        non_none = [a for a in args if a is not type(None)]
        return _from(non_none[0], v)
    if origin is list:
        return [_from(args[0], x) for x in v]
    if origin is dict:
        return {k: _from(args[1], x) for k, x in v.items()}
    if _is_dc(tp):
        hints = typing.get_type_hints(tp)
        kw = {}
        for f in dataclasses.fields(tp):
            if f.name in v:
                kw[f.name] = _from(hints[f.name], v[f.name])
        return tp(**kw)
    return v


def _to(obj):
    if _is_dc(type(obj)):
        d = {}
        for f in dataclasses.fields(obj):
            x = getattr(obj, f.name)
            if f.default is None and x is None:
                continue                      # optional (omit-when-None) field
            d[f.name] = _to(x)
        return d
    if isinstance(obj, list):
        return [_to(x) for x in obj]
    if isinstance(obj, dict):
        return {k: _to(x) for k, x in obj.items()}
    return obj


def from_dict(data, check=True):
    if check:
        errs = validate(data)
        if errs:
            raise ValidationError("%d schema errors, first: %s" % (len(errs), "; ".join(errs[:5])))
    return _from(SceneDesc, data)


def to_dict(desc):
    return _to(desc)


def load(path):
    """Read, validate against the schema, and build a SceneDesc."""
    with open(path) as f:
        data = json.load(f)
    return from_dict(data)


def dumps(data, indent=1):
    """Deterministic JSON: objects one key per line, arrays of scalars on one line."""
    out = []

    def scalar_list(x):
        return all(not isinstance(i, (list, dict)) for i in x)

    def enc(x, lvl):
        pad = " " * (indent * (lvl + 1))
        pad0 = " " * (indent * lvl)
        if isinstance(x, dict):
            if not x:
                return "{}"
            parts = [pad + json.dumps(k) + ": " + enc(v, lvl + 1) for k, v in x.items()]
            return "{\n" + ",\n".join(parts) + "\n" + pad0 + "}"
        if isinstance(x, list):
            if not x:
                return "[]"
            if scalar_list(x):
                return "[" + ", ".join(json.dumps(i) for i in x) + "]"
            parts = [pad + enc(v, lvl + 1) for v in x]
            return "[\n" + ",\n".join(parts) + "\n" + pad0 + "]"
        return json.dumps(x)

    return enc(data, 0) + "\n"


def dump(desc, path):
    data = to_dict(desc) if _is_dc(type(desc)) else desc
    with open(path, "w") as f:
        f.write(dumps(data))


def segment_bytes(seg):
    """Bytes of one Segment (dataclass or dict)."""
    import struct
    d = _to(seg) if _is_dc(type(seg)) else seg
    fmt = {"f32": "<%df", "f16": "<%de", "u32": "<%dI", "u16": "<%dH", "u8": "<%dB", "i32": "<%di", "i16": "<%dh",
           "i8": "<%db"}
    for k, f in fmt.items():
        if k in d:
            return struct.pack(f % len(d[k]), *d[k])
    if "zero" in d:
        return bytes(d["zero"])
    if "fill" in d:
        return bytes([d["fill"]["byte"]]) * d["fill"]["count"]
    raise ValueError("empty segment")


def buffer_bytes(buf):
    d = _to(buf) if _is_dc(type(buf)) else buf
    return b"".join(segment_bytes(s) for s in d["contents"])


if __name__ == "__main__":
    if "--emit-schema" in sys.argv:
        os.makedirs(os.path.dirname(SCHEMA_PATH), exist_ok=True)
        with open(SCHEMA_PATH, "w") as f:
            f.write(json.dumps(generate_schema(), indent=1, sort_keys=False) + "\n")
        print("wrote", SCHEMA_PATH)
    elif len(sys.argv) > 1:
        for p in sys.argv[1:]:
            d = load(p)
            print(p, "ok:", d.name)
    else:
        print(__doc__)
