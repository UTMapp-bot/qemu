tests = []

minilib_dir = meson.current_source_dir() / '..' / '..' / 'minilib'
minilib_printf = files(minilib_dir / 'printf.c')[0]
link_script = files('kernel.ld')[0]
boot = files('boot.S')[0]
cflags = ['-nostdlib',
          '-ffreestanding',
          '-Wa,--noexecstack',
          '-I', minilib_dir, minilib_printf, boot,
          '-Wl,-T', link_script,
          '-Wl,-melf_x86_64',
          '-Wl,--no-warn-rwx-segments',
          '-Wl,--build-id=none',
          '-lgcc']
qemu_def_args = ['-display', 'none',
                 '-device', 'isa-debugcon,chardev=stdio',
                 '-chardev', 'stdio,id=stdio',
                 '-device', 'isa-debug-exit,iobase=0xf4,iosize=0x4',
                 '-kernel']

# Multi arch tests
multi_src = []
foreach t: tcg_tests['multiarch-softmmu']['tests']
  foreach src, setup: t
    new_cflags = cflags
    if fs.stem(src) == 'memory'
      new_cflags += '-DCHECK_UNALIGNED=1'
    endif
    if src not in multi_src
      setup += {'cflags': [new_cflags]}
      multi_src += src
    endif
    tests += {src: setup + {'qemu_args': qemu_def_args}}
  endforeach
endforeach

tests += {
  'mwait.c': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max'] + qemu_def_args,
  },
  'patch-target.c': {
    'cflags': cflags,
    'qemu_args': qemu_def_args,
    'plugin_test': {
      'plugin': 'patch',
      'args': ['target=ffc0', 'patch=9090', 'use_hwaddr=true'],
    },
    'wrapper': [prog_check_plugin_output,
                find_program('./validate-patch.py')]
  }
}

# The kernel of these tests is not where it was linked for, so it must not have
# tables of addresses.  Most of the time goes to their own code.
paging_cflags = cflags + ['-O2', '-mno-sse', '-mno-red-zone', '-fno-pie',
                          '-no-pie', '-fno-jump-tables']
paging_tests = {
  # With one CPU TCG does atomic accesses as a read and a write.
  'paging': {'cpus': '2', 'hybrid_cpus': ['1', '2']},
  'paging-history': {'cpus': '1', 'hybrid_cpus': ['1']},
  'paging-random': {'cpus': '1', 'hybrid_cpus': ['1']},
  'paging-smp': {'cpus': '4', 'hybrid_cpus': ['2', '4']},
  'segments': {'cpus': '1', 'hybrid_cpus': ['1']},
  'vga-memory': {'cpus': '4', 'hybrid_cpus': ['4']},
}
foreach name, setup : paging_tests
  paging_args = ['-cpu', 'max', '-m', '256']
  tests += {
    name + '.c': {
      'cflags': paging_cflags,
      'qemu_args': paging_args + ['-smp', setup['cpus']] + qemu_def_args,
      'timeout': 600,
    }
  }
  if hvdbt.found()
    # The engine has other code for one CPU than for several.
    foreach cpus: setup['hybrid_cpus']
      tests += {
        name + '.c': {
          'test_name': name + '-hybrid-' + cpus,
          'qemu_args': ['-accel', 'tcg,hybrid=on'] + paging_args +
                       ['-smp', cpus] + qemu_def_args,
          'timeout': 600,
          'wrapper': [prog_run_or_skip, 'hybrid=on has no effect'],
        }
      }
    endforeach
  endif
endforeach

# RCG runs x86 instructions as gadgets under TCTI, so these tests need a build
# with it. Their cases come from the tables its gadgets are made from, and
# what the gadgets do must be what TCG does without them.
if get_option('tcg_threaded_interpreter')
  rcg_gen = files('../../../../target/i386/tcg/rcg-gen.py')
  rcg_deps = [files('rcg-test.h'),
              files('../../multiarch/system/rcg-common.h'), rcg_modules]
  rcg_cases = {}
  foreach name, cases : {'rcg-insns': 'insns',
                         'rcg-random': 'insns',
                         'rcg-jcc': 'jcc',
                         'rcg-faults': 'faults',
                         'rcg-faults-jcc': 'faults-jcc'}
    rcg_cases += {name: custom_target(name + '.h',
                                      input: rcg_gen,
                                      output: name + '.h',
                                      depend_files: rcg_deps,
                                      command: [python, '@INPUT@', '--target',
                                                'x86_64', '--check',
                                                '--tests', cases,
                                                '@OUTPUT@'])}
  endforeach

  # The linker defines rcg_mem, as rcg-test.h's RCG_MEM explains. Most of the
  # time goes to the tests' own code, so optimize it.
  rcg_cflags = [cflags, '-O1', '-I', meson.current_build_dir(),
                '-Wl,--defsym=rcg_mem=0x3000000']
  # What the instructions with a gadget need: AVX needs XSAVE, and QEMU wants
  # XSAVEOPT, or another CPUID 0xD.1 feature, before it lets the guest set
  # CR4.OSXSAVE.
  rcg_cpu = ['-cpu', 'qemu64,+xsave,+xsaveopt,+avx,+ssse3,+sse4.1,+avx2,' +
                     '+adx,+bmi1,+bmi2,+abm,+fma,+movbe']
  prog_rcg_diff = find_program('../../scripts/rcg-diff.sh')

  # Each also runs with the gadgets for hosts without LRCPC or LSE2.
  foreach suffix, accel : {'': 'tcg', '-plain': 'tcg,tcti-ordered=off'}
    foreach name, cases : rcg_cases
      setup = {
        'qemu_args': ['-accel', accel, rcg_cpu, qemu_def_args],
        'timeout': 1200,
      }
      if suffix == ''
        setup += {'cflags': [rcg_cflags], 'depends': [cases]}
      else
        setup += {'test_name': name + suffix}
      endif
      # TCTI swaps in another gadget where both ways of a Jcc end in a
      # goto_tb; without chaining, the plain ones run.
      if name.endswith('jcc')
        setup += {'qemu_args': ['-d', 'nochain', setup['qemu_args']]}
      endif
      if not name.startswith('rcg-faults')
        setup += {'wrapper': [prog_rcg_diff]}
      endif
      tests += {name + '.c': setup}
    endforeach
  endforeach
endif

if 'qemu-system-x86_64' in emulators
  tcg_tests += {
    'x86_64-softmmu': {
      'cc': 'x86_64-linux-gnu-gcc',
      'cc_alt': ['x86_64-redhat-linux-gcc', 'x86_64-elf-gcc'],
      'cc_dockerfile': 'debian-amd64-cross',
      'folder': 'x86_64/system',
      'gdb_arch': 'x86_64',
      'qemu': emulators['qemu-system-x86_64'],
      'tests': tests,
    }
  }
endif
