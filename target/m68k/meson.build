m68k_ss = ss.source_set()
m68k_ss.add(files(
  'cpu.c',
  'fpu_helper.c',
  'helper.c',
  'op_helper.c',
  'softfloat.c',
  'translate.c',
))

# Builds with RCG (see include/tcg/rcg.h) generate its gadgets, and the table
# that rcg.c.inc picks them from. The list of files must match that in
# rcg-gen.py.
if get_option('tcg_threaded_interpreter')
  rcg_outputs = ['rcg-table.c.inc']
  foreach f : ['m68k_int', 'm68k_mem', 'm68k_move', 'm68k_stack']
    rcg_outputs += 'rcg_gadgets_@0@.c'.format(f)
  endforeach
  m68k_ss.add(custom_target('rcg-gadgets-m68k',
                            output: rcg_outputs,
                            input: files('rcg-gen.py'),
                            depend_files: rcg_modules,
                            command: [python, '@INPUT@', '--gadgets',
                                      '@OUTDIR@']))
endif

m68k_user_ss = ss.source_set()
m68k_user_ss.add(files('gdbstub.c'))

m68k_common_system_ss = ss.source_set()
m68k_common_system_ss.add(files('gdbstub.c'))

m68k_system_ss = ss.source_set()
m68k_system_ss.add(files(
  'monitor.c'
))
m68k_system_ss.add(when: ['CONFIG_SEMIHOSTING'],
  if_true: files('m68k-semi.c'),
  if_false: files('semihosting-stub.c')
)

target_arch += {'m68k': m68k_ss}
target_user_arch += {'m68k': m68k_user_ss}
target_system_arch += {'m68k': m68k_system_ss}
target_common_system_arch += {'m68k': m68k_common_system_ss}
