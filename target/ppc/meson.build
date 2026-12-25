ppc_ss = ss.source_set()
ppc_ss.add(files(
  'cpu-models.c',
  'cpu.c',
  'cpu_init.c',
  'excp_helper.c',
  'gdbstub.c',
  'helper_regs.c',
))

ppc_ss.add(when: 'CONFIG_TCG', if_true: files(
  'dfp_helper.c',
  'fpu_helper.c',
  'int_helper.c',
  'mem_helper.c',
  'misc_helper.c',
  'tcg-excp_helper.c',
  'timebase_helper.c',
  'translate.c',
  'power8-pmu.c',
))

ppc_ss.add(libdecnumber)

gen = [
  decodetree.process('insn32.decode',
                     extra_args: '--static-decode=decode_insn32'),
  decodetree.process('insn64.decode',
                     extra_args: ['--static-decode=decode_insn64',
                                  '--insnwidth=64']),
]
ppc_ss.add(when: 'CONFIG_TCG', if_true: gen)

# Builds with RCG (see include/tcg/rcg.h) generate its gadgets, and the table
# that translate/rcg.c.inc picks them from. The lists of files must match those
# in rcg-gen.py.
if get_option('tcg_threaded_interpreter')
  rcg_ppc = {}
  foreach t, files_of_t : {'ppc': ['ppc_int', 'ppc_mem', 'ppc_fp', 'ppc_vec'],
                           'ppc64': ['ppc64_int', 'ppc64_mem',
                                     'ppc64_fp', 'ppc64_vec']}
    rcg_outputs = ['rcg-table-@0@.c.inc'.format(t)]
    foreach f : files_of_t
      rcg_outputs += 'rcg_gadgets_@0@.c'.format(f)
    endforeach
    rcg_ppc += {t: custom_target('rcg-gadgets-' + t,
                                 output: rcg_outputs,
                                 input: files('rcg-gen.py'),
                                 depend_files: rcg_modules,
                                 command: [python, '@INPUT@', '--target', t,
                                           '--gadgets', '@OUTDIR@'])}
  endforeach
  ppc_ss.add(when: 'TARGET_PPC64', if_true: rcg_ppc['ppc64'],
             if_false: rcg_ppc['ppc'])
endif

ppc_user_ss = ss.source_set()
ppc_user_ss.add(files(
  'user_only_helper.c',
))

ppc_system_ss = ss.source_set()
ppc_system_ss.add(files(
  'arch_dump.c',
  'machine.c',
  'mmu-hash32.c',
  'mmu-booke.c',
  'mmu_common.c',
  'monitor.c',
  'ppc-qmp-cmds.c',
))
ppc_system_ss.add(when: 'CONFIG_TCG', if_true: files(
  'mmu_helper.c',
), if_false: files(
  'tcg-stub.c',
))
ppc_system_ss.add(when: 'CONFIG_KVM', if_true: files('kvm.c'))

ppc_system_ss.add(when: 'TARGET_PPC64', if_true: files(
  'compat.c',
  'mmu-book3s-v3.c',
  'mmu-hash64.c',
  'mmu-radix64.c',
))

target_arch += {'ppc': ppc_ss}
target_user_arch += {'ppc': ppc_user_ss}
target_system_arch += {'ppc': ppc_system_ss}
