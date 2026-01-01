# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""One-property mutations of a scene description (dict form).  Used by reach.py to find out which properties are free (do not enter any blob key) and by make.py as building blocks.

A mutation is `(name, bound_or_free_hint, function)`; the function edits the dict in place and returns False when the property does not apply to this description (no depth
attachment for a depth compare, no draw ...).  Nothing here knows the builder: whether a property is free is measured (reach.py), the hint is only the expectation.
"""
import copy

CMP = ['never', 'less', 'equal', 'less_equal', 'greater', 'not_equal', 'greater_equal', 'always']


def _draws(d):
    return d.get('draws') or []


def _rasters(d):
    return list(d['raster_states'].values())


def _used_ds(d):
    return sorted({x['depth_stencil'] for x in _draws(d)})


def set_raster(**kw):
    def f(d):
        if not _draws(d):
            return False
        for rs in _rasters(d):
            rs.update(kw)
        return True
    return f


def set_viewport(**kw):
    def f(d):
        if not _draws(d):
            return False
        for rs in _rasters(d):
            rs['viewports'][0].update(kw)
        return True
    return f


def set_scissor(x, y, w, h):
    def f(d):
        if not _draws(d):
            return False
        for rs in _rasters(d):
            rs['scissors'] = [{'x': x, 'y': y, 'w': w, 'h': h}]
        return True
    return f


def set_bias(const, slope, clamp):
    def f(d):
        if not _draws(d) or (d['targets'].get('depth') is None):
            return False
        for rs in _rasters(d):
            rs['depth_bias'] = {'constant': const, 'slope': slope, 'clamp': clamp}
        return True
    return f


def set_depth_compare(cmp_):
    def f(d):
        if not _draws(d) or d['targets'].get('depth') is None:
            return False
        for n in _used_ds(d):
            d['depth_stencil_states'][n]['depth_compare'] = cmp_
        return True
    return f


def set_depth_write(v):
    def f(d):
        if not _draws(d) or d['targets'].get('depth') is None:
            return False
        for n in _used_ds(d):
            d['depth_stencil_states'][n]['depth_write'] = v
        return True
    return f


def set_stencil(**kw):
    def f(d):
        if not _draws(d) or d['targets'].get('stencil') is None:
            return False
        for n in _used_ds(d):
            for face in ('front_stencil', 'back_stencil'):
                d['depth_stencil_states'][n][face].update(kw)
        return True
    return f


def set_stencil_ref(v):
    def f(d):
        if not _draws(d) or d['targets'].get('stencil') is None:
            return False
        for x in _draws(d):
            x['stencil_ref'] = v
        return True
    return f


def set_draw(**kw):
    def f(d):
        if not _draws(d):
            return False
        for x in _draws(d):
            if x['kind'] == 'draw_indexed' and set(kw) & {'vertex_count'}:
                return False
            if x.get('indirect'):
                return False
            x.update(kw)
        return True
    return f


def set_index(**kw):
    def f(d):
        ok = False
        for x in _draws(d):
            if x['kind'] == 'draw_indexed' and x.get('index'):
                x['index'].update(kw)
                ok = True
        return ok
    return f


def set_clear_color(v):
    def f(d):
        c = d['targets'].get('color') or []
        if not c:
            return False
        for a in c:
            a['clear'] = list(v)
        return True
    return f


def set_clear_depth(v):
    def f(d):
        if d['targets'].get('depth') is None:
            return False
        d['targets']['depth']['clear'] = v
        return True
    return f


def set_clear_stencil(v):
    def f(d):
        s = d['targets'].get('stencil')
        if s is None:
            return False
        s['clear'] = v
        return True
    return f


def set_pipeline(**kw):
    def f(d):
        if not d.get('pipelines'):
            return False
        for p in d['pipelines']:
            p.update(kw)
        return True
    return f


def set_blend(**kw):
    def f(d):
        if not d.get('pipelines') or not d['pipelines'][0]['color_attachments']:
            return False
        for p in d['pipelines']:
            for c in p['color_attachments']:
                c['blend'].update(kw)
        return True
    return f


def set_write_mask(m):
    def f(d):
        if not d.get('pipelines') or not d['pipelines'][0]['color_attachments']:
            return False
        for p in d['pipelines']:
            for c in p['color_attachments']:
                c['write_mask'] = m
        return True
    return f


def set_blend_constant(v):
    def f(d):
        if not _draws(d) or not any(any(x['blend_constant']) for x in _draws(d)):
            return False
        for x in _draws(d):
            x['blend_constant'] = list(v)
        return True
    return f


def set_indirect_args(**kw):
    def f(d):
        ok = False
        for x in _draws(d):
            if x.get('indirect'):
                x['indirect']['arguments'].update(kw)
                for b in d['resources']['buffers']:
                    if b['name'] == x['indirect']['buffer']:
                        a = x['indirect']['arguments']
                        names = ['index_count', 'instance_count', 'first_index', 'base_vertex', 'base_instance'] if x['kind'] == 'draw_indexed' else ['vertex_count', 'instance_count', 'vertex_start', 'base_instance']
                        if all(n in a for n in names):
                            b['contents'] = [{'u32': [a[n] for n in names]}]
                ok = True
        return ok
    return f


def tweak_vertex_data(delta=0.03):
    """move every f32 of the first f32 vertex segment that is a position x by delta (buffer bytes change, nothing else)"""
    def f(d):
        bufs = d['resources']['buffers']
        if not bufs:
            return False
        for seg in bufs[0]['contents']:
            if 'f32' in seg and len(seg['f32']) >= 12:
                v = seg['f32']
                for i in range(0, len(v) - 11, 12):
                    v[i] = v[i] + delta if abs(v[i] + delta) < 0.95 else v[i]
                return True
        return False
    return f


def set_size(w, h):
    def f(d):
        t = d['targets']
        t['width'], t['height'] = w, h
        for c in t.get('color') or []:
            c['width'], c['height'] = w, h
            c['texture']['width'], c['texture']['height'] = w, h
            if c.get('resolve'):
                c['resolve']['width'], c['resolve']['height'] = w, h
        for k in ('depth', 'stencil'):
            if t.get(k):
                t[k]['width'], t[k]['height'] = w, h
                if t[k].get('texture'):
                    t[k]['texture']['width'], t[k]['texture']['height'] = w, h
        for rs in _rasters(d):
            rs['viewports'][0].update(w=float(w), h=float(h))
        return True
    return f


def add_draw():
    """a copy of the last draw appended (a draw count not in any captured key unless the store has it)"""
    def f(d):
        if not _draws(d):
            return False
        d['draws'].append(copy.deepcopy(d['draws'][-1]))
        return True
    return f


def drop_draw():
    def f(d):
        if len(_draws(d)) < 2:
            return False
        d['draws'].pop()
        return True
    return f


def second_draw_state(**kw):
    """the LAST draw gets its own copy of the raster state with `kw` changed (state change between draws)"""
    def f(d):
        if len(_draws(d)) < 2:
            return False
        last = d['draws'][-1]
        rs = copy.deepcopy(d['raster_states'][last['raster']])
        for k, v in kw.items():
            if k == 'depth_bias':
                rs['depth_bias'] = v
            else:
                rs[k] = v
        d['raster_states']['rs_m4'] = rs
        last['raster'] = 'rs_m4'
        return True
    return f


# (name, hint, function): hint 'free' = expected not to enter a blob key, 'bound' = expected to
MUTATIONS = [
    ('cull_back_ccw', 'free', set_raster(cull='back', front_face='ccw')),
    ('cull_front_cw', 'free', set_raster(cull='front', front_face='cw')),
    ('fill_lines', 'free', set_raster(fill='lines')),
    ('depth_clip_clamp', 'free', set_raster(depth_clip='clamp')),
    ('viewport_offset', 'free', set_viewport(x=6.0, y=10.0, w=40.0, h=36.0)),
    ('viewport_depth_range', 'free', set_viewport(znear=0.25, zfar=0.75)),
    ('scissor_aligned', 'free', set_scissor(16, 16, 32, 32)),
    ('scissor_unaligned', 'free', set_scissor(5, 9, 37, 29)),
    ('depth_bias', 'free', set_bias(2.0, 1.0, 0.0)),
    ('depth_compare_never', 'free', set_depth_compare('never')),
    ('depth_compare_less_equal', 'free', set_depth_compare('less_equal')),
    ('depth_compare_greater', 'free', set_depth_compare('greater')),
    ('depth_compare_always', 'free', set_depth_compare('always')),
    ('depth_write_off', 'free', set_depth_write(False)),
    ('stencil_compare_equal', 'free', set_stencil(compare='equal')),
    ('stencil_ops_incr', 'free', set_stencil(pass_op='increment_wrap', depth_fail_op='decrement_clamp', fail_op='invert')),
    ('stencil_masks', 'free', set_stencil(read_mask=0x0f, write_mask=0xf0)),
    ('stencil_ref_5', 'free', set_stencil_ref(5)),
    ('first_vertex_3', 'free', set_draw(first_vertex=3)),
    ('vertex_count_6', 'free', set_draw(vertex_count=6)),
    ('primitives_66', 'free', set_draw(vertex_count=99)),
    ('index_count_6', 'free', set_index(count=6)),
    ('vertex_count_3', 'free', set_draw(vertex_count=3)),
    ('instance_count_2', 'free', set_draw(instance_count=2)),
    ('base_instance_1', 'free', set_draw(base_instance=1)),
    ('base_vertex_1', 'free', set_draw(base_vertex=1)),
    ('index_first_offset', 'free', set_index(offset=2)),
    ('clear_color', 'free', set_clear_color([0.2, 0.4, 0.6, 0.8])),
    ('clear_depth', 'free', set_clear_depth(0.5)),
    ('clear_stencil', 'free', set_clear_stencil(7)),
    ('vertex_data', 'free', tweak_vertex_data()),
    ('blend_constant', 'free', set_blend_constant([0.25, 0.5, 0.75, 0.5])),
    ('indirect_instances', 'free', set_indirect_args(instance_count=2)),
    ('size_128', 'free', set_size(128, 128)),
    ('size_96x80', 'free', set_size(96, 80)),
    ('size_1920x1080', 'free', set_size(1920, 1080)),
    ('blend_alpha', 'bound', set_blend(enabled=True, src_rgb='src_alpha', dst_rgb='one_minus_src_alpha')),
    ('write_mask_rb', 'bound', set_write_mask('rb')),
    ('primitive_strip', 'bound', set_draw(primitive='triangle_strip')),
    ('primitive_lines', 'bound', set_draw(primitive='lines')),
    ('add_draw', 'bound', add_draw()),
    ('drop_draw', 'bound', drop_draw()),
    ('draw2_bias', 'free', second_draw_state(depth_bias={'constant': 3.0, 'slope': 0.0, 'clamp': 0.0})),
    ('draw2_cull', 'free', second_draw_state(cull='back')),
    ('draw2_scissor', 'free', second_draw_state(scissors=[{'x': 8, 'y': 8, 'w': 40, 'h': 40}])),
    ('draw2_fill', 'free', second_draw_state(fill='lines')),
]
BY_NAME = {n: (h, f) for n, h, f in MUTATIONS}


def apply(d, name):
    """a mutated deep copy of the description dict, or None when the property does not apply"""
    x = copy.deepcopy(d)
    return x if BY_NAME[name][1](x) else None
