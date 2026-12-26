tests = []

# Multi arch tests are not supported
# tests += tcg_tests['multiarch-softmmu']['tests']

link_script = files('../semihost.ld')[0]
cflags = ['-nostdlib',
          '-ffreestanding',
          '-Wa,--noexecstack',
          '-Wl,-T', link_script]
qemu_args = ['-M', 'virt',
             '-display', 'none',
             '-serial', 'stdio',
             '-semihosting',
             '-bios']

setup = {'cflags': cflags, 'qemu_args': qemu_args}

tests += {
  'doubletrap.S': setup + {'plugin_test': {'plugin': 'discons'}},
  'interruptedmemory.S': setup + {'plugin_test': {'plugin': 'discons'}},
  'issue1060.S': setup,
  'test-mepc-masking.S': setup,
  'test-csr-interrupts.S': setup,
  'test-crc32.S': setup + {'qemu_args': ['-cpu', 'rv64,xlrbr=true', qemu_args]},
  'test-minstret-ecall.S': setup + {'qemu_args': ['-icount', 'shift=1', qemu_args]},
  'test-minstret-wfi.S': setup + {'qemu_args': ['-icount', 'shift=1', qemu_args]},
  'test-misa-w.S': setup + {'qemu_args': ['-cpu', 'rv64,x-misa-w=true,c=true,v=true', qemu_args]},
  'test-zvabd.S': setup + {'qemu_args': ['-cpu', 'rv64,v=true,vlen=256,x-zvabd=true', qemu_args]},
  'test-vsepc-masking.S': setup + {
    'test_name': 'test-vsepc-masking-c',
    'qemu_args': ['-cpu', 'rv64,h=true,c=true', qemu_args],
  },
}

tests += {
  'test-vsepc-masking.S': {
    'test_name': 'test-vsepc-masking-no-c',
    'qemu_args': ['-cpu', 'rv64,h=true,c=false,zca=false', qemu_args],
  },
}

tests += {
  'test-rv128-mstatus.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'x-rv128', qemu_args],
  }
}

tests += {
  'test-rv128-sstatus.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'x-rv128', qemu_args],
  }
}

tests += {
  'test-vle32ff.S': {
    'cflags': cflags + ['-march=rv64gcv'],
    'qemu_args': ['-cpu', 'rv64,v=true', qemu_args],
  }
}

tests += {
  'test-zicclsm.S': {
    'cflags': cflags + ['-march=rv64gcv_zfh'],
    'qemu_args': ['-cpu', 'rv64,v=true,zfh=true,zicclsm=true', qemu_args],
  }
}
tests += {
  'test-zicclsm.S': {
    'exe_name': 'test-zicclsm-off',
    'cflags': cflags + ['-march=rv64gcv_zfh', '-DZICCLSM_DISABLED'],
    'qemu_args': ['-cpu', 'rv64,v=true,zfh=true,zicclsm=false', qemu_args],
  }
}

tests += {
  'test-sdext-sigill.S': {
    'cflags': cflags + ['-march=rv64gcv'],
    'qemu_args': ['-cpu', 'rv64,sdtrig=true,sdext=true', qemu_args],
  }
}

tests += {
  'test-xsfvqmacc.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'rv64,v=true,vlen=256,xsfvqmaccdod=true,xsfvqmaccqoq=true', qemu_args],
  }
}

minilib_dir = meson.current_source_dir() / '..' / '..' / 'minilib'
minilib_cflags = ['-O2', '-mcmodel=medany', '-I', minilib_dir]
minilib_printf = files(minilib_dir / 'printf.c')

tests += {
  'system/asid-switch.c': setup + {
    'cflags': [cflags, minilib_cflags, minilib_printf],
    'qemu_args': ['-cpu', 'rv64,svinval=true,svnapot=true', qemu_args],
  },
}

# RCG runs instructions as gadgets under TCTI, so these tests need a build with
# it. Their cases come from the tables its gadgets are made from, and what the
# gadgets do must be what TCG does without them.
if get_option('tcg_threaded_interpreter')
  rcg_gen = files('../../../../target/riscv/tcg/rcg-gen.py')
  rcg_deps = [files('rcg-test.h'),
              files('../../multiarch/system/rcg-common.h'), rcg_modules]
  rcg_cases = {}
  foreach cases : ['insns', 'branches', 'programs', 'faults']
    name = 'rcg-' + cases + '.h'
    rcg_cases += {cases: custom_target('riscv64-' + name,
                                       input: rcg_gen,
                                       output: name,
                                       depend_files: rcg_deps,
                                       command: [python, '@INPUT@', '--check',
                                                 '--tests', cases,
                                                 '@OUTPUT@'])}
  endforeach

  # Zicfilp would want landing pads for jump tables.
  rcg_cflags = [cflags, minilib_cflags, '-fno-jump-tables',
                '-I', meson.current_build_dir(), files('rcg-boot.S'),
                minilib_printf]
  prog_rcg_diff = find_program('../../scripts/rcg-diff.sh')
  # The cases that each includes
  rcg_tests = {'rcg-insns': 'insns', 'rcg-random': 'insns',
               'rcg-branches': 'branches', 'rcg-programs': 'programs',
               'rcg-faults': 'faults'}

  # A CPU with what most gadgets are for, and the same without linked TBs,
  # which end in other gadgets; one without misaligned accesses; one with
  # every extension; and one with Ztso, for which there are other gadgets,
  # also as on a host that has none for it. The last two have a second CPU, as
  # without one accesses need not be atomic.
  foreach suffix, args : {
      '': ['-accel', 'tcg', '-cpu', 'rv64,zicond=true'],
      '-nochain': ['-d', 'nochain', '-accel', 'tcg',
                   '-cpu', 'rv64,zicond=true'],
      '-aligned': ['-accel', 'tcg', '-cpu', 'rv64,zicond=true,zicclsm=false'],
      '-max': ['-accel', 'tcg', '-cpu', 'max,zicfilp=true',
                '-smp', '2'],
      '-ztso-plain': ['-accel', 'tcg,tcti-ordered=off',
                      '-cpu', 'rv64,zicond=true,ztso=true', '-smp', '2']}
    foreach name, cases : rcg_tests
      setup = {
        'qemu_args': [args, qemu_args],
        'wrapper': [prog_rcg_diff],
        'timeout': 600,
      }
      if suffix == ''
        setup += {'cflags': rcg_cflags, 'depends': [rcg_cases[cases]]}
      else
        setup += {'test_name': name + suffix}
      endif
      tests += {'system/' + name + '.c': setup}
    endforeach
  endforeach
endif

if 'qemu-system-riscv64' in emulators
  tcg_tests += {
    'riscv64-softmmu': {
      'cc': 'riscv64-linux-gnu-gcc',
      'cc_alt': ['riscv64-redhat-linux-gnu-gcc', 'riscv64-elf-gcc'],
      'cc_dockerfile': 'debian-all-test-cross',
      'folder': 'riscv64',
      'gdb_arch': 'riscv64',
      'qemu': emulators['qemu-system-riscv64'],
      'tests': tests,
    }
  }
endif
