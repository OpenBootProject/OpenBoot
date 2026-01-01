# agx3c: Mesa NIR -> AGX3 back end, standalone build against a prebuilt Mesa build dir (tools/agx3c/build-mesa.sh), out of tree:
#   meson setup ./scratch/agx3c-scratch-s7/meson-build tools/agx3c -Dmesa_build=./scratch/agx3c-build/mesa -Dmesa_src=./scratch/mesa
#   ninja -C ./scratch/agx3c-scratch-s7/meson-build            -> agx3c, agx3c_dump
# For the move into a Mesa tree (src/asahi/agx3c) use meson.mesa.build instead of this file (see docs/TOOLCHAIN.md "meson").
project('agx3c', 'c', version : '0.7.0', meson_version : '>= 1.0',
        default_options : ['c_std=gnu11', 'warning_level=1', 'buildtype=debug'])

fs = import('fs')
cc = meson.get_compiler('c')
mesa_src = get_option('mesa_src')
mesa_build = get_option('mesa_build')
flags_mk = mesa_build / 'agx3c_flags.mk'
if not fs.exists(flags_mk)
  error('@0@ is missing: run tools/agx3c/build-mesa.sh (or pass -Dmesa_build=)'.format(flags_mk))
endif

# the include paths and defines of Mesa's own NIR objects (written by build-mesa.sh from compile_commands.json)
agx_cargs = []
foreach tok : fs.read(flags_mk).split('\n')[0].split(' ')
  t = tok.strip('\'')
  if t.startswith('-I') or t.startswith('-D')
    agx_cargs += t
  endif
endforeach
agx_cargs += ['-ffp-contract=off', '-Wno-unused-parameter', '-Wno-error',
              '-I' + mesa_src / 'src/compiler/spirv']

b = mesa_build / 'src'
mesa_libs = [b / 'compiler/spirv/libvtn.a', b / 'compiler/nir/libnir.a', b / 'compiler/libcompiler.a', b / 'util/libmesa_util.a',
             b / 'util/libmesa_util_clflush.a', b / 'util/libmesa_util_clflushopt.a', b / 'util/libmesa_util_simd.a',
             b / 'util/blake3/libblake3.a', b / 'c11/impl/libmesa_util_c11.a']
foreach l : mesa_libs
  if not fs.exists(l)
    error('@0@ is missing: run tools/agx3c/build-mesa.sh'.format(l))
  endif
endforeach
dep_m = cc.find_library('m')
dep_z = dependency('zlib')
dep_thread = dependency('threads')
dep_spirv_tools = [cc.find_library('SPIRV-Tools-opt'), cc.find_library('SPIRV-Tools'), cc.find_library('SPIRV-Tools-link'), cc.find_library('stdc++')]
agx_link = ['-Wl,--start-group'] + mesa_libs + ['-Wl,--end-group']

repo_root = get_option('repo_root')
if repo_root == ''
  repo_root = meson.current_source_dir() / '../..'
endif
python = find_program('python3')
ra_domains = custom_target('agx3_ra_domains',
  input : 'be/gen_ra_domains.py',
  output : ['agx3_ra_domains.h', 'ra_domains.json'],
  command : [python, '@INPUT@', '@OUTPUT0@', '@OUTPUT1@'],
  env : {'PYTHONPATH' : repo_root, 'PYTHONDONTWRITEBYTECODE' : '1'},
  depend_files : files('enc/data/agx3-encodings.tsv', 'enc/data/agx3-encodings.forms.tsv', 'enc/data/agx3-encodings.verify.tsv', 'enc/table.py'))

# one list per directory; tests/test_s7_meson.py checks that these cover every .c file
kernel_src = files(
  'kernels/agx3c_io.c', 'kernels/k01_copy.c', 'kernels/k02_addimm.c', 'kernels/k03_hash.c', 'kernels/k04_shifts.c', 'kernels/k05_float.c', 'kernels/k06_conv.c',
  'kernels/k07_select.c', 'kernels/k08_if.c', 'kernels/k09_ifelse.c', 'kernels/k10_loop.c', 'kernels/k11_continue.c', 'kernels/k12_nested.c', 'kernels/k13_args.c',
  'kernels/k14_vec.c', 'kernels/k15_shared.c', 'kernels/k16_divide.c', 'kernels/k17_buf8.c', 'kernels/k18_subword.c', 'kernels/k19_grid2d.c', 'kernels/k20_ids3d.c',
  'kernels/k21_atomics.c', 'kernels/k22_bools.c', 'kernels/k23_spill1.c', 'kernels/k24_spill_many.c', 'kernels/k25_spill_loop.c', 'kernels/k26_spill_div.c',
  'kernels/k27_args.c', 'kernels/k28_args_usrc.c', 'kernels/k29_args12.c', 'kernels/k30_args_bufs.c', 'kernels/registry.c')
nir_common = files('nir/agx3c_pipeline.c', 'nir/agx3c_lower_continue.c', 'nir/agx3c_eval.c', 'nir/agx3c_lower_idiv.c', 'nir/agx3c_fix_bool_consts.c', 'nir/agx3c_lower_constarr.c', 'nir/agx3c_lower_typed_buf.c', 'nir/agx3c_spirv.c')
nir_dump = files('nir/agx3c_dump.c')
be_src = files(
  'be/agx3_cf.c', 'be/agx3_ir.c', 'be/agx3_isel.c', 'be/agx3_lastuse.c', 'be/agx3_live.c', 'be/agx3_peep.c', 'be/agx3_print.c', 'be/agx3_ra.c', 'be/agx3_spill.c',
  'be/agx3_frag.c', 'be/agx3_table.c', 'be/agx3_waits.c', 'be/agx3c_extra.c', 'be/agx3c_extra_cf.c', 'be/agx3c_extra_s5.c', 'be/agx3c_extra_s6.c', 'be/agx3c_frag.c', 'be/agx3c_main.c', 'be/agx3c_s4.c')

inc = include_directories('be', 'kernels', 'nir')
deps = [dep_m, dep_z, dep_thread] + dep_spirv_tools

executable('agx3c', be_src + kernel_src + nir_common, ra_domains,
           include_directories : inc, c_args : agx_cargs, link_args : agx_link, dependencies : deps)
executable('agx3c_dump', kernel_src + nir_common + nir_dump,
           include_directories : inc, c_args : agx_cargs, link_args : agx_link, dependencies : deps)
