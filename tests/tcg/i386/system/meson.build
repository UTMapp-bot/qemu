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
          '-Wl,-melf_i386',
          '-Wl,--no-warn-rwx-segments',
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
  'wraparound.S': { 'cflags': cflags, 'qemu_args': ['-m', '4G'] + qemu_def_args }
}

# The tests of RCG (see x86_64/system/meson.build) for 32-bit code, which the
# x86_64 target has gadgets of its own for.
rcg_tests = []
if get_option('tcg_threaded_interpreter')
  rcg_src = '../../x86_64/system/'
  rcg_gen = files('../../../../target/i386/tcg/rcg-gen.py')
  rcg_deps = [files(rcg_src / 'rcg-test.h', 'rcg-machine.h',
                    '../../multiarch/system/rcg-common.h'), rcg_modules]
  rcg_cases = {}
  foreach name, cases : {'rcg-insns': 'insns',
                         'rcg-random': 'insns',
                         'rcg-jcc': 'jcc',
                         'rcg-faults': 'faults',
                         'rcg-faults-jcc': 'faults-jcc'}
    rcg_cases += {name: custom_target(name + '-i386.h',
                                      input: rcg_gen,
                                      output: name + '.h',
                                      depend_files: rcg_deps,
                                      command: [python, '@INPUT@', '--target',
                                                'i386', '--check',
                                                '--tests', cases,
                                                '@OUTPUT@'])}
  endforeach
  rcg_cflags = [cflags, '-O1', '-I', meson.current_build_dir()]

  # Each also runs with the gadgets for hosts without LRCPC or LSE2, and some
  # with a stack segment that has a base.
  rcg_diff = find_program('../../scripts/rcg-diff.sh')
  foreach segments : ['', '-segments']
    foreach plain : ['', '-plain']
      foreach name, cases : rcg_cases
        if segments != '' and name not in ['rcg-insns', 'rcg-faults']
          continue
        endif
        setup = {
          'qemu_args': ['-accel', plain == '' ? 'tcg' : 'tcg,tcti-ordered=off',
                        '-cpu', 'max', qemu_def_args],
          'timeout': 1200,
        }
        if segments != ''
          setup += {'exe_name': name + segments}
        endif
        if plain != ''
          setup += {'test_name': name + segments + plain}
        else
          setup += {'cflags': [rcg_cflags,
                               segments == '' ? [] : ['-DRCG_SEGMENTS']],
                    'depends': [cases]}
        endif
        if name.endswith('jcc')
          setup += {'qemu_args': ['-d', 'nochain', setup['qemu_args']]}
        endif
        if not name.startswith('rcg-faults')
          setup += {'wrapper': [rcg_diff]}
        endif
        rcg_tests += {rcg_src / (name + '.c'): setup}
      endforeach
    endforeach
  endforeach
endif

if 'qemu-system-i386' in emulators
  tcg_tests += {
    'i386-softmmu': {
      'cc': 'i686-linux-gnu-gcc',
      'cc_alt': ['i686-elf-gcc'],
      'cc_dockerfile': 'debian-i686-cross',
      'folder': 'i386/system',
      'gdb_arch': 'i386',
      'qemu': emulators['qemu-system-i386'],
      'tests': tests + rcg_tests,
    }
  }
endif
if rcg_tests != [] and 'qemu-system-x86_64' in emulators
  tcg_tests += {
    'i386-on-x86_64-softmmu': {
      'cc_arch': 'i386',
      'cc': 'i686-linux-gnu-gcc',
      'cc_alt': ['i686-elf-gcc'],
      'cc_dockerfile': 'debian-i686-cross',
      'folder': 'i386/system',
      'gdb_arch': 'i386',
      'qemu': emulators['qemu-system-x86_64'],
      'tests': rcg_tests,
    }
  }
endif
