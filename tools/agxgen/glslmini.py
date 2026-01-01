#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""glslmini: a tiny evaluator of the GLSL fragment subset the s1 sets use, so that the expected picture of a set is computed from the SAME source text the compiler compiles.

The reference rasteriser (refrast) is the independent oracle for geometry, interpolation and the framebuffer; this module only supplies the per-fragment colour function.
Subset: `#version`, `precision`, `layout(...)` qualifiers (ignored), `in` / `out` declarations of float / int / vecN, one `void main()`, statements: declaration with
initialiser, assignment (= += -= *= /=, with swizzle targets), `if` / `else`, `for (int i = a; i < b; i++)` (also <=, >, >=, i += k, i--), blocks, `return;`.
Expressions: + - * / unary -, comparisons, && || !, ?:, constructors float / int / vec2 / vec3 / vec4, swizzles (xyzw rgba stpq), calls abs min max clamp mix sqrt floor fract dot
sign step.  Arithmetic is done in Python doubles and rounded to float32 after every operation (the compiler's arithmetic is float32; fast-math is ignored, as in refrast).
Anything else raises `Unsupported` (no silent fallback).

    ev = Program(source)             # parses; ev.inputs = {name: size}, ev.outputs = {name: size}
    ev.run({'col': (r, g, b, a)})    # -> {'c': (r, g, b, a)}
"""
import re

import struct


def f32(x):
    """round a Python float to float32 (overflow -> inf, nan stays nan)"""
    try:
        return struct.unpack('<f', struct.pack('<f', x))[0]
    except OverflowError:
        return float('inf') if x > 0 else float('-inf')


class Unsupported(Exception):
    pass


class V(tuple):
    """a float vector (2..4)"""
    __slots__ = ()


TOKEN = re.compile(r'\s*(?:(0[xX][0-9a-fA-F]+[uU]?|\d+\.\d*(?:[eE][-+]?\d+)?[fF]?|\.\d+(?:[eE][-+]?\d+)?[fF]?|\d+[eE][-+]?\d+[fF]?|\d+[uU]?)|([A-Za-z_]\w*)|(\+\+|--|\+=|-=|\*=|/=|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%&|^~<>=!?:;,.(){}\[\]]))')
TYPES = ('float', 'int', 'uint', 'bool', 'vec2', 'vec3', 'vec4')
MARGIN = 2.0 ** -12        # float compares closer than this (relative to max(1, |a|, |b|)) are not required of the hardware (s2: edge class)
FEATURES = ('discard', 'texture', 'uniform', 'vertex')
SIZE = {'float': 1, 'int': 1, 'uint': 1, 'bool': 1, 'vec2': 2, 'vec3': 3, 'vec4': 4}
SW = {'x': 0, 'y': 1, 'z': 2, 'w': 3, 'r': 0, 'g': 1, 'b': 2, 'a': 3, 's': 0, 't': 1, 'p': 2, 'q': 3}
MAX_STEPS = 100000


def tokens(src):
    src = re.sub(r'//[^\n]*', '', src)
    src = re.sub(r'/\*.*?\*/', '', src, flags=re.S)
    lines = [l for l in src.split('\n') if not l.lstrip().startswith('#')]
    src = '\n'.join(lines)
    out, pos = [], 0
    while pos < len(src):
        if not src[pos:].strip():
            break
        m = TOKEN.match(src, pos)
        if not m:
            raise Unsupported('cannot tokenize at: %r' % src[pos:pos + 20])
        pos = m.end()
        if m.group(1) is not None:
            t = m.group(1)
            if t[:2] in ('0x', '0X'):
                out.append(('num', int(t.rstrip('uU'), 16)))
            else:
                isf = any(c in t for c in '.eEfF')
                out.append(('num', float(t.rstrip('fF')) if isf else int(t.rstrip('uU'))))
        elif m.group(2) is not None:
            out.append(('id', m.group(2)))
        else:
            out.append(('op', m.group(3)))
    return out


class Parser(object):
    def __init__(self, toks, features=()):
        self.t, self.i = toks, 0
        self.features = tuple(features)
        self.uniforms, self.samplers, self.locations = {}, [], {}
        self.buffers = {}                 # instance name -> (field name, components): `readonly buffer B { vec4 data[]; } inst;` ('vertex' feature: the vertex buffer tail)

    def peek(self, k=0):
        return self.t[self.i + k] if self.i + k < len(self.t) else ('eof', None)

    def next(self):
        x = self.peek()
        self.i += 1
        return x

    def accept(self, kind, val=None):
        k, v = self.peek()
        if k == kind and (val is None or v == val):
            self.i += 1
            return True
        return False

    def expect(self, kind, val=None):
        k, v = self.peek()
        if k != kind or (val is not None and v != val):
            raise Unsupported('expected %s %r, found %s %r (token %d)' % (kind, val, k, v, self.i))
        self.i += 1
        return v

    # ---- declarations
    def program(self):
        inputs, outputs, main = {}, {}, None
        while self.peek()[0] != 'eof':
            if self.accept('id', 'precision'):
                while not self.accept('op', ';'):
                    self.next()
                continue
            loc = None
            if self.peek() == ('id', 'layout'):
                self.next()
                self.expect('op', '(')
                depth = 1
                prev = []
                while depth:
                    k, v = self.next()
                    depth += (v == '(') - (v == ')')
                    prev.append((k, v))
                    if len(prev) >= 3 and prev[-3] == ('id', 'location') and prev[-2] == ('op', '=') and prev[-1][0] == 'num':
                        loc = prev[-1][1]
            if self.peek()[1] in ('readonly', 'buffer'):
                if 'vertex' not in self.features:
                    raise Unsupported('storage buffer outside the vertex feature')
                self.accept('id', 'readonly')
                self.expect('id', 'buffer')
                self.expect('id')
                self.expect('op', '{')
                ty = self.expect('id')
                field = self.expect('id')
                self.expect('op', '[')
                self.expect('op', ']')
                self.expect('op', ';')
                self.expect('op', '}')
                inst = self.expect('id')
                self.expect('op', ';')
                if ty not in SIZE or SIZE[ty] < 2:
                    raise Unsupported('buffer element type %s' % ty)
                self.buffers[inst] = (field, SIZE[ty])
                continue
            if self.peek()[1] in ('in', 'out', 'smooth', 'flat', 'noperspective', 'uniform'):
                q = self.next()[1]
                if q in ('smooth', 'flat', 'noperspective'):
                    q = self.expect('id')
                if q == 'uniform':
                    if 'uniform' not in self.features and 'texture' not in self.features:
                        raise Unsupported('uniform (Q24.2: no captured fragment shader reads a buffer)')
                    ty = self.expect('id')
                    name = self.expect('id')
                    self.expect('op', ';')
                    if ty == 'sampler2D':
                        if 'texture' not in self.features:
                            raise Unsupported('sampler2D without the texture feature')
                        self.samplers.append(name)
                    elif ty in SIZE and 'uniform' in self.features:
                        self.uniforms[name] = SIZE[ty]
                    else:
                        raise Unsupported('uniform of type %s' % ty)
                    continue
                ty = self.expect('id')
                if ty not in SIZE:
                    raise Unsupported('type %s' % ty)
                name = self.expect('id')
                self.expect('op', ';')
                (inputs if q == 'in' else outputs)[name] = SIZE[ty]
                if loc is not None and q == 'out':
                    self.locations[name] = loc
                continue
            self.expect('id', 'void')
            name = self.expect('id')
            self.expect('op', '(')
            self.accept('id', 'void')
            self.expect('op', ')')
            body = self.block()
            if name != 'main' or main is not None:
                raise Unsupported('only one function, main()')
            main = body
        if main is None:
            raise Unsupported('no main()')
        return inputs, outputs, main

    # ---- statements
    def block(self):
        self.expect('op', '{')
        out = []
        while not self.accept('op', '}'):
            out.append(self.stmt())
        return ('block', out)

    def stmt(self):
        k, v = self.peek()
        if (k, v) == ('op', '{'):
            return self.block()
        if (k, v) == ('id', 'if'):
            self.next()
            self.expect('op', '(')
            c = self.expr()
            self.expect('op', ')')
            a = self.stmt()
            b = self.stmt() if self.accept('id', 'else') else None
            return ('if', c, a, b)
        if (k, v) == ('id', 'for'):
            self.next()
            self.expect('op', '(')
            init = self.stmt()
            cond = self.expr()
            self.expect('op', ';')
            step = self.simple()
            self.expect('op', ')')
            return ('for', init, cond, step, self.stmt())
        if (k, v) == ('id', 'return'):
            self.next()
            self.expect('op', ';')
            return ('return',)
        if k == 'id' and v == 'discard':
            if 'discard' not in self.features:
                raise Unsupported('discard is blocked: E21.1 (the coverage word is written by copy 612 with a U destination)')
            self.next()
            self.expect('op', ';')
            return ('discard',)
        if k == 'id' and v in ('while', 'do', 'switch', 'break', 'continue'):
            raise Unsupported('statement %s' % v)
        if k == 'id' and v in TYPES:
            ty = self.next()[1]
            name = self.expect('id')
            init = None
            if self.accept('op', '='):
                init = self.expr()
            self.expect('op', ';')
            return ('decl', ty, name, init)
        s = self.simple()
        self.expect('op', ';')
        return s

    def simple(self):
        """assignment / increment without the trailing ';'"""
        if self.peek()[0] == 'id' and self.peek(1) in (('op', '++'), ('op', '--')):
            name = self.next()[1]
            op = self.next()[1]
            return ('assign', ('var', name, None), '+=' if op == '++' else '-=', ('num', 1))
        if self.peek()[0] == 'id' and self.peek()[1] in TYPES:             # for-init: int i = 0
            ty = self.next()[1]
            name = self.expect('id')
            self.expect('op', '=')
            return ('decl', ty, name, self.expr())
        tgt = self.postfix()
        if tgt[0] != 'var':
            raise Unsupported('assignment target %r' % (tgt,))
        op = self.next()
        if op[0] != 'op' or op[1] not in ('=', '+=', '-=', '*=', '/='):
            raise Unsupported('assignment operator %r' % (op,))
        return ('assign', tgt, op[1], self.expr())

    # ---- expressions (precedence climbing)
    def expr(self):
        c = self.binary(0)
        if self.accept('op', '?'):
            a = self.expr()
            self.expect('op', ':')
            b = self.expr()
            return ('cond', c, a, b)
        return c

    LEVELS = [('||',), ('&&',), ('|',), ('^',), ('&',), ('==', '!='), ('<', '>', '<=', '>='), ('<<', '>>'), ('+', '-'), ('*', '/', '%')]

    def binary(self, lvl):
        if lvl == len(self.LEVELS):
            return self.unary()
        a = self.binary(lvl + 1)
        while self.peek()[0] == 'op' and self.peek()[1] in self.LEVELS[lvl]:
            op = self.next()[1]
            b = self.binary(lvl + 1)
            a = ('bin', op, a, b)
        return a

    def unary(self):
        if self.accept('op', '-'):
            return ('neg', self.unary())
        if self.accept('op', '+'):
            return self.unary()
        if self.accept('op', '!'):
            return ('not', self.unary())
        return self.postfix()

    def postfix(self):
        k, v = self.next()
        if k == 'num':
            e = ('num', v)
        elif (k, v) == ('op', '('):
            e = self.expr()
            self.expect('op', ')')
        elif k == 'id':
            if self.accept('op', '('):
                args = []
                if not self.accept('op', ')'):
                    while True:
                        args.append(self.expr())
                        if self.accept('op', ')'):
                            break
                        self.expect('op', ',')
                e = ('call', v, args)
            elif v in self.buffers and self.peek() == ('op', '.'):
                self.next()
                fld = self.expect('id')
                if fld != self.buffers[v][0]:
                    raise Unsupported('buffer field %s' % fld)
                self.expect('op', '[')
                idx = self.expr()
                self.expect('op', ']')
                e = ('buf', v, idx)
            else:
                e = ('var', v, None)
        else:
            raise Unsupported('unexpected %s %r' % (k, v))
        while self.accept('op', '.'):
            sw = self.expect('id')
            if not sw or len(sw) > 4 or not any(all(ch in grp for ch in sw) for grp in ('xyzw', 'rgba', 'stpq')):
                raise Unsupported('swizzle .%s' % sw)
            if e[0] == 'var' and e[2] is None:
                e = ('var', e[1], sw)
            else:
                e = ('swz', e, sw)
        return e


def _bin(op, a, b):
    if op in ('&&', '||'):
        return bool(a and b) if op == '&&' else bool(a or b)
    if op in ('<', '>', '<=', '>=', '==', '!='):
        if isinstance(a, V) or isinstance(b, V):
            raise Unsupported('vector comparison')
        return {'<': a < b, '>': a > b, '<=': a <= b, '>=': a >= b, '==': a == b, '!=': a != b}[op]
    if isinstance(a, V) and isinstance(b, V):
        if len(a) != len(b):
            raise Unsupported('vector size mismatch')
        return V(_scalar(op, x, y) for x, y in zip(a, b))
    if isinstance(a, V):
        return V(_scalar(op, x, b) for x in a)
    if isinstance(b, V):
        return V(_scalar(op, a, y) for y in b)
    return _scalar(op, a, b)


def _scalar(op, a, b):
    if isinstance(a, int) and isinstance(b, int) and not isinstance(a, bool):
        if op == '/':
            if b == 0:
                raise Unsupported('integer division by zero')
            return int(a / b)
        if op == '%':
            if b == 0:
                raise Unsupported('integer modulo by zero')
            return a % b
        if op in ('&', '|', '^'):
            return {'&': a & b, '|': a | b, '^': a ^ b}[op]
        if op == '<<':
            return (a << b) & 0xffffffff
        if op == '>>':
            return a >> b
        return {'+': a + b, '-': a - b, '*': a * b}[op]
    if op in ('&', '|', '^', '<<', '>>', '%'):
        raise Unsupported('operator %s on floats' % op)
    a, b = float(a), float(b)
    r = {'+': a + b, '-': a - b, '*': a * b}.get(op)
    if op == '/':
        r = a / b if b != 0 else (float('inf') if a > 0 else float('-inf') if a < 0 else float('nan'))
    return f32(r)


def _map(fn, *xs):
    if any(isinstance(x, V) for x in xs):
        n = max(len(x) for x in xs if isinstance(x, V))
        return V(f32(fn(*[(x[i] if isinstance(x, V) else x) for x in xs])) for i in range(n))
    return f32(fn(*xs))


def _call(name, a):
    import math
    if name in ('vec2', 'vec3', 'vec4'):
        n = int(name[3])
        flat = []
        for x in a:
            flat += list(x) if isinstance(x, V) else [x]
        if len(flat) == 1:
            flat = flat * n
        if len(flat) != n:
            raise Unsupported('%s with %d components' % (name, len(flat)))
        return V(f32(float(x)) for x in flat)
    if name == 'float':
        return f32(float(a[0]))
    if name == 'int':
        return int(a[0])
    if name == 'uint':
        return int(a[0]) & 0xffffffff
    if name == 'floatBitsToUint':
        return struct.unpack('<I', struct.pack('<f', a[0]))[0]
    if name == 'mix' and len(a) == 3 and isinstance(a[2], bool):          # mix(x, y, bool): a select, not an interpolation (GLSL 4.50 8.3)
        return a[1] if a[2] else a[0]
    if name == 'fma':
        return _map(lambda x, y, z: x * y + z, *a)
    fn = {'abs': (1, abs), 'sqrt': (1, lambda x: math.sqrt(x) if x >= 0 else float('nan')), 'floor': (1, math.floor), 'fract': (1, lambda x: x - math.floor(x)),
          'sign': (1, lambda x: (x > 0) - (x < 0)), 'min': (2, min), 'max': (2, max), 'step': (2, lambda e, x: 0.0 if x < e else 1.0),
          'clamp': (3, lambda x, lo, hi: min(max(x, lo), hi)), 'mix': (3, lambda x, y, t: x * (1 - t) + y * t)}.get(name)
    if fn is None:
        if name == 'dot':
            return f32(sum(x * y for x, y in zip(a[0], a[1])))
        if name.startswith('texture') or name in ('texelFetch', 'sampler2D'):
            raise Unsupported('texture access is blocked: E21.1 (f32mul with a U destination), E21.4, E21.5')
        raise Unsupported('function %s' % name)
    if len(a) != fn[0]:
        raise Unsupported('%s takes %d arguments' % (name, fn[0]))
    return _map(fn[1], *a)


class _Return(Exception):
    pass


class _Discard(Exception):
    pass


class Program(object):
    """features (all refused by default, as in s1): 'discard' (the statement), 'texture' (`uniform sampler2D`, texture(s, coord) through the callback of run), 'uniform' (driver-loaded
    float / vecN uniforms supplied by the caller of run), 'vertex' (gl_Position predeclared as an output, gl_VertexIndex / gl_InstanceIndex as integer inputs).
    After run(): `discarded`, `min_gap` = smallest relative gap |a - b| / max(1, |a|, |b|) over the float compares evaluated (inf when none), `near_compare(margin)`."""
    def __init__(self, source, features=()):
        self.source = source
        bad = [f for f in features if f not in FEATURES]
        if bad:
            raise Unsupported('unknown feature %s' % bad)
        self.features = tuple(features)
        ps = Parser(tokens(source), self.features)
        self.inputs, self.outputs, self.main = ps.program()
        self.uniforms, self.samplers, self.output_locations = ps.uniforms, ps.samplers, ps.locations
        self.buffers = ps.buffers
        if 'vertex' in self.features:
            self.outputs['gl_Position'] = 4
        self.steps = 0
        self.discarded = False
        self.min_gap = float('inf')
        self._sample = None

    def near_compare(self, margin=MARGIN):
        """True when a float compare of the last run had inputs closer than `margin` (relative): the pixel is not required (edge class)"""
        return self.min_gap < margin

    def run(self, inputs, uniforms=None, sample=None, buffers=None):
        env = {}
        for n, sz in self.inputs.items():
            v = inputs[n]
            env[n] = V(f32(float(x)) for x in v) if sz > 1 else f32(float(v))
        for n, v in inputs.items():                                       # built-ins that need no declaration (gl_FragCoord, gl_VertexIndex ...)
            if n.startswith('gl_') and n not in env:
                env[n] = V(f32(float(x)) for x in v) if isinstance(v, (tuple, list)) else v
        for n, sz in self.uniforms.items():
            if uniforms is None or n not in uniforms:
                raise Unsupported('uniform %s not supplied by the caller' % n)
            v = uniforms[n]
            env[n] = V(f32(float(x)) for x in v) if sz > 1 else f32(float(v))
        for n in self.samplers:
            env[n] = ('sampler', n)
        for n, sz in self.outputs.items():
            env[n] = V((0.0,) * sz) if sz > 1 else 0.0
        self.steps = 0
        self.discarded = False
        self.min_gap = float('inf')
        self._sample = sample
        self._bufs = buffers or {}
        try:
            self.exec(self.main, env)
        except _Return:
            pass
        except _Discard:
            self.discarded = True
            return {n: ((0.0,) * sz if sz > 1 else 0.0) for n, sz in self.outputs.items()}
        return {n: tuple(env[n]) if self.outputs[n] > 1 else env[n] for n in self.outputs}

    def exec(self, s, env):
        self.steps += 1
        if self.steps > MAX_STEPS:
            raise Unsupported('step limit')
        k = s[0]
        if k == 'block':
            for x in s[1]:
                self.exec(x, env)
        elif k == 'decl':
            _, ty, name, init = s
            v = self.ev(init, env) if init is not None else (V((0.0,) * SIZE[ty]) if SIZE[ty] > 1 else 0)
            env[name] = self.coerce(ty, v)
        elif k == 'assign':
            _, tgt, op, e = s
            rhs = self.ev(e, env)
            name, sw = tgt[1], tgt[2]
            if name not in env:
                raise Unsupported('assignment to unknown name %s%s' % (name, ' (depth output is blocked: E21.1)' if name == 'gl_FragDepth' else ''))
            cur = env[name]
            if sw:
                idx = [SW[c] for c in sw]
                old = V(cur[i] for i in idx) if len(idx) > 1 else cur[idx[0]]
                new = rhs if op == '=' else _bin(op[0], old, rhs)
                parts = list(new) if isinstance(new, V) else [new]
                if len(parts) == 1:
                    parts = parts * len(idx)
                if len(parts) != len(idx) or len(set(idx)) != len(idx):
                    raise Unsupported('swizzle assignment')
                lst = list(cur)
                for i, x in zip(idx, parts):
                    lst[i] = f32(float(x))
                env[name] = V(lst)
            else:
                new = rhs if op == '=' else _bin(op[0], cur, rhs)
                if isinstance(cur, V):
                    new = new if isinstance(new, V) else V((f32(float(new)),) * len(cur))
                elif isinstance(cur, int) and not isinstance(cur, bool):
                    new = int(new)
                else:
                    new = f32(float(new))
                env[name] = new
        elif k == 'if':
            if self.ev(s[1], env):
                self.exec(s[2], env)
            elif s[3] is not None:
                self.exec(s[3], env)
        elif k == 'for':
            _, init, cond, step, body = s
            self.exec(init, env)
            while self.ev(cond, env):
                self.exec(body, env)
                self.exec(step, env)
        elif k == 'return':
            raise _Return()
        elif k == 'discard':
            raise _Discard()
        else:
            raise Unsupported('statement %s' % k)

    @staticmethod
    def coerce(ty, v):
        n = SIZE[ty]
        if n > 1:
            if not isinstance(v, V):
                v = V((f32(float(v)),) * n)
            if len(v) != n:
                raise Unsupported('size mismatch in declaration of %s' % ty)
            return v
        if ty == 'int':
            return int(v)
        if ty == 'uint':
            return int(v) & 0xffffffff
        if ty == 'bool':
            return bool(v)
        return f32(float(v))

    def ev(self, e, env):
        k = e[0]
        if k == 'num':
            return e[1]
        if k == 'var':
            if e[1] not in env:
                raise Unsupported('unknown name %s%s' % (e[1], ' (depth output is blocked: E21.1)' if e[1] == 'gl_FragDepth' else ''))
            v = env[e[1]]
            if e[2]:
                idx = [SW[c] for c in e[2]]
                if isinstance(v, V) and max(idx) < len(v):
                    return V(v[i] for i in idx) if len(idx) > 1 else v[idx[0]]
                raise Unsupported('swizzle .%s of %s' % (e[2], e[1]))
            return v
        if k == 'buf':
            if e[1] not in self._bufs:
                raise Unsupported('buffer %s not supplied' % e[1])
            return V(f32(float(x)) for x in self._bufs[e[1]](int(self.ev(e[2], env))))
        if k == 'swz':
            v = self.ev(e[1], env)
            idx = [SW[c] for c in e[2]]
            if not isinstance(v, V) or max(idx) >= len(v):
                raise Unsupported('swizzle .%s' % e[2])
            return V(v[i] for i in idx) if len(idx) > 1 else v[idx[0]]
        if k == 'neg':
            v = self.ev(e[1], env)
            return V(-x for x in v) if isinstance(v, V) else -v
        if k == 'not':
            return not self.ev(e[1], env)
        if k == 'bin':
            a = self.ev(e[2], env)
            if e[1] == '&&':
                return bool(a) and bool(self.ev(e[3], env))
            if e[1] == '||':
                return bool(a) or bool(self.ev(e[3], env))
            b = self.ev(e[3], env)
            if e[1] in ('<', '>', '<=', '>=', '==', '!=') and (isinstance(a, float) or isinstance(b, float)) and not isinstance(a, V) and not isinstance(b, V):
                gap = abs(float(a) - float(b)) / max(1.0, abs(float(a)), abs(float(b)))
                if gap < self.min_gap:
                    self.min_gap = gap
            return _bin(e[1], a, b)
        if k == 'cond':
            return self.ev(e[2], env) if self.ev(e[1], env) else self.ev(e[3], env)
        if k == 'call':
            if e[1] in ('texture', 'texture2D') and 'texture' in self.features:
                if len(e[2]) != 2 or e[2][0][0] != 'var' or e[2][0][1] not in self.samplers:
                    raise Unsupported('texture(sampler, coord) expected')
                if self._sample is None:
                    raise Unsupported('texture without a sample callback')
                co = self.ev(e[2][1], env)
                if not isinstance(co, V) or len(co) != 2:
                    raise Unsupported('texture coordinate must be a vec2')
                return V(f32(float(x)) for x in self._sample(tuple(co)))
            if e[1].startswith('texture') or e[1] == 'texelFetch':
                raise Unsupported('texture access is blocked: E21.1 (f32mul with a U destination), E21.4, E21.5')
            return _call(e[1], [self.ev(x, env) for x in e[2]])
        raise Unsupported('expression %s' % k)
