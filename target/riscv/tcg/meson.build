if 'CONFIG_TCG' not in config_all_accel
  subdir_done()
endif

riscv_ss.add(files(
  'bitmanip_helper.c',
 'cpu_helper.c',
  'csr.c',
  'crypto_helper.c',
  'fpu_helper.c',
  'm128_helper.c',
  'op_helper.c',
  'translate.c',
  'tcg-cpu.c',
  'vcrypto_helper.c',
  'vector_helper.c',
  'vector_internals.c',
  'xsf_helper.c',
  'zce_helper.c'))


riscv_system_ss.add(files(
  'debug.c',
  'mips_csr.c',
  'pmp.c',
  'pmu.c',
  'th_csr.c',
))

# RCG's gadgets for TCTI, and rcg-table.c.inc, the table rcg.c.inc picks them
# from. The files must match RISCV.files in rcg-gen.py.
if get_option('tcg_threaded_interpreter')
  riscv_ss.add(when: 'TARGET_RISCV64', if_true:
    custom_target('rcg-gadgets-riscv',
                  output: ['rcg-table.c.inc', 'rcg_gadgets_int.c',
                           'rcg_gadgets_mem.c', 'rcg_gadgets_fp.c',
                           'rcg_gadgets_pair.c'],
                  input: files('rcg-gen.py'),
                  depend_files: rcg_modules,
                  command: [python, '@INPUT@', '--gadgets', '@OUTDIR@']))
endif
