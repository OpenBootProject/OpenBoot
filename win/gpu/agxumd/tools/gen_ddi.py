#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Generate the D3D12 DDI function tables of agxumd from the WDK header d3d12umddi.h.

Input : d3d12umddi.h (path argument), real_ddi.txt (one "<table>.<field>" per line = hand-written in agxumd_ddi_*.c)
Output: agxumd_ddi_gen.h  (prototypes of the hand-written functions + table externs)
        agxumd_ddi_gen.c  (typed stub for every other field + the table definitions)
        ddi-status.md     (table of every field: REAL or STUB, with the typedef)
Every field of every table is initialised, so no function pointer in a table the runtime copies is NULL.
Stubs log once and return the not-supported result of their return type (see stub_body()).

D3D11 mode (D3D11-UMD.md U0):  gen_ddi.py --d3d11 d3d10umddi.h dxgiddi.h real_ddi11.txt OUTDIR
Output: agxumd_ddi11_gen.h / agxumd_ddi11_gen.c (D3DWDDM2_6DDI_DEVICEFUNCS = g_agx_d3d11_ddi, DXGI1_6_1_DDI_BASE_FUNCTIONS = g_agx_dxgi_ddi), ddi11-status.md.
Every unimplemented entry logs "d3d11.<name>" once (agx_d3d11_stub_hit) and, when it returns void with a device handle first, sets a device error (E_NOTIMPL) through the runtime's pfnSetErrorCb.
"""
import re
import sys

DDI_VER = "0052"
TABLES = [
    # (c name, struct, comment)
    ("device", "D3D12DDI_DEVICE_FUNCS_CORE_0052", "D3D12DDI_TABLE_TYPE_DEVICE_CORE"),
    ("list3d", "D3D12DDI_COMMAND_LIST_FUNCS_3D_0052", "D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D"),
    ("queue", "D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001", "D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D"),
    ("extfeat", "D3D12DDI_EXTENDED_FEATURES_FUNCS_0021", "D3D12DDI_TABLE_TYPE_0020_EXTENDED_FEATURES"),
]

SAL = re.compile(r"\b_[A-Za-z0-9_]+_\b(?:\s*\((?:[^()]|\([^()]*\))*\))?")


def read(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read()


def strip_comments(s):
    s = re.sub(r"/\*.*?\*/", "", s, flags=re.S)
    s = re.sub(r"//[^\n]*", "", s)
    s = re.sub(r"\\\n", " ", s)  # join continued #define lines
    return re.sub(r"(?m)^[ \t]*#[^\n]*$", "", s)  # drop preprocessor lines (typedef parsing only)


def struct_fields(src, name):
    m = re.search(r"typedef\s+struct\s+" + name + r"\s*\{(.*?)\}\s*" + name + r"\s*;", src, re.S)
    if not m:
        sys.exit("struct not found: " + name)
    body = m.group(1)
    fields = []
    for line in body.split("\n"):
        line = line.strip()
        if not line or line.startswith("#"):
            if line.startswith("#"):
                sys.exit("preprocessor inside struct " + name + ": " + line)
            continue
        fm = re.match(r"^([A-Za-z0-9_]+\s*\*?)\s+(pfn[A-Za-z0-9_]+)\s*;$", line)
        if not fm:
            sys.exit("cannot parse field in %s: %r" % (name, line))
        fields.append((fm.group(1).replace(" ", ""), fm.group(2)))
    return fields


def find_typedef(src, tname):
    m = re.search(r"\(\s*(?:APIENTRY|CALLBACK)?\s*\*\s*" + tname + r"\s*\)", src)
    if not m:
        return None
    # typedef start: back to previous ';' or '}' at statement level
    start = max(src.rfind(";", 0, m.start()), src.rfind("}", 0, m.start())) + 1
    head = src[start:m.start()]
    head = re.sub(r"\btypedef\b", "", head)
    head = re.sub(r"\bD3D1[01]DDI_HR?T?\s*\([^)]*\)", "", head)   # handle-declaring macros that precede the typedef
    head = SAL.sub("", head)
    head = re.sub(r"\b(APIENTRY|CALLBACK|WINAPI)\b", "", head).strip()
    # params: balanced parens after m.end()
    i = src.index("(", m.end())
    depth = 0
    j = i
    while True:
        if src[j] == "(":
            depth += 1
        elif src[j] == ")":
            depth -= 1
            if depth == 0:
                break
        j += 1
    params = src[i + 1:j]
    return head, params


def split_params(p):
    out, depth, cur = [], 0, ""
    for ch in p:
        if ch in "([":
            depth += 1
        if ch in ")]":
            depth -= 1
        if ch == "," and depth == 0:
            out.append(cur.strip())
            cur = ""
        else:
            cur += ch
    if cur.strip():
        out.append(cur.strip())
    return out


QUALS = {"const", "struct", "enum", "unsigned", "signed", "long", "short"}


def named_param(p, idx):
    """Return (declaration with a name, first-token-type) for a stub definition."""
    p = SAL.sub("", p).strip()
    p = re.sub(r"\s+", " ", p)
    if p == "void":
        return None
    arr = re.match(r"^(.*?)([A-Za-z_][A-Za-z0-9_]*)\s*(\[[^\]]*\])$", p)
    if arr:
        if arr.group(2) in ("UINT", "FLOAT", "INT", "UINT32", "UINT8", "UINT16", "UINT64", "BYTE", "DWORD", "BOOL"):
            return "%s%s p%d%s" % (arr.group(1), arr.group(2), idx, arr.group(3))   # unnamed array parameter
        return p
    toks = re.findall(r"[A-Za-z_][A-Za-z0-9_]*|\*", p)
    has_name = len(toks) >= 2 and toks[-1] != "*" and toks[-2].lower() not in QUALS
    if has_name:
        return p
    return p + " p%d" % idx


def param_name(decl):
    m = re.search(r"([A-Za-z_][A-Za-z0-9_]*)\s*(\[[^\]]*\])?$", decl)
    return m.group(1)


SCALARS = {"HRESULT", "SIZE_T", "UINT", "UINT8", "UINT16", "UINT32", "UINT64", "INT", "BOOL", "D3DKMT_HANDLE",
           "D3D12DDI_GPU_VIRTUAL_ADDRESS", "ULONG", "DWORD", "LONG"}


def default_return(ret):
    r = ret.strip()
    if r == "void" or r == "VOID":
        return None
    if r not in SCALARS and "*" not in r and not r.endswith("_FLAGS") and not r.startswith("D3D12DDI_3D"):
        return "agx_zero_%s()" % r      # struct returned by value
    if r == "HRESULT":
        return "E_NOTIMPL"
    if r == "SIZE_T":
        return "sizeof(agx_stub_obj)"  # CalcPrivate*Size: nonzero; the matching Create* fails with E_NOTIMPL
    if "*" in r:
        return "NULL"
    return "(%s)0" % r


def main():
    hdr, realfile, outdir = sys.argv[1], sys.argv[2], sys.argv[3]
    src = strip_comments(read(hdr))
    real = set(l.strip() for l in read(realfile).splitlines() if l.strip() and not l.startswith("#"))
    used_real = set()
    h = ["/* GENERATED by tools/gen_ddi.py from d3d12umddi.h (WDK 10.0.28000.0), DDI %s. Do not edit. */" % DDI_VER,
         "#ifndef AGXUMD_DDI_GEN_H", "#define AGXUMD_DDI_GEN_H", "",
         "#include \"agxumd_win.h\"", ""]
    c = ["/* GENERATED by tools/gen_ddi.py from d3d12umddi.h (WDK 10.0.28000.0), DDI %s. Do not edit. */" % DDI_VER,
         "#include <string.h>", "#include \"agxumd_ddi_gen.h\"", "#include \"agxumd_ddi.h\"", ""]
    md = ["| table | field | status | typedef |", "|---|---|---|---|"]
    counts = {}
    seen_stub = {}
    for tname, struct, tt in TABLES:
        fields = struct_fields(src, struct)
        inits = []
        nreal = nstub = 0
        for ctype, fname in fields:
            key = tname + "." + fname
            if ctype.endswith("*"):  # void* pfnUnused
                inits.append("    .%s = NULL," % fname)
                md.append("| %s | %s | reserved (NULL, as in the header: unused slot) | %s |" % (tname, fname, ctype))
                continue
            td = find_typedef(src, ctype)
            if td is None:
                sys.exit("typedef not found: " + ctype)
            ret, params = td
            ret = " ".join(ret.split())
            plist = split_params(params)
            if key in real:
                used_real.add(key)
                h.append("extern %s APIENTRY agx_%s_%s(%s);" % (ret, tname, fname, ", ".join(SAL.sub("", p).strip() for p in plist)))
                inits.append("    .%s = agx_%s_%s," % (fname, tname, fname))
                md.append("| %s | %s | REAL | %s |" % (tname, fname, ctype))
                nreal += 1
                continue
            decls = [named_param(p, i) for i, p in enumerate(plist)]
            decls = [d for d in decls if d]
            sname = "agx_stub_%s_%s" % (tname, fname)
            body = ["static %s APIENTRY %s(%s)\n{" % (ret, sname, ", ".join(decls) if decls else "void")]
            names = [param_name(d) for d in decls]
            for n in names:
                body.append("    (void)%s;" % n)
            first = decls[0] if decls else ""
            isvoid = ret.strip() in ("void", "VOID")
            if isvoid and first.startswith("D3D12DDI_HCOMMANDLIST"):
                body.append("    agx_stub_cmdlist(%s, \"%s.%s\");" % (names[0], tname, fname))
            elif isvoid and first.startswith("D3D12DDI_HDEVICE") and not fname.startswith("pfnDestroy"):
                body.append("    agx_stub_device(%s, \"%s.%s\");" % (names[0], tname, fname))
            else:
                body.append("    agx_stub_log(\"%s.%s\");" % (tname, fname))
            dr = default_return(ret)
            if dr and dr.startswith("agx_zero_"):
                body.append("    %s r_;" % ret.strip())
                body.append("    memset(&r_, 0, sizeof r_);")
                body.append("    return r_;")
            elif dr:
                body.append("    return %s;" % dr)
            body.append("}\n")
            c.extend(body)
            inits.append("    .%s = %s," % (fname, sname))
            md.append("| %s | %s | STUB (%s) | %s |" % (tname, fname, "E_NOTIMPL" if ret.strip() == "HRESULT" else ("sets list error E_NOTIMPL" if first.startswith("D3D12DDI_HCOMMANDLIST") and isvoid else ("sets device error E_NOTIMPL" if isvoid and first.startswith("D3D12DDI_HDEVICE") and not fname.startswith("pfnDestroy") else "log only, returns 0/void")), ctype))
            nstub += 1
        h.append("extern const %s g_agx_%s_ddi;" % (struct, tname))
        c.append("/* %s */" % tt)
        c.append("const %s g_agx_%s_ddi = {" % (struct, tname))
        c.extend(inits)
        c.append("};\n")
        counts[tname] = (nreal, nstub, len(fields))
    missing = real - used_real
    if missing:
        sys.exit("real_ddi.txt names unknown fields: " + ", ".join(sorted(missing)))
    h.append("")
    h.append("/* generated counts: real, stub, total per table */")
    for k, (r, s, t) in counts.items():
        h.append("#define AGX_DDI_%s_REAL %d\n#define AGX_DDI_%s_STUB %d\n#define AGX_DDI_%s_TOTAL %d" % (k.upper(), r, k.upper(), s, k.upper(), t))
    h.append("\n#endif")
    with open(outdir + "/agxumd_ddi_gen.h", "w") as f:
        f.write("\n".join(h) + "\n")
    with open(outdir + "/agxumd_ddi_gen.c", "w") as f:
        f.write("\n".join(c) + "\n")
    with open(outdir + "/ddi-status.md", "w") as f:
        f.write("\n".join(md) + "\n")
    print("generated:", ", ".join("%s real=%d stub=%d total=%d" % (k, *v) for k, v in counts.items()))



# ---------------------------------------------------------------------------------------------------------------- D3D11 / DXGI tables
TABLES11 = [("d3d11", "D3DWDDM2_6DDI_DEVICEFUNCS", "WDDM 2.6 / 2.7 D3D11 device functions (d3d10umddi.h)")]
DXGI_TABLE = ("dxgi", "DXGI1_6_1_DDI_BASE_FUNCTIONS", "DXGI base functions (dxgiddi.h)")
DXGI_NULL = ("pfnReserved1", "pfnReserved2", "pfnPresentMultiplaneOverlay", "pfnPresentMultiplaneOverlay1")   # slots / no MPO caps: NULL as D3D11On12 leaves them (D3D11-UMD.md 2.2)


# D3D11 stub policy (INTEGRATION 145).  The runtime calls the setters of every stage with NULL / zero for its default state and ClearState, so an entry of a stage we do not support must not remove the device.
#   NOOP  (a): the state setters / binds of HS, DS, GS, SO and the predicate: accepted (logged once, a non-NULL bind logged once and ignored); no device error
#   OOM   (b): creates of unsupported objects: pfnSetErrorCb(E_OUTOFMEMORY), the application sees a failed create, the device stays alive
#   else  (c): a device error E_NOTIMPL (void entry with a device handle) / E_NOTIMPL (HRESULT) / log only (no device handle)
NOOP11 = re.compile(r"^pfn(Hs|Ds|Gs)Set(Shader|ShaderResources|Samplers|ConstantBuffers|ShaderWithIfaces)$|^pfnSoSetTargets$|^pfnSetPredication$")
OOM11 = re.compile(r"^pfnCreate(Geometry|Hull|Domain)Shader(WithStreamOutput)?$|^pfnCreateDeferredContext$|^pfnCreateCommandList$|^pfnCreateShaderCacheSession$")
STUB_LOG, STUB_NOTIMPL, STUB_OOM, STUB_NOOP = 0, 1, 2, 3


def noop_nonnull(fname, names):
    """C expression: does a NOOP entry's call bind something (it never can: nothing of these stages is ever created)"""
    if re.search(r"SetShader(WithIfaces)?$", fname) or fname == "pfnSetPredication":
        return "%s.pDrvPrivate != NULL" % names[1]
    if fname == "pfnSoSetTargets":
        return "agx_d3d11_any_handle(%s, %s)" % (names[3], names[1])
    return "agx_d3d11_any_handle(%s, %s)" % (names[3], names[2])


