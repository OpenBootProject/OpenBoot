#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The flip service ABI of agxkmd (core/agx_dflip.h) against the EL2 side (openboot/src/dcpx/dcpx_svc_core.h, openboot/src/dcp_flip.h): every number the guest
# mirrors is read from the EL2 headers by name and compared. A name that is missing on either side, or a different value, fails. CHECK_DFLIP_ABI_DCPX / _FLIP /
# _GUEST override the three header paths for the self-test.
set -u
here=$(cd "$(dirname "$0")" && pwd)
top="$here/../.."
dcpx="${CHECK_DFLIP_ABI_DCPX:-$top/openboot/src/dcpx/dcpx_svc_core.h}"
flip="${CHECK_DFLIP_ABI_FLIP:-$top/openboot/src/dcp_flip.h}"
guest="${CHECK_DFLIP_ABI_GUEST:-$top/win/gpu/agxkmd/core/agx_dflip.h}"
for f in "$dcpx" "$flip" "$guest"; do
    [ -r "$f" ] || { echo "check_dflip_abi: FAIL (cannot read $f)"; exit 1; }
done
exec python3 -I - "$dcpx" "$flip" "$guest" <<'PY'
import re, sys

dcpx, flip, guest = (open(p).read() for p in sys.argv[1:4])

def strip(t):
    t = re.sub(r'/\*.*?\*/', ' ', t, flags=re.S)
    return re.sub(r'//[^\n]*', ' ', t)

dcpx, flip, guest = strip(dcpx), strip(flip), strip(guest)

def num(expr):
    expr = expr.strip()
    m = re.fullmatch(r'BIT\((\d+)\)', expr)
    if m:
        return 1 << int(m.group(1))
    m = re.fullmatch(r'\(?\s*(-?(?:0x[0-9a-fA-F]+|\d+))[uUlL]*\s*\)?', expr)
    if m:
        return int(m.group(1), 0)
    raise ValueError(expr)

def defines(t):
    d = {}
    for m in re.finditer(r'^[ \t]*#define[ \t]+(\w+)[ \t]+([^\n]+)', t, flags=re.M):
        try:
            d[m.group(1)] = num(m.group(2))
        except ValueError:
            pass
    return d

def enum_named(t, name):
    m = re.search(r'enum\s+' + name + r'\s*\{([^}]*)\}', t)
    if not m:
        return None
    out, cur = {}, 0
    for item in m.group(1).split(','):
        item = item.strip()
        if not item:
            continue
        if '=' in item:
            k, v = item.split('=', 1)
            cur = num(v)
            item = k.strip()
        out[item] = cur
        cur += 1
    return out

def enum_anon_with(t, first):
    """the anonymous enum that holds `first`"""
    for m in re.finditer(r'enum\s*\{([^}]*)\}', t):
        if re.search(r'\b' + first + r'\b', m.group(1)):
            out, cur = {}, 0
            for item in m.group(1).split(','):
                item = item.strip()
                if not item:
                    continue
                if '=' in item:
                    k, v = item.split('=', 1)
                    cur = num(v)
                    item = k.strip()
                out[item] = cur
                cur += 1
            return out
    return None

ed, ef = defines(dcpx), defines(flip)
gd = defines(guest)
fails = []
n = 0

def cmp(gname, ev, ename):
    global n
    n += 1
    if gname not in gd and gname not in GENUM:
        fails.append('guest name missing: ' + gname)
        return
    gv = gd.get(gname, GENUM.get(gname))
    if ev is None:
        fails.append('EL2 name missing: ' + ename + ' (guest ' + gname + ')')
    elif gv != ev:
        fails.append('%s = %d but EL2 %s = %d' % (gname, gv, ename, ev))

GENUM = {}
for first in ('AGX_DFLIP_OP_PROBE', 'AGX_DFLIP_XS_ABSENT', 'AGX_DFLIP_LK_IDLE', 'AGX_DFLIP_MM_IDLE'):
    e = enum_anon_with(guest, first)
    if e is None:
        fails.append('guest enum with ' + first + ' not found')
    else:
        GENUM.update(e)

