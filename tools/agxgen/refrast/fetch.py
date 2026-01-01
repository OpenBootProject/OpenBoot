# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Vertex fetch for pipelines with a vertex descriptor (`vertex_layout` of a description): attribute formats -> values, per-vertex / per-instance stepping.

Value of an attribute as the shader sees it: float -> float, floatN -> tuple of N floats, halfN -> floats (float16 decoded), normalised formats -> floats, int / uint -> int, short2 -> ints,
uchar4 -> ints.  A 4-component attribute read as a wider vector in the shader gets (0, 0, 0, 1) defaults (not needed by the corpus).  Status P (Metal vertex formats).
"""
import struct

from .texture import Unsupported


def _unpack(fmt, b, o):
    if fmt == 'float':
        return struct.unpack_from('<f', b, o)[0]
    if fmt in ('float2', 'float3', 'float4'):
        n = int(fmt[-1])
        return struct.unpack_from('<%df' % n, b, o)
    if fmt in ('half2', 'half4'):
        n = int(fmt[-1])
        return struct.unpack_from('<%de' % n, b, o)
    if fmt == 'uchar4_norm':
        return tuple(x / 255.0 for x in struct.unpack_from('<4B', b, o))
    if fmt == 'char4_norm':
        return tuple(max(x / 127.0, -1.0) for x in struct.unpack_from('<4b', b, o))
    if fmt == 'ushort2_norm':
        return tuple(x / 65535.0 for x in struct.unpack_from('<2H', b, o))
    if fmt == 'short4_norm':
        return tuple(max(x / 32767.0, -1.0) for x in struct.unpack_from('<4h', b, o))
    if fmt == 'short2':
        return struct.unpack_from('<2h', b, o)
    if fmt == 'int':
        return struct.unpack_from('<i', b, o)[0]
    if fmt == 'uint':
        return struct.unpack_from('<I', b, o)[0]
    if fmt == 'uchar4':
        return struct.unpack_from('<4B', b, o)
    if fmt == 'uint1010102_norm':
        w, = struct.unpack_from('<I', b, o)
        return ((w & 1023) / 1023.0, ((w >> 10) & 1023) / 1023.0, ((w >> 20) & 1023) / 1023.0, (w >> 30) / 3.0)
    raise Unsupported('vertex_format', fmt)


def fetch(layout, buffers, vid, iid, base_instance, base_vertex_applied=True):
    """layout: scenedesc.VertexLayout; buffers: slot -> (bytes, offset); -> {attribute index: value}"""
    lay = {l.buffer: l for l in layout.layouts}
    out = {}
    for a in layout.attributes:
        l = lay[a.buffer]
        if a.buffer not in buffers or buffers[a.buffer] is None:
            raise Unsupported('vertex_buffer_unbound', 'buffer %d' % a.buffer)
        b, o = buffers[a.buffer]
        if l.step_function == 'per_vertex':
            idx = vid // l.step_rate if l.step_rate > 1 else vid
        elif l.step_function == 'per_instance':
            idx = (iid - base_instance) // l.step_rate + base_instance if l.step_rate > 1 else iid
        elif l.step_function == 'constant':
            idx = 0
        else:
            raise Unsupported('vertex_step_function', l.step_function)
        out[a.index] = _unpack(a.format, b, o + idx * l.stride + a.offset)
    return out
