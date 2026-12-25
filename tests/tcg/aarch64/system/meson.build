tests = []

minilib_dir = meson.current_source_dir() / '..' / '..' / 'minilib'
minilib_printf = files(minilib_dir / 'printf.c')[0]
link_script = files('kernel.ld')[0]
boot = files('boot.S')[0]
cflags = ['-nostdlib',
          '-ffreestanding',
          '-Wa,--noexecstack',
          '-I', minilib_dir, minilib_printf, boot,
          '-Wl,-T', link_script]
qemu_base_args = ['-display', 'none',
                  '-semihosting-config', 'enable=on',
                  '-kernel']
qemu_def_args = ['-M', 'virt', '-cpu', 'max', qemu_base_args]

# Multi arch tests - add cflags only once per src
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
  '../../multiarch/system/memory.c': {
    'exe_name': 'memory-sve',
    'cc_feat': 'sve',
    'cflags': [cflags, '-DCHECK_UNALIGNED=1', '-O3'],
    'qemu_args': qemu_def_args,
  },
}

tests += {
  'align-fault.c': {
    'cflags': cflags,
    # a CPU without FEAT_LSE2
    'qemu_args': ['-M', 'virt', '-cpu', 'cortex-a57', qemu_base_args],
  },
  'asid2.c': {'cflags': cflags, 'qemu_args': qemu_def_args},
  'asid-switch.c': {'cflags': cflags, 'qemu_args': qemu_def_args},
  'cross-modifying-smp.c': {
    'cflags': cflags,
    # one vCPU patches code while three others run it
    'qemu_args': ['-smp', '4', qemu_def_args],
  },
  'feat-xs.c': {'cflags': cflags, 'qemu_args': qemu_def_args},
  'gpc-test.c': {
    'cflags': [cflags, '-DLOGGING_VECTOR_TABLE',
               '-Wno-main', '-Wno-unused-but-set-variable'],
    'qemu_args': ['-M', 'virt,secure=on,virtualization=on,gic-version=3',
                  '-cpu', 'max,x-rme=on',
                  '-semihosting-config', 'enable=on,arg=3',
                  qemu_base_args],
  },
  'rme_gdi.c': {'cflags': cflags, 'qemu_args': qemu_def_args},
  'semiheap.c': {'cflags': cflags, 'qemu_args': qemu_def_args},
  'semiconsole.c': {
    'cflags': cflags,
    'qemu_args': ['-serial', 'none', '-chardev', 'stdio,mux=on,id=stdio0',
                  '-semihosting-config', 'enable=on,chardev=stdio0',
                  '-mon', 'chardev=stdio0,mode=readline',
                  qemu_def_args],
    'wrapper': [prog_run_with_input, 'X']
  },
  '../../multiarch/system/memory.c': {
    'test_name': 'memory-record-replay',
    'qemu_args': qemu_def_args,
    'wrapper': [prog_record_replay],
  },
  'vtimer.c': {
    'cflags': cflags,
    'qemu_args': ['-M', 'virt,virtualization=on,gic-version=2',
                  '-cpu', 'cortex-a57', '-smp', '4',
                  '-semihosting-config', 'enable=on,arg=2',
                  qemu_base_args]
  },
  'wfxt.c': {
    'cflags': cflags,
    'qemu_args': ['-M', 'virt,virtualization=on,gic-version=2',
                  '-cpu', 'max', '-smp', '2',
                  '-semihosting-config', 'enable=on,arg=2',
                  qemu_base_args]
  },
  'sve-smc.c': {
    'cc_feat': 'sve',
    'cflags': cflags,
    'qemu_args': qemu_def_args,
  },
  'ttbr-baddr.c': {
    'cflags': cflags,
    'qemu_args': ['-M', 'virt,virtualization=on', '-cpu', 'max',
                  '-semihosting-config', 'enable=on,arg=2',
                  qemu_base_args]
  },
}