# #define names of the EL2 side and enumerators, by table
for g, e, src in [
    ('AGX_DFLIP_VERSION', 'DCPF_VERSION', ef),
    ('AGX_DFLIP_INTID', 'DCPF_INTID', ef),
    ('AGX_DFLIP_E_NOT_SUPPORTED', 'DCPF_E_NOT_SUPPORTED', ef),
    ('AGX_DFLIP_E_INVALID', 'DCPF_E_INVALID', ef),
    ('AGX_DFLIP_E_DENIED', 'DCPF_E_DENIED', ef),
    ('AGX_DFLIP_E_BUSY', 'DCPF_E_BUSY', ef),
    ('AGX_DFLIP_E_NO_SESSION', 'DCPF_E_NO_SESSION', ef),
    ('AGX_DFLIP_E_DART', 'DCPF_E_DART', ef),
    ('AGX_DFLIP_E_NO_PIPE', 'DCPF_E_NO_PIPE', ed),
    ('AGX_DFLIP_CAP_SHOW', 'DCPF_CAP_SWAP', ef),
    ('AGX_DFLIP_CAP_VSYNC', 'DCPF_CAP_VSYNC', ef),
    ('AGX_DFLIP_CAP_COMPRESSED', 'DCPF_CAP_COMPRESSED', ef),
    ('AGX_DFLIP_CAP_IRQ', 'DCPF_CAP_IRQ', ef),
    ('AGX_DFLIP_CAP_LATCH', 'DCPF_CAP_LATCH', ef),
    ('AGX_DFLIP_CAP_DISPLAYS', 'DCPF_CAP_DISPLAYS', ed),
    ('AGX_DFLIP_EV_DONE', 'DCPF_EV_SWAP_DONE', ef),
    ('AGX_DFLIP_EV_FAIL', 'DCPF_EV_SWAP_FAIL', ef),
    ('AGX_DFLIP_EV_DEAD', 'DCPF_EV_DEAD', ef),
    ('AGX_DFLIP_EV_VSYNC', 'DCPF_EV_VSYNC', ef),
    ('AGX_DFLIP_SLOT_BOOT', 'DCPF_SLOT_GOP', ef),
    ('AGX_DFLIP_FMT_BGRA', 'DCPF_FMT_BGRA', ef),
    ('AGX_DFLIP_PAGE', 'DCPF_PAGE', ef),
    ('AGX_DFLIP_HOME_SLOT', 'DCPX_HOME_SLOT', ed),
    ('AGX_DFLIP_OP_MODES', 'DCPX_OP_MODES', ed),
    ('AGX_DFLIP_OP_SET_MODE', 'DCPX_OP_SET_MODE', ed),
    ('AGX_DFLIP_OP_DISPLAY_EV', 'DCPX_OP_DISPLAY_EV', ed),
    ('AGX_DFLIP_OP_EDID_CHUNK', 'DCPX_OP_EDID_CHUNK', ed),
    ('AGX_DFLIP_EDID_CHUNK_BYTES', 'DCPX_EDID_CHUNK_BYTES', ed),
    ('AGX_DFLIP_XP_BOUND', 'DCPX_PROBE_BOUND', ed),
    ('AGX_DFLIP_XP_FLIP', 'DCPX_PROBE_FLIP', ed),
    ('AGX_DFLIP_XP_HOME', 'DCPX_PROBE_HOME', ed),
    ('AGX_DFLIP_XP_STAGE_SHIFT', 'DCPX_PROBE_STAGE_SHIFT', ed),
]:
    cmp(g, src.get(e), e)

# the flip ops 0..7 and the guest's slot count
fops = enum_anon_with(flip, 'DCPF_OP_PROBE') or {}
for g, e in [('AGX_DFLIP_OP_PROBE', 'DCPF_OP_PROBE'), ('AGX_DFLIP_OP_MAP', 'DCPF_OP_MAP'), ('AGX_DFLIP_OP_UNMAP', 'DCPF_OP_UNMAP'),
             ('AGX_DFLIP_OP_SHOW', 'DCPF_OP_SWAP'), ('AGX_DFLIP_OP_STATUS', 'DCPF_OP_STATUS'), ('AGX_DFLIP_OP_IRQ', 'DCPF_OP_IRQ'),
             ('AGX_DFLIP_OP_GATE', 'DCPF_OP_GATE'), ('AGX_DFLIP_OP_TIMES', 'DCPF_OP_TIMES')]:
    cmp(g, fops.get(e), e)

