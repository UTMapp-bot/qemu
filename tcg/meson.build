if not have_tcg
   subdir_done()
endif

tcg_ss = ss.source_set()

tcg_ss.add(files(
  'optimize.c',
  'region.c',
  'tcg.c',
  'tcg-common.c',
  'tcg-op.c',
  'tcg-op-ldst.c',
  'tcg-op-gvec.c',
  'tcg-op-vec.c',
))

if get_option('tcg_interpreter')
  libffi = dependency('libffi', version: '>=3.0', required: true,
                      method: 'pkg-config')
  tcg_ss.add(libffi)
  tcg_ss.add(files('tci.c'))
endif

tcg_ss.add(when: libdw, if_true: files('debuginfo.c'))
if host_os == 'linux'
  tcg_ss.add(files('perf.c'))
endif

if get_option('tcg_threaded_interpreter')
  tcg_ss.add(files('tcg-inline-fp.c'))

  # The gadgets TCTI dispatches through are generated, a few collections of
  # them to a file so that the compile parallelises. The list must match what
  # tcti-gadget-gen.py writes.
  tcti_collections = [
    'misc', 'setcond', 'brcond', 'compare', 'mov',
    'load_unsigned', 'load_signed', 'store',
    'arithmetic', 'logical', 'bitwise', 'extension', 'byteswap',
    'qemu_ld_a32', 'qemu_ld_a64', 'qemu_ld_ord_a32', 'qemu_ld_ord_a64',
    'qemu_st_a32', 'qemu_st_a64', 'qemu_st_ord_a32', 'qemu_st_ord_a64',
    'qemu_ldst_i128',
    'simd_base', 'simd_arithmetic', 'simd_logical', 'simd_immediate',
  ]
  tcti_sources = ['tcti_gadgets.h']
  foreach c : tcti_collections
    tcti_sources += ['tcti_@0@_gadgets.c'.format(c),
                     'tcti_@0@_gadgets.h'.format(c)]
  endforeach
  tcti_memory = files('@0@/tcti_memory.py'.format(tcg_arch))
  # What the targets' RCG generators import: see docs/devel/tcg-rcg.rst.
  rcg_modules = [tcti_memory, files('@0@/rcg.py'.format(tcg_arch))]
  tcg_ss.add(custom_target('tcti-gadgets',
                           output: tcti_sources,
                           input: '@0@/tcti-gadget-gen.py'.format(tcg_arch),
                           depend_files: tcti_memory,
                           command: [python, '@INPUT@', '@OUTDIR@'],
                           build_by_default: false))
endif

user_ss.add_all(tcg_ss)
system_ss.add_all(tcg_ss)
