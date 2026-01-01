# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""A small evaluator of the GLSL fragment subset that the s1 test programs use, in plain Python: the independent source-level oracle of the interpreter tests.

It reads the SAME .frag text that glslangValidator compiles (nothing is transcribed by hand): declarations (`layout(location = N) in|out TYPE NAME;`), `void main() { ... }`, local
declarations, assignments (= += -= *= /=), `if` / `else`, `for (int i = 0; i < N; i++)`, expressions with + - * / unary - !, comparisons, && ||, ?:, swizzles (xyzw / rgba, also as an
assignment target), constructors vec2/3/4 float int uint, and the functions min max abs clamp mix fma floor fract sqrt floatBitsToUint floatBitsToInt uintBitsToFloat. gl_FragCoord (xy = pixel
centre) and gl_FrontFacing are inputs. Floating point is binary32 (every operation rounded to f32; fma exact, then rounded once). Anything else raises GlslError: the evaluator never guesses.
"""
import math
import re
import struct
from fractions import Fraction


class GlslError(Exception):
    pass


def f32(x):
    if x != x or x in (math.inf, -math.inf):
        return x
    try:
        return struct.unpack('<f', struct.pack('<f', x))[0]
    except OverflowError:
        return math.inf if x > 0 else -math.inf


def f2u(x):
    return struct.unpack('<I', struct.pack('<f', x))[0]


def u2f(u):
    return struct.unpack('<f', struct.pack('<I', u & 0xffffffff))[0]


TOKEN = re.compile(r'\s*(?:(0[xX][0-9a-fA-F]+[uU]?)|(\d+\.\d*(?:[eE][-+]?\d+)?[fF]?|\.\d+(?:[eE][-+]?\d+)?[fF]?|\d+[eE][-+]?\d+[fF]?)|(\d+[uU]?)|([A-Za-z_]\w*)|(\+\+|--|\+=|-=|\*=|/=|==|!=|<=|>=|&&|\|\||[-+*/<>=!?:.,;(){}\[\]&|^%~]))')
TYPES = {'float': 1, 'int': 1, 'uint': 1, 'bool': 1, 'vec2': 2, 'vec3': 3, 'vec4': 4}


def tokenize(src):
    src = re.sub(r'//[^\n]*', '', src)
    src = re.sub(r'/\*.*?\*/', '', src, flags=re.S)
    src = '\n'.join(l for l in src.splitlines() if not l.strip().startswith('#'))
    pos, out = 0, []
    while pos < len(src):
        if not src[pos:].strip():
            break
        m = TOKEN.match(src, pos)
        if not m:
            raise GlslError('cannot tokenize near %r' % src[pos:pos + 20])
        pos = m.end()
        hexn, flt, intn, ident, punct = m.groups()
        if hexn:
            out.append(('uint' if hexn[-1] in 'uU' else 'int', int(hexn.rstrip('uU'), 16)))
        elif flt:
            out.append(('float', f32(float(flt.rstrip('fF')))))
        elif intn:
            out.append(('uint' if intn[-1] in 'uU' else 'int', int(intn.rstrip('uU'))))
        elif ident:
            out.append(('id', ident))
        else:
            out.append(('p', punct))
    return out


class Val:
    """a typed value: t in float / int / uint / bool, n = components; v = scalar or list"""
    __slots__ = ('t', 'v')

    def __init__(self, t, v):
        self.t, self.v = t, v

    @property
    def n(self):
        return len(self.v) if isinstance(self.v, list) else 1

    def comps(self):
        return list(self.v) if isinstance(self.v, list) else [self.v]


def wrap(t, x):
    if t == 'int':
        x &= 0xffffffff
        return x - (1 << 32) if x >> 31 else x
    if t == 'uint':
        return x & 0xffffffff
    if t == 'float':
        return f32(x)
    return bool(x)


def conv(t, c):
    if t == 'float':
        return f32(float(c))
    if t == 'bool':
        return bool(c)
    if isinstance(c, float):
        return wrap(t, int(c))
    return wrap(t, int(c))


def mk(t, comps):
    comps = [conv(t, c) for c in comps]
    return Val(t, comps if len(comps) > 1 else comps[0])


class Interp:
    def __init__(self, src):
        self.toks = tokenize(src)
        self.i = 0
        self.ins, self.outs = {}, {}
        self.buffers = {}                      # s2 vertex stage: instance name -> member name of a `readonly buffer { vec4 member[]; }` (binding 0 = the vertex buffer)
        self.bufdata = []
        self.samplers = set()                  # s2 texture: `layout(binding = N) uniform sampler2D name;` names; texture(name, uv) calls inputs['__texfn'](u, v)
        self.texfn = None
        self.body = None
        self.parse_top()
        if any(t == ('id', 'gl_Position') for t in self.toks):          # s2: the vertex stage's builtin output
            self.outs['gl_Position'] = ('vec4', -1)

    # ---------------------------------------------------------------- parser (statements become tuples)
    def peek(self, k=0):
        return self.toks[self.i + k] if self.i + k < len(self.toks) else ('eof', None)

    def next(self):
        t = self.toks[self.i]
        self.i += 1
        return t

    def accept(self, v):
        if self.peek() == ('p', v) or self.peek() == ('id', v):
            self.i += 1
            return True
        return False

    def expect(self, v):
        if not self.accept(v):
            raise GlslError('expected %r, got %r' % (v, self.peek()))

    def parse_top(self):
        while self.peek()[0] != 'eof':
            if self.peek() == ('id', 'layout'):
                self.next()
                self.expect('(')
                loc = None
                while not self.accept(')'):
                    t = self.next()
                    if t == ('id', 'location'):
                        self.expect('=')
                        loc = self.next()[1]
                self.accept('flat')
                self.accept('readonly')
                io = self.next()[1]
                if io == 'buffer':               # layout(std430, binding = N) readonly buffer B { vec4 data[]; } inst;
                    self.next()
                    self.expect('{')
                    if self.next()[1] != 'vec4':
                        raise GlslError('buffer member type: vec4 arrays only')
                    member = self.next()[1]
                    self.expect('[')
                    self.expect(']')
                    self.expect(';')
                    self.expect('}')
                    self.buffers[self.next()[1]] = member
                    self.expect(';')
                    continue
                ty = self.next()[1]
                name = self.next()[1]
                self.expect(';')
                if io == 'uniform' and ty == 'sampler2D':
                    self.samplers.add(name)
                    continue
                (self.ins if io == 'in' else self.outs)[name] = (ty, loc)
            elif self.peek() == ('id', 'void'):
                self.next()
                self.next()
                self.expect('(')
                self.expect(')')
                self.body = self.block()
            else:
                raise GlslError('top level: %r' % (self.peek(),))
        if self.body is None:
            raise GlslError('no main')

    def block(self):
        self.expect('{')
        out = []
        while not self.accept('}'):
            out.append(self.stmt())
        return ('block', out)

    def stmt(self):
        t = self.peek()
        if t == ('p', '{'):
            return self.block()
        if t == ('id', 'if'):
            self.next()
            self.expect('(')
            c = self.expr()
            self.expect(')')
            a = self.stmt()
            b = self.stmt() if self.accept('else') else None
            return ('if', c, a, b)
        if t == ('id', 'for'):
            self.next()
            self.expect('(')
            init = self.stmt()
            cond = self.expr()
            self.expect(';')
            step = self.simple()
            self.expect(')')
            return ('for', init, cond, step, self.stmt())
        if t[0] == 'id' and t[1] in TYPES:
            ty = self.next()[1]
            name = self.next()[1]
            e = None
            if self.accept('='):
                e = self.expr()
            self.expect(';')
            return ('decl', ty, name, e)
        s = self.simple()
        self.expect(';')
        return s

    def simple(self):
        lhs = self.postfix()
        t = self.next()
        if t[0] == 'p' and t[1] in ('=', '+=', '-=', '*=', '/='):
            return ('assign', lhs, t[1], self.expr())
        if t[0] == 'p' and t[1] in ('++', '--'):
            return ('assign', lhs, '+=' if t[1] == '++' else '-=', ('lit', Val('int', 1)))
        raise GlslError('statement: %r' % (t,))

    PREC = [['||'], ['&&'], ['==', '!='], ['<', '>', '<=', '>='], ['+', '-'], ['*', '/']]

    def expr(self):
        c = self.binary(0)
        if self.accept('?'):
            a = self.expr()
            self.expect(':')
            b = self.expr()
            return ('tern', c, a, b)
        return c

    def binary(self, lvl):
        if lvl == len(self.PREC):
            return self.unary()
        e = self.binary(lvl + 1)
        while self.peek()[0] == 'p' and self.peek()[1] in self.PREC[lvl]:
            op = self.next()[1]
            e = ('bin', op, e, self.binary(lvl + 1))
        return e

    def unary(self):
        if self.accept('-'):
            return ('neg', self.unary())
        if self.accept('!'):
            return ('not', self.unary())
        return self.postfix()

    def postfix(self):
        e = self.primary()
        while True:
            if self.accept('.'):
                e = ('swz', e, self.next()[1])
            elif self.accept('['):
                i = self.expr()
                self.expect(']')
                e = ('idx', e, i)
            else:
                return e

    def primary(self):
        t = self.next()
        if t[0] in ('float', 'int', 'uint'):
            return ('lit', Val(t[0], t[1]))
        if t == ('p', '('):
            e = self.expr()
            self.expect(')')
            return e
        if t[0] == 'id':
            if t[1] in ('true', 'false'):
                return ('lit', Val('bool', t[1] == 'true'))
            if self.peek() == ('p', '('):
                self.next()
                args = []
                if not self.accept(')'):
                    while True:
                        args.append(self.expr())
                        if self.accept(')'):
                            break
                        self.expect(',')
                return ('call', t[1], args)
            return ('var', t[1])
        raise GlslError('expression: %r' % (t,))

    # ---------------------------------------------------------------- evaluation
    def run(self, inputs):
        """inputs: name -> list of floats / Val; builtins gl_FragCoord (list of 4) and gl_FrontFacing (bool). -> {output name: list of floats}"""
        self.env = {}
        for n, (ty, _l) in self.ins.items():
            v = inputs[n]
            self.env[n] = v if isinstance(v, Val) else mk('float', list(v))
        self.bufdata = list(inputs.get('__buffer', []))
        self.texfn = inputs.get('__texfn')
        self.env['gl_FragCoord'] = mk('float', list(inputs.get('gl_FragCoord', [0, 0, 0, 1])))
        self.env['gl_FrontFacing'] = Val('bool', bool(inputs.get('gl_FrontFacing', True)))
        for n, (ty, _l) in self.outs.items():
            self.env[n] = mk('float', [0.0] * TYPES[ty]) if TYPES[ty] > 1 else Val('float', 0.0)
        self.steps = 0
        self.exec(self.body)
        return {n: self.env[n].comps() for n in self.outs}

    def exec(self, s):
        self.steps += 1
        if self.steps > 100000:
            raise GlslError('step budget')
        k = s[0]
        if k == 'block':
            for x in s[1]:
                self.exec(x)
        elif k == 'decl':
            _k, ty, name, e = s
            if e is None:
                self.env[name] = mk('float' if ty.startswith(('float', 'vec')) else ty, [0] * TYPES[ty])
            else:
                v = self.ev(e)
                base = 'float' if ty.startswith(('float', 'vec')) else ty
                comps = v.comps()
                if len(comps) != TYPES[ty]:
                    raise GlslError('declaration of %s with %d components' % (ty, len(comps)))
                self.env[name] = mk(base, comps)
        elif k == 'assign':
            _k, lhs, op, e = s
            rhs = self.ev(e)
            if op != '=':
                rhs = self.binop(op[0], self.ev(lhs), rhs)
            self.store(lhs, rhs)
        elif k == 'if':
            if self.ev(s[1]).v:
                self.exec(s[2])
            elif s[3] is not None:
                self.exec(s[3])
        elif k == 'for':
            self.exec(s[1])
            while self.ev(s[2]).v:
                self.exec(s[4])
                self.exec(s[3])
        else:
            raise GlslError('statement %s' % k)

    def store(self, lhs, rhs):
        if lhs[0] == 'var':
            old = self.env[lhs[1]]
            self.env[lhs[1]] = mk(old.t, rhs.comps()) if old.n == rhs.n else self._bad(lhs, rhs)
        elif lhs[0] == 'swz' and lhs[1][0] == 'var':
            old = self.env[lhs[1][1]]
            idx = self.swz_idx(lhs[2])
            cs = old.comps()
            rc = rhs.comps()
            if len(rc) != len(idx):
                raise GlslError('swizzle assignment size')
            for a, b in zip(idx, rc):
                cs[a] = conv(old.t, b)
            self.env[lhs[1][1]] = Val(old.t, cs if len(cs) > 1 else cs[0])
        else:
            raise GlslError('assignment target')

    def _bad(self, lhs, rhs):
        raise GlslError('assignment of %d components to %s' % (rhs.n, lhs))

    @staticmethod
    def swz_idx(s):
        m = {'x': 0, 'y': 1, 'z': 2, 'w': 3, 'r': 0, 'g': 1, 'b': 2, 'a': 3}
        try:
            return [m[ch] for ch in s]
        except KeyError:
            raise GlslError('swizzle %s' % s)

    def ev(self, e):
        k = e[0]
        if k == 'lit':
            return e[1]
        if k == 'var':
            if e[1] not in self.env:
                raise GlslError('unknown variable %s' % e[1])
            return self.env[e[1]]
        if k == 'idx':                      # vb.data[i]: the i-th vec4 of the vertex buffer (the floats given as inputs['__buffer'])
            b = e[1]
            if b[0] != 'swz' or b[1][0] != 'var' or self.buffers.get(b[1][1]) != b[2]:
                raise GlslError('indexing of something that is not a buffer member')
            i = self.ev(e[2]).v
            fl = self.bufdata[4 * i:4 * i + 4]
            if len(fl) != 4:
                raise GlslError('buffer element %d is outside the buffer' % i)
            return mk('float', fl)
        if k == 'swz':
            v = self.ev(e[1])
            cs = v.comps()
            idx = self.swz_idx(e[2])
            if max(idx) >= len(cs):
                raise GlslError('swizzle out of range')
            return Val(v.t, [cs[i] for i in idx] if len(idx) > 1 else cs[idx[0]])
        if k == 'neg':
            v = self.ev(e[1])
            return Val(v.t, [wrap(v.t, -c) for c in v.comps()] if v.n > 1 else wrap(v.t, -v.comps()[0]))
        if k == 'not':
            return Val('bool', not self.ev(e[1]).v)
        if k == 'tern':
            return self.ev(e[2]) if self.ev(e[1]).v else self.ev(e[3])
        if k == 'bin':
            if e[1] == '&&':
                return Val('bool', bool(self.ev(e[2]).v) and bool(self.ev(e[3]).v))
            if e[1] == '||':
                return Val('bool', bool(self.ev(e[2]).v) or bool(self.ev(e[3]).v))
            return self.binop(e[1], self.ev(e[2]), self.ev(e[3]))
        if k == 'call':
            if e[1] == 'texture' and len(e[2]) == 2 and e[2][0][0] == 'var' and e[2][0][1] in self.samplers:
                if self.texfn is None:
                    raise GlslError('texture() without a texel function')
                uv = self.ev(e[2][1]).comps()
                if len(uv) != 2:
                    raise GlslError('texture() of a sampler2D takes a vec2')
                return mk('float', [f32(x) for x in self.texfn(uv[0], uv[1])])
            return self.call(e[1], [self.ev(a) for a in e[2]])
        raise GlslError('expression %s' % k)

    def binop(self, op, a, b):
        t = a.t if a.t == b.t else ('float' if 'float' in (a.t, b.t) else a.t)
        if a.t != b.t and not ({a.t, b.t} <= {'int', 'uint', 'float'} and 'float' not in {a.t, b.t} or False):
            if 'float' not in (a.t, b.t):
                raise GlslError('mixed %s %s %s' % (a.t, op, b.t))
            if a.t != 'float' or b.t != 'float':
                raise GlslError('float with %s: GLSL needs a conversion' % (b.t if a.t == 'float' else a.t))
        n = max(a.n, b.n)
        if a.n not in (1, n) or b.n not in (1, n):
            raise GlslError('operand sizes %d and %d' % (a.n, b.n))
        ac, bc = a.comps() * (n if a.n == 1 else 1), b.comps() * (n if b.n == 1 else 1)
        if op in ('<', '>', '<=', '>=', '==', '!='):
            if n != 1:
                raise GlslError('vector comparison')
            x, y = ac[0], bc[0]
            return Val('bool', {'<': x < y, '>': x > y, '<=': x <= y, '>=': x >= y, '==': x == y, '!=': x != y}[op])
        out = []
        for x, y in zip(ac, bc):
            if op == '+':
                r = x + y
            elif op == '-':
                r = x - y
            elif op == '*':
                r = x * y
            elif op == '/':
                if t == 'float':
                    r = (x / y) if y else (math.copysign(math.inf, x) if x else math.nan)
                else:
                    r = int(x / y) if y else 0
            else:
                raise GlslError('operator %s' % op)
            out.append(wrap(t, r))
        return Val(t, out if n > 1 else out[0])

    def call(self, name, args):
        if name in ('vec2', 'vec3', 'vec4'):
            n = int(name[3])
            cs = [c for a in args for c in a.comps()]
            if len(args) == 1 and len(cs) == 1:
                cs = cs * n
            if len(cs) < n:
                raise GlslError('%s with %d components' % (name, len(cs)))
            return mk('float', [float(c) for c in cs[:n]])
        if name in ('float', 'int', 'uint'):
            return mk(name, [args[0].comps()[0]])
        if name in ('floatBitsToUint', 'floatBitsToInt'):
            t = 'uint' if name.endswith('Uint') else 'int'
            return mk(t, [wrap(t, f2u(c)) for c in args[0].comps()])
        if name == 'uintBitsToFloat':
            return mk('float', [u2f(c) for c in args[0].comps()])

        def per(fn, *vs):
            n = max(v.n for v in vs)
            cols = [v.comps() * (n if v.n == 1 else 1) for v in vs]
            r = [fn(*cc) for cc in zip(*cols)]
            return Val(vs[0].t, [f32(x) if vs[0].t == 'float' else x for x in r] if n > 1 else (f32(r[0]) if vs[0].t == 'float' else r[0]))
        if name == 'min':
            return per(lambda a, b: b if b < a else a, *args)
        if name == 'max':
            return per(lambda a, b: b if b > a else a, *args)
        if name == 'abs':
            return per(abs, *args)
        if name == 'clamp':
            return per(lambda x, lo, hi: min(max(x, lo), hi), *args)
        if name == 'mix' and len(args) == 3 and args[2].t == 'bool':          # s2: mix(x, y, bool) selects y when the bool is true
            return per(lambda x, y, t: y if t else x, args[0], args[1], Val('float', [float(b) for b in args[2].comps()]) if args[2].n > 1 else Val('float', float(args[2].v)))
        if name == 'mix':
            return per(lambda x, y, t: f32(f32(x * f32(1.0 - t)) + f32(y * t)), *args)
        if name == 'fma':
            return per(lambda a, b, c: float(Fraction(a) * Fraction(b) + Fraction(c)) if all(math.isfinite(z) for z in (a, b, c)) else a * b + c, *args)
        if name == 'floor':
            return per(math.floor, *args)
        if name == 'fract':
            return per(lambda x: x - math.floor(x), *args)
        if name == 'sqrt':
            return per(math.sqrt, *args)
        raise GlslError('function %s' % name)


def evaluate(src, inputs):
    return Interp(src).run(inputs)


def unorm8(x):
    """float -> 0..255, round to nearest even of clamp(x, 0, 1) * 255 (NaN -> 0)"""
    if x != x:
        return 0
    x = min(max(x, 0.0), 1.0)
    y = Fraction(x) * 255
    n = y.numerator // y.denominator
    r = y - n
    if r > Fraction(1, 2) or (r == Fraction(1, 2) and n & 1):
        n += 1
    return n
