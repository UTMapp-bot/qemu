i386_ss.add(when: 'CONFIG_TCG', if_true: files(
  'access.c',
  'bpt_helper.c',
  'cc_helper.c',
  'excp_helper.c',
  'fpu_helper.c',
  'int_helper.c',
  'mem_helper.c',
  'misc_helper.c',
  'mpx_helper.c',
  'seg_helper.c',
  'tcg-cpu.c',
  'translate.c'), if_false: files('tcg-stub.c'))

if hvdbt_framework.found()
  subdir('hvdbt')
endif

subdir('system')
subdir('user')

if get_option('tcg_threaded_interpreter')
  i386_ss.add(when: 'CONFIG_TCG', if_true: files('string_helper.c'))

  # Builds with RCG (see docs/devel/tcg-rcg.rst) generate its gadgets and the
  # table that rcg.c.inc picks them from, for each of the two targets. The
  # list must match GADGET_FILES in rcg-gen.py. That also reads rcg-test.h,
  # hence its dependency.
  rcg_files = ['add', 'sub', 'and', 'or', 'xor', 'cmp', 'test', 'adc', 'sbb',
               'mov', 'other', 'shift', 'mul', 'bt', 'jcc', 'setcc', 'cmov',
               'fused', 'sse', 'vfp', 'vex']
  foreach target, names : {'x86_64': ['rcg-table.c.inc', 'rcg_gadgets_@0@.c'],
                           'i386': ['rcg-table-i386.c.inc',
                                    'rcg_gadgets_i386_@0@.c']}
    rcg_outputs = [names[0]]
    foreach f : rcg_files
      rcg_outputs += names[1].format(f)
    endforeach
    rcg_gadgets = custom_target('rcg-gadgets-' + target,
                                output: rcg_outputs,
                                input: files('rcg-gen.py'),
                                depend_files: [rcg_modules, files(
                                  meson.project_source_root() / 'tests' /
                                  'tcg' / 'x86_64' / 'system' /
                                  'rcg-test.h')],
                                command: [python, '@INPUT@', '--target',
                                          target, '--gadgets', '@OUTDIR@'])
    i386_ss.add(when: ['CONFIG_TCG', 'TARGET_' + target.to_upper()],
                if_true: rcg_gadgets)
  endforeach
endif
