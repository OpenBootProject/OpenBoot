#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Idempotent minimal out-of-tree Mesa build that yields libnir (+ libcompiler, libmesa_util,
# libvtn, generated headers) for tools/agx3c. Never writes into the Mesa source tree.
set -euo pipefail

MESA_SRC=${MESA_SRC:-./scratch/mesa}
MESA_BUILD=${MESA_BUILD:-./scratch/agx3c-build/mesa}
VENV=${VENV:-./scratch/agx3c-venv}
PINNED=4b2e064a95b393f1df93a88fd81833b9ba067d2d

export PATH="$VENV/bin:$PATH"
export PYTHONDONTWRITEBYTECODE=1   # keep python from writing __pycache__ into $MESA_SRC

[ -x "$VENV/bin/meson" ] || { echo "missing venv $VENV (python3 -m venv $VENV; $VENV/bin/pip install meson ninja mako packaging pyyaml)" >&2; exit 2; }
[ -d "$MESA_SRC" ] || { echo "missing Mesa source $MESA_SRC" >&2; exit 2; }

head=$(git --no-optional-locks -C "$MESA_SRC" rev-parse HEAD)
[ "$head" = "$PINNED" ] || echo "warning: Mesa HEAD $head differs from pinned $PINNED" >&2

# Why -Dopengl=true + softpipe: libnir is only built for real when with_gfx_compute is set
# (src/compiler/nir/meson.build: with_nir_headers_only), which needs OpenGL, Vulkan or CLC.
# OpenGL needs a gallium or dri build to survive; softpipe is the cheapest and needs no LLVM.
# Nothing of softpipe/glsl is compiled: only the ninja targets below are built.
OPTS=(-Dgallium-drivers=softpipe -Dvulkan-drivers= -Dplatforms= -Dopengl=true
      -Dgles1=disabled -Dgles2=disabled -Dglx=disabled -Degl=disabled -Dgbm=disabled
      -Dllvm=disabled -Dxmlconfig=disabled -Dzstd=disabled -Dtools= -Dbuildtype=debug)
TARGETS=(src/compiler/nir/libnir.a src/compiler/libcompiler.a src/util/libmesa_util.a
         src/compiler/spirv/libvtn.a src/c11/impl/libmesa_util_c11.a src/util/blake3/libblake3.a
         src/util/libmesa_util_simd.a src/util/libmesa_util_clflush.a src/util/libmesa_util_clflushopt.a
         src/compiler/spirv/spirv2nir)

T_START=$(date +%s)
stamp="$MESA_BUILD/agx3c-stamp"
want="$head ${OPTS[*]}"
if [ ! -f "$MESA_BUILD/build.ninja" ]; then
  meson setup "$MESA_BUILD" "$MESA_SRC" "${OPTS[@]}"
  echo "$want" > "$stamp"
elif [ "$(cat "$stamp" 2>/dev/null || true)" != "$want" ]; then
  meson setup --wipe "$MESA_BUILD" "$MESA_SRC" "${OPTS[@]}"
  echo "$want" > "$stamp"
fi

t0=$(date +%s)
ninja -C "$MESA_BUILD" "${TARGETS[@]}"
t1=$(date +%s)
T_ALL=$(( $(date +%s) - T_START ))

# compiler flags for our own sources: taken from the NIR compile command, made absolute
"$VENV/bin/python" - "$MESA_BUILD" <<'PY'
import json, shlex, sys, os
b = sys.argv[1]
cc = json.load(open(os.path.join(b, 'compile_commands.json')))
cmd = next(e['command'] for e in cc if e['file'].endswith('compiler/nir/nir_builder.c'))
out, skip = [], False
for t in shlex.split(cmd)[1:]:
    if skip: skip = False; continue
    if t in ('-o', '-MQ', '-MF'): skip = True; continue
    if t in ('-c', '-MD', '-fdiagnostics-color=always') or t.endswith('nir_builder.c') or t.startswith('-Isrc/compiler/nir/libnir'): continue
    if t.startswith('-I'):
        t = '-I' + os.path.normpath(os.path.join(b, t[2:]))
    out.append(t)
# our code is not Mesa: drop strict diagnostics that only make sense for Mesa's tree
out = [t for t in out if not t.startswith('-Werror')]
with open(os.path.join(b, 'agx3c_flags.mk'), 'w') as f:
    f.write('NIR_CFLAGS := ' + ' '.join(shlex.quote(t) for t in out) + '\n')
PY
info="$MESA_BUILD/agx3c-build-info.txt"
# keep the numbers of the last real build when this run had nothing to do
if [ "$T_ALL" -gt 1 ] || [ ! -f "$info" ]; then
cat > "$info" <<INFO
mesa_commit=$head
meson=$(meson --version) ninja=$(ninja --version) cc=$(cc -dumpfullversion)
configure_and_build_seconds=$T_ALL ninja_seconds=$((t1 - t0))
build_dir_size=$(du -sh "$MESA_BUILD" | cut -f1)
INFO
fi
if [ -n "$(git --no-optional-locks -C "$MESA_SRC" status --porcelain)" ]; then
  echo "WARNING: $MESA_SRC shows modifications" >&2
fi
echo "ok: $MESA_BUILD ($(cat "$info" | tr '\n' ' '))"