def d3d11_default_return(ret):
    r = ret.strip()
    if r in ("void", "VOID"):
        return None
    if r == "HRESULT":
        return "E_NOTIMPL"
    if r == "SIZE_T":
        return "sizeof(agx_d3d11_stub_obj)"
    if "*" in r:
        return "NULL"
    return "(%s)0" % r


def main11():
    hdr, dxgihdr, realfile, outdir = sys.argv[2:6]
    raw = read(hdr)
    raw = re.sub(r"#ifdef D3D10PSGP.*?#endif[^\n]*\n", "", raw, flags=re.S)   # rasterization-only slots of the table, compiled out by the WDK too
    src = strip_comments(raw)
    real = set(l.strip() for l in read(realfile).splitlines() if l.strip() and not l.startswith("#"))
    used = set()
    h = ["/* GENERATED by tools/gen_ddi.py --d3d11 from d3d10umddi.h / dxgiddi.h (WDK 10.0.28000.0). Do not edit. */", "#ifndef AGXUMD_DDI11_GEN_H", "#define AGXUMD_DDI11_GEN_H", "",
         "#include \"agxumd_win.h\"", "#include \"agxumd_ddi11.h\"", ""]
    c = ["/* GENERATED by tools/gen_ddi.py --d3d11 from d3d10umddi.h / dxgiddi.h (WDK 10.0.28000.0). Do not edit. */", "#include <string.h>", "#include \"agxumd_ddi11_gen.h\"", ""]
    md = ["| table | field | status | typedef |", "|---|---|---|---|"]
    pol = ["/* GENERATED by tools/gen_ddi.py --d3d11 (stub policy of INTEGRATION 145). Do not edit.  Portable: used by the host tests. */", "#ifndef AGXUMD_DDI11_POLICY_H", "#define AGXUMD_DDI11_POLICY_H", "",
           "#define AGX_D3D11_STUB_LOG 0      /* log only (counted as unimplemented), no device error */", "#define AGX_D3D11_STUB_NOTIMPL 1  /* device error E_NOTIMPL */",
           "#define AGX_D3D11_STUB_OOM 2      /* device error E_OUTOFMEMORY: a failed create, the device stays alive */", "#define AGX_D3D11_STUB_NOOP 3     /* accepted: logged once, never an error, not counted as unimplemented */",
           "", "#ifdef AGX_D3D11_POLICY_TABLE     /* the host tests define it: the table is not needed in the driver */", "typedef struct agx_d3d11_policy_row { const char *name; int mode; } agx_d3d11_policy_row;", "static const agx_d3d11_policy_row agx_d3d11_policy[] = {"]
    counts = {}
    for tname, struct, tt in TABLES11:
        fields = struct_fields(src, struct)
        inits = []
        nreal = nstub = 0
        for ctype, fname in fields:
            key = tname + "." + fname
            td = find_typedef(src, ctype)
            if td is None:
                sys.exit("typedef not found: " + ctype)
            ret, params = td
            ret = " ".join(ret.split())
            plist = split_params(params)
            if key in real:
                used.add(key)
                h.append("extern %s APIENTRY agx_%s_%s(%s);" % (ret, tname, fname, ", ".join(SAL.sub("", p).strip() for p in plist)))
                inits.append("    .%s = agx_%s_%s," % (fname, tname, fname))
                md.append("| %s | %s | REAL | %s |" % (tname, fname, ctype))
                nreal += 1
                continue
            decls = [d for d in (named_param(p, i) for i, p in enumerate(plist)) if d]
            names = [param_name(d) for d in decls]
            sname = "agx_stub_%s_%s" % (tname, fname)
            isvoid = ret in ("void", "VOID")
            first = decls[0] if decls else ""
            devfirst = first.startswith("D3D10DDI_HDEVICE")
            destroy = fname.startswith("pfnDestroy") or fname.startswith("pfnRecycleDestroy")
            c.append("static %s APIENTRY %s(%s)\n{" % (ret, sname, ", ".join(decls) if decls else "void"))
            mode = STUB_LOG
            if devfirst and not destroy:
                if NOOP11.match(fname):
                    mode = STUB_NOOP
                elif OOM11.match(fname):
                    mode = STUB_OOM
                elif isvoid:
                    mode = STUB_NOTIMPL
            if mode == STUB_NOOP and not isvoid:
                sys.exit("NOOP policy on a non-void entry: " + fname)
            c.append("    static int once_;")
            if mode == STUB_NOOP:
                c.append("    static int bound_;")
            for n in names:
                c.append("    (void)%s;" % n)
            if mode == STUB_NOOP:
                c.append("    agx_d3d11_stub_hit(%s, \"d3d11.%s\", &once_, AGX_D3D11_STUB_NOOP);" % (names[0], fname))
                c.append("    if (%s)" % noop_nonnull(fname, names))
                c.append("        agx_d3d11_stub_hit(%s, \"d3d11.%s (a non-NULL bind of an unsupported stage, ignored)\", &bound_, AGX_D3D11_STUB_NOOP);" % (names[0], fname))
            elif devfirst and not destroy:
                c.append("    agx_d3d11_stub_hit(%s, \"d3d11.%s\", &once_, %d);" % (names[0], fname, mode))
            else:
                c.append("    agx_d3d11_stub_hit_nodev(\"d3d11.%s\", &once_);" % fname)
            dr = d3d11_default_return(ret)
            if dr:
                c.append("    return %s;" % dr)
            c.append("}\n")
            inits.append("    .%s = %s," % (fname, sname))
            how = "E_NOTIMPL" if ret == "HRESULT" else ("sets device error E_NOTIMPL" if isvoid and devfirst and not destroy else "log only, returns 0/void")
            if mode == STUB_NOOP:
                how = "NOOP: accepted, logged once, no error"
            elif mode == STUB_OOM:
                how = "create refused: device error E_OUTOFMEMORY, device stays alive"
            pol.append("    { \"d3d11.%s\", %d }," % (fname, mode))
            md.append("| %s | %s | STUB (%s) | %s |" % (tname, fname, how, ctype))
            nstub += 1
        h.append("extern const %s g_agx_%s_ddi;" % (struct, tname))
        c.append("/* %s */\nconst %s g_agx_%s_ddi = {" % (tt, struct, tname))
        c.extend(inits)
        c.append("};\n")
        counts[tname] = (nreal, nstub, len(fields))
    # the DXGI base table: inline function-pointer fields "HRESULT ( __stdcall * pfnX )(ARG*);" in dxgiddi.h
    dsrc = strip_comments(read(dxgihdr))
    m = re.search(r"typedef\s+struct\s+" + DXGI_TABLE[1] + r"\s*\{(.*?)\}\s*" + DXGI_TABLE[1] + r"\s*;", dsrc, re.S)
    if not m:
        sys.exit("struct not found: " + DXGI_TABLE[1])
    tname = DXGI_TABLE[0]
    inits = []
    nreal = nstub = nnull = 0
    nfields = 0
    for fm in re.finditer(r"(\w+)\s*\(\s*__stdcall\s*\*\s*(pfn\w+)\s*\)\s*\(([^)]*)\)\s*;", m.group(1)):
        ret, fname, param = fm.group(1), fm.group(2), fm.group(3).strip()
        nfields += 1
        key = tname + "." + fname
        if fname in DXGI_NULL:
            inits.append("    .%s = NULL," % fname)
            md.append("| %s | %s | NULL (as D3D11On12 / no MPO caps) | %s |" % (tname, fname, param))
            nnull += 1
            continue
        if key in real:
            used.add(key)
            h.append("extern %s __stdcall agx_%s_%s(%s);" % (ret, tname, fname, param))
            inits.append("    .%s = agx_%s_%s," % (fname, tname, fname))
            md.append("| %s | %s | REAL | %s |" % (tname, fname, param))
            nreal += 1
            continue
        c.append("static %s __stdcall agx_stub_%s_%s(%s p0)\n{\n    static int once_;\n    (void)p0;\n    agx_d3d11_stub_hit_nodev(\"dxgi.%s\", &once_);\n    return E_NOTIMPL;\n}\n" % (ret, tname, fname, param, fname))
        inits.append("    .%s = agx_stub_%s_%s," % (fname, tname, fname))
        md.append("| %s | %s | STUB (E_NOTIMPL) | %s |" % (tname, fname, param))
        nstub += 1
    h.append("extern const %s g_agx_dxgi11_ddi;" % DXGI_TABLE[1])
    c.append("/* %s */\nconst %s g_agx_dxgi11_ddi = {" % (DXGI_TABLE[2], DXGI_TABLE[1]))
    c.extend(inits)
    c.append("};\n")
    counts[tname] = (nreal, nstub + nnull, nfields)
    missing = real - used
    if missing:
        sys.exit("real_ddi11.txt names unknown fields: " + ", ".join(sorted(missing)))
    h.append("")
    for k, (r, s_, t) in counts.items():
        h.append("#define AGX_DDI11_%s_REAL %d\n#define AGX_DDI11_%s_STUB %d\n#define AGX_DDI11_%s_TOTAL %d" % (k.upper(), r, k.upper(), s_, k.upper(), t))
    h.append("\n#endif")
    pol.append("};")
    pol.append("#endif")
    pol.append("")
    pol.append("#endif")
    with open(outdir + "/agxumd_ddi11_policy.h", "w") as f:
        f.write("\n".join(pol) + "\n")
    with open(outdir + "/agxumd_ddi11_gen.h", "w") as f:
        f.write("\n".join(h) + "\n")
    with open(outdir + "/agxumd_ddi11_gen.c", "w") as f:
        f.write("\n".join(c) + "\n")
    with open(outdir + "/ddi11-status.md", "w") as f:
        f.write("\n".join(md) + "\n")
    print("generated:", ", ".join("%s real=%d stub/null=%d total=%d" % (k, *v) for k, v in counts.items()))


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "--d3d11":
        main11()
    else:
        main()