# PROBE(d) x1 bits 0..3 are literals in dcpx_svc_ext (dcpx_svc_core.c): attached / linked / modeset / dead
core_c = strip(open(sys.argv[1].replace('.h', '.c')).read())
m = re.search(r'caps\s*=\s*st\s*==\s*DCPX_ST_DEAD\s*\?\s*BIT\((\d+)\)\s*:\s*st\s*==\s*DCPX_ST_MODESET\s*\?\s*BIT\((\d+)\)\s*\|\s*BIT\((\d+)\)\s*\|\s*BIT\((\d+)\)'
              r'\s*:\s*st\s*==\s*DCPX_ST_LINKED\s*\?\s*BIT\((\d+)\)\s*\|\s*BIT\((\d+)\)\s*:\s*st\s*==\s*DCPX_ST_ATTACHED\s*\?\s*BIT\((\d+)\)', core_c)
if not m:
    fails.append('EL2 PROBE x1 caps expression (dcpx_svc_ext) not found in the expected form')
else:
    dead, ms0, ms1, ms2, lk0, lk1, at0 = (int(x) for x in m.groups())
    for g, bit in [('AGX_DFLIP_XP_ATTACHED', at0), ('AGX_DFLIP_XP_LINKED', lk1), ('AGX_DFLIP_XP_MODESET', ms2), ('AGX_DFLIP_XP_DEAD', dead)]:
        n += 1
        if gd.get(g) != 1 << bit:
            fails.append('%s = %#x but EL2 sets bit %d' % (g, gd.get(g, 0), bit))
    if (ms0, ms1, lk0) != (at0, lk1, at0):
        fails.append('EL2 PROBE caps: the states do not add bits in the order attached, linked, modeset')

# enums that are PROBE(d) fields
for gprefix, ename, text in [('AGX_DFLIP_LK_', 'dcpx_link_stage', dcpx), ('AGX_DFLIP_MM_', 'dcpx_mm_stage', dcpx)]:
    e = enum_named(text, ename)
    if e is None:
        fails.append('EL2 enum ' + ename + ' not found')
        continue
    pre = {'dcpx_link_stage': 'DCPX_LK_', 'dcpx_mm_stage': 'DCPX_MM_'}[ename]
    names = {k[len(pre):]: v for k, v in e.items()}
    for k, v in names.items():
        cmp(gprefix + k, v, pre + k)
    mine = {k for k in GENUM if k.startswith(gprefix)}
    for k in mine - {gprefix + x for x in names}:
        fails.append('guest has ' + k + ' but EL2 enum ' + ename + ' does not')
st = {}
m = re.search(r'enum\s*\{\s*DCPX_ST_ABSENT[^}]*\}', dcpx)
if m:
    cur = 0
    for item in re.sub(r'enum\s*\{|\}', '', m.group(0)).split(','):
        item = item.strip()
        if item:
            st[item[len('DCPX_ST_'):]] = cur
            cur += 1
    for k, v in st.items():
        cmp('AGX_DFLIP_XS_' + k, v, 'DCPX_ST_' + k)
else:
    fails.append('EL2 state enum (DCPX_ST_ABSENT ...) not found')

# the slot count: PROBE x5 low byte is DCPF_SLOTS; the guest's table (agx_fflip.h) and slot 7 = the home slot
fflip = strip(open(sys.argv[3].replace('agx_dflip.h', 'agx_fflip.h')).read())
n += 1
gf = defines(fflip)
if gf.get('AGX_FFLIP_SLOTS') != ef.get('DCPF_SLOTS'):
    fails.append('AGX_FFLIP_SLOTS = %s but EL2 DCPF_SLOTS = %s' % (gf.get('AGX_FFLIP_SLOTS'), ef.get('DCPF_SLOTS')))
n += 1
if gd.get('AGX_DFLIP_HOME_SLOT', 99) >= ef.get('DCPF_SLOTS', 0):
    fails.append('the home slot is not a slot')

if fails:
    print('check_dflip_abi: FAIL')
    for f in fails:
        print('  ' + f)
    sys.exit(1)
print('check_dflip_abi: ok (%d numbers match the EL2 headers)' % n)
PY
