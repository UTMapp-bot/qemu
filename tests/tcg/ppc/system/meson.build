# mmu-switch and slb-switch test address translation. The others are of RCG's gadgets, which
# run PowerPC instructions under TCTI, so they need a build with it. Their cases
# come from the tables the gadgets are made from, and what they do must be what
# TCG does without them. 32-bit and 64-bit CPUs run the same tests on different
# machines: see rcg-test.h.
minilib_dir = meson.current_source_dir() / '..' / '..' / 'minilib'
minilib_printf = files(minilib_dir / 'printf.c')[0]
link_script = files('kernel.ld')[0]
boot = files('boot.S')[0]

rcg_machines = {
  'ppc': {
    'cflags': ['-m32', '-mcpu=750'],
    'qemu_args': ['-M', '40p', '-m', '128', '-device', 'isa-serial,chardev=out',
                  '-device', 'pvpanic-pci,addr=4,events=5'],
    # The CPUs with AltiVec, and the others
    'cpus': {'7400': true, '750': false},
  },
  'ppc64': {
    # The firmware's place takes no ELF file.
    'cflags': ['-m64', '-mbig-endian', '-mabi=elfv2', '-mcpu=970',
               '-mno-altivec', '-Wl,--oformat=binary'],
    'qemu_args': ['-M', 'pseries', '-m', '256',
                  '-device', 'spapr-vty,chardev=out'],
    'cpus': {'970mp': true, 'POWER9': true},
  },
}

foreach target, machine : rcg_machines
  if 'qemu-system-' + target not in emulators
    continue
  endif

  cflags = ['-nostdlib', '-ffreestanding', '-msoft-float', '-O1',
            machine['cflags'],
            '-I', minilib_dir, '-I', meson.current_build_dir(),
            minilib_printf, boot,
            '-Wl,-T', link_script, '-Wl,--build-id=none',
            '-Wl,--no-warn-rwx-segments', '-lgcc']
  machine_args = ['-nodefaults', '-display', 'none', machine['qemu_args'],
                  '-chardev', 'stdio,id=out', '-accel', 'tcg',
                  '-action', 'panic=exit-failure']

  tests = []
  if target == 'ppc'
    tests += {'mmu-switch.c': {
      'cflags': [cflags],
      'qemu_args': [machine_args, '-cpu', '7400', '-bios'],
    }}
  elif config_all_devices.has_key('CONFIG_POWERMAC_G5')
    # 32-bit code for a 64-bit CPU
    tests += {'slb-switch.c': {
      'cflags': ['-nostdlib', '-ffreestanding', '-msoft-float', '-O1',
                 rcg_machines['ppc']['cflags'], '-DRCG_POWERMAC_G5',
                 '-I', minilib_dir, '-I', meson.current_build_dir(),
                 minilib_printf, boot,
                 '-Wl,-T', link_script, '-Wl,--build-id=none',
                 '-Wl,--no-warn-rwx-segments', '-lgcc'],
      'qemu_args': ['-M', 'powermac7_3', '-nodefaults', '-display', 'none',
                    '-device', 'pvpanic-pci,bus=pci.0,addr=4,events=5',
                    '-device', 'pci-serial,bus=pci.0,addr=5,chardev=out',
                    '-chardev', 'stdio,id=out', '-accel', 'tcg',
                    '-action', 'panic=exit-failure', '-bios'],
    }}
  endif

  if get_option('tcg_threaded_interpreter')
    rcg_gen = files('../../../../target/ppc/rcg-gen.py')
    prog_rcg_diff = find_program('../../scripts/rcg-diff.sh')
    rcg_dir = meson.current_build_dir() / target
    rcg_headers = []
    foreach cases : ['insns', 'vec']
      name = 'rcg-@0@-@1@.h'.format(cases, target)
      rcg_headers += custom_target(name, input: rcg_gen, output: name,
                                   depend_files: rcg_modules,
                                   command: [python, '@INPUT@', '--target',
                                             target, '--check', '--tests',
                                             cases, '@OUTPUT@'])
    endforeach

    built = []
    foreach cpu, altivec : machine['cpus']
      foreach name, args : {'rcg-insns': [], 'rcg-random': [], 'rcg-vec': [],
                            # Without chaining, the gadgets of branches that
                            # leave the jump to others run.
                            'rcg-insns-nochain': ['-d', 'nochain']}
        if name == 'rcg-vec' and not altivec
          continue
        endif
        exe = name.replace('-nochain', '')
        setup = {
          'test_name': name + '-' + cpu,
          'qemu_args': [machine_args, '-cpu', cpu, args, '-bios'],
          'wrapper': [prog_rcg_diff],
          'timeout': 600,
        }
        if exe not in built
          setup += {'cflags': [cflags], 'depends': rcg_headers}
          built += exe
        endif
        tests += {exe + '.c': setup}
      endforeach
    endforeach
  endif

  if tests.length() == 0
    continue
  endif

  tcg_tests += {
    target + '-softmmu': {
      'cc': 'powerpc64-linux-gnu-gcc',
      'cc_alt': [target + '-elf-gcc'],
      'cc_dockerfile': 'debian-all-test-cross',
      'folder': 'ppc/system',
      'gdb_arch': target == 'ppc' ? 'powerpc:common' : 'powerpc:common64',
      'qemu': emulators['qemu-system-' + target],
      'tests': tests,
    }
  }
endforeach