tests += {
  'pauth-3.c': {
    'cc_feat': 'v8.3',
    'cflags': cflags,
    'qemu_args': ['-M', 'virt', '-cpu', 'max,pauth-qarma5=on', qemu_base_args],
  }
}

tests += {
  'mte.S': {
    'cc_feat': 'mte',
    'cflags': cflags,
    'qemu_args': ['-M', 'virt,mte=on', '-cpu', 'max', qemu_base_args],
    'gdb_test': ['--test', files('../gdbstub/test-mte.py'), '--', '--mode=system'],
    'gdb_feat': 'mte-baremetal',
  }
}

# RCG runs instructions as gadgets under TCTI, so these tests need a build with
# it. What the gadgets do must be what TCG does without them.
if get_option('tcg_threaded_interpreter')
  # The tests spend their time in the guest, so optimize them. Where one runs at
  # EL2, the MMU is off, and misaligned accesses fault.
  rcg_cflags = [cflags, '-O2', '-mstrict-align']
  prog_rcg_diff = find_program('../../scripts/rcg-diff.sh')
  # rcg-diff.sh compares what they print.
  rcg_base_args = ['-serial', 'none', '-chardev', 'stdio,id=stdio0',
                   '-semihosting-config', 'enable=on,chardev=stdio0',
                   qemu_base_args]

  # A CPU that all gadgets are for but the atomics, and one with every feature.
  foreach suffix, cpu : {'': 'cortex-a72', '-max': 'max'}
    rcg_qemu_args = ['-accel', 'tcg', '-M', 'virt', '-cpu', cpu, rcg_base_args]
    foreach name : ['rcg-insns', 'rcg-random', 'rcg-programs', 'rcg-faults',
                    'rcg-branches']
      setup = {
        'qemu_args': rcg_qemu_args,
        'wrapper': [prog_rcg_diff],
        'timeout': 2400,
      }
      if suffix == ''
        setup += {'cflags': rcg_cflags}
      else
        setup += {'test_name': name + suffix}
      endif
      tests += {name + '.c': setup}
    endforeach
  endforeach

  # Atomics have other gadgets where another CPU can run at the same time.
  tests += {
    'rcg-insns.c': {
      'test_name': 'rcg-insns-smp',
      'qemu_args': ['-accel', 'tcg', '-M', 'virt', '-cpu', 'max', '-smp', '2',
                    rcg_base_args],
      'wrapper': [prog_rcg_diff],
      'timeout': 2400,
    },
  }

  # TCTI swaps in another gadget where both ways of a branch end in a goto_tb;
  # without chaining, the plain ones run. At EL2, addresses have one range.
  tests += {
    'rcg-branches.c': {
      'test_name': 'rcg-branches-nochain',
      'qemu_args': ['-d', 'nochain', '-accel', 'tcg', '-M', 'virt',
                    '-cpu', 'cortex-a72', rcg_base_args],
      'wrapper': [prog_rcg_diff],
    },
  }
  tests += {
    'rcg-branches.c': {
      'test_name': 'rcg-branches-el2',
      'qemu_args': ['-accel', 'tcg', '-M', 'virt,virtualization=on',
                    '-cpu', 'cortex-a72',
                    '-semihosting-config', 'arg=2', rcg_base_args],
      'wrapper': [prog_rcg_diff],
    },
  }
endif

if 'qemu-system-aarch64' in emulators
  tcg_tests += {
    'aarch64-softmmu': {
      'cc': 'aarch64-linux-gnu-gcc',
      'cc_alt': ['aarch64-redhat-linux-gcc', 'aarch64-elf-gcc'],
      'cc_dockerfile': 'debian-all-test-cross',
      'cc_feat_cflags': {
        'sve': '-march=armv8.1-a+sve',
        'v8.3': '-march=armv8.3-a',
        'mte':  '-march=armv8.5-a+memtag',
      },
      'folder': 'aarch64/system',
      'gdb_arch': 'aarch64',
      'gdb_feat_version': {
        'mte-baremetal': '16.0',
      },
      'qemu': emulators['qemu-system-aarch64'],
      'tests': tests,
    }
  }
endif
