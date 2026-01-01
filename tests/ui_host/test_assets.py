# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import ast, pathlib, re, subprocess, sys, zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ui"))
SRC = ROOT / "openboot" / "src"


def _generated():
    import gen_ui_assets
    return gen_ui_assets.generate(SRC)


def test_header_compiles():
    _generated()
    probe = SRC.parent / "build" / "probe_assets.c"
    probe.parent.mkdir(exist_ok=True)
    probe.write_text('#include "ui_assets.h"\nint f(void){return UIF_COUNT+UII_COUNT+(int)sizeof(ui_fonts[0]);}\n')
    for f in ("probe_assets.c", "../src/ui_assets.c"):
        r = subprocess.run(["clang", "-fsyntax-only", "-ffreestanding", "-DUI_HOST", f"-I{SRC}", "-Wall", "-Werror",
                            str(probe.parent / f)], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr


def test_crc_matches():
    _generated()
    text = (SRC / "ui_assets.c").read_text()
    blob = b""
    m = re.search(r"const u8 ui_a8\[\] = \{([^}]*)\};", text)
    blob = bytes(int(x, 16) for x in m.group(1).replace("\n", " ").split(",") if x.strip())
    crc = int(re.search(r"const u32 ui_assets_crc = 0x([0-9a-f]+);", text).group(1), 16)
    assert crc == zlib.crc32(blob) & 0xFFFFFFFF
    assert len(blob) > 1000


def _strings(path):
    tree = ast.parse(path.read_text())
    doc_nodes = set()
    for n in ast.walk(tree):
        if isinstance(n, (ast.Module, ast.FunctionDef)) and n.body and isinstance(n.body[0], ast.Expr) \
                and isinstance(getattr(n.body[0], "value", None), ast.Constant):
            doc_nodes.add(id(n.body[0].value))
    for n in ast.walk(tree):
        if isinstance(n, ast.Constant) and isinstance(n.value, str) and id(n) not in doc_nodes:
            yield n.value


def test_charset_covers_mock_text():
    import gen_ui_assets
    cs = set(gen_ui_assets.UI_CHARSET)
    used = set()
    for p in (ROOT / "tools/ui/fixtures.py", ROOT / "tools/ui/mock.py"):
        for s in _strings(p):
            used |= set(s)
    missing = sorted(c for c in used - cs if ord(c) > 0x7e or (ord(c) < 0x20 and c != "\n"))
    assert not missing, f"characters not in UI_CHARSET: {missing!r}"


def test_glyph_metrics_match_pillow():
    import gen_ui_assets, uikit
    fonts = gen_ui_assets.build_fonts()
    f = next(x for x in fonts if x["id"] == "UIF_SANS14_M")
    adv64 = f["glyphs"][gen_ui_assets.UI_CHARSET.index("M")]["adv64"]
    ref = uikit.font("Inter-Medium", 14).getlength("M")
    assert abs(adv64 / 64 - ref) <= 1 / 64  # fractional advance kept in 1/64 px (monospace text must not drift)


def test_icons_cover_mock_calls():
    import gen_ui_assets
    baked = {(i["name"], i["size"]) for i in gen_ui_assets.ICON_SET}
    tree = ast.parse((ROOT / "tools/ui/mock.py").read_text())
    for n in ast.walk(tree):
        if isinstance(n, ast.Call) and getattr(n.func, "id", "") == "icon" and len(n.args) >= 5:
            name, size = n.args[1], n.args[4]
            if isinstance(name, ast.Constant) and isinstance(size, ast.Constant):
                assert (name.value, size.value) in baked, (name.value, size.value)


def test_every_mock_font_request_snaps_to_a_baked_set():
    import gen_ui_assets, uikit
    baked = {(f["family"], f["size"], f["weight"]) for f in gen_ui_assets.FONT_SET}
    tree = ast.parse((ROOT / "tools/ui/mock.py").read_text())
    seen = 0
    for n in ast.walk(tree):
        if isinstance(n, ast.Call) and getattr(n.func, "id", "") in ("sans", "disp", "mono") and n.args \
                and isinstance(n.args[0], ast.Constant):
            fam = n.func.id
            weights = ["Medium" if fam == "sans" else "SemiBold" if fam == "disp" else "Regular"]
            for a in n.args[1:] + [k.value for k in n.keywords]:
                if isinstance(a, ast.Constant):
                    weights = [a.value]
            for w in weights:
                assert (fam,) + uikit.snap(fam, n.args[0].value, w) in baked, (fam, n.args[0].value, w)
                seen += 1
    assert seen > 40


def test_snap_is_nearest_with_ties_up():
    import uikit
    assert uikit.snap("sans", 10.5, "Medium") == (11, "Medium")
    assert uikit.snap("sans", 12.5, "Medium") == (13, "Medium")
    assert uikit.snap("sans", 15, "SemiBold") == (16, "SemiBold")
    assert uikit.snap("disp", 19, "SemiBold") == (20, "SemiBold")


BAD_RELOCS = ("R_AARCH64_ABS64", "R_AARCH64_ABS32", "GOT", "GLOB_DAT", "RELATIVE", "TLS")


def _device_objects():
    obj_dir = SRC.parent / "build" / "ui_dev"
    obj_dir.mkdir(parents=True, exist_ok=True)
    # ui_fallback.c includes src/dbg/dbg_config.h, which includes the firmware tree's generated build/dbg_cfg.h
    subprocess.run(["make", "-C", str(SRC.parent), "build/dbg_cfg.h"], check=True, capture_output=True)
    inc = subprocess.run(["clang", "--target=aarch64-linux-gnu", "-print-file-name=include"], capture_output=True,
                         text=True).stdout.strip()
    objs = []
    for f in sorted(SRC.glob("ui_*.c")):
        if f.name == "ui_mtp_probe.c":
            continue  # MTP/ADT/DART firmware seam, not a renderer: the renderer-only rules do not apply
        o = obj_dir / (f.stem + ".o")
        r = subprocess.run(["clang", "--target=aarch64-linux-gnu", "-O2", "-Wall", "-ffreestanding", "-fno-builtin",
                            "-fno-jump-tables", "-fpic", "-fno-PIE", "-mstrict-align", "-march=armv8.2-a",
                            "-mgeneral-regs-only", "-fno-stack-protector", "-ffunction-sections",
                            "-fdata-sections", "-nostdinc", "-isystem", inc, "-isystem", str(SRC.parent / "sysinc"),
                            f"-I{SRC}", "-c", str(f), "-o", str(o)], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        objs.append(o)
    return objs


def test_device_objects_have_no_absolute_pointer_relocations():
    """Pre-applied absolute pointers are stale at the KC VA slide: UI code and
    data must be PC-relative only (hidden visibility, offsets instead of pointers in tables)."""
    _generated()
    for o in _device_objects():
        out = subprocess.run(["llvm-readelf", "-r", str(o)], capture_output=True, text=True).stdout
        bad = [l for l in out.splitlines() if any(b in l for b in BAD_RELOCS)]
        assert not bad, f"{o.name}: {bad[:3]}"


def test_device_objects_use_no_libc_and_live_in_boot_exec():
    _generated()
    for o in _device_objects():
        und = subprocess.run(["llvm-nm", "-u", str(o)], capture_output=True, text=True).stdout.split()
        und = [u for u in und if u != "U"]
        assert not [u for u in und if u in ("memset", "memcpy", "memmove", "strlen", "strcmp")], (o.name, und)
        secs = subprocess.run(["llvm-objdump", "-h", str(o)], capture_output=True, text=True).stdout
        for line in secs.splitlines():
            parts = line.split()
            if len(parts) > 2 and parts[1].startswith(".text") and int(parts[2], 16) > 0:
                raise AssertionError(f"{o.name}: code outside .boot_exec: {parts[1]}")
