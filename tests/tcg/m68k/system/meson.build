# These tests are of RCG's gadgets, which run m68k instructions under TCTI, so
# they need a build with it. Their cases come from the script the gadgets are
# made by, and what the gadgets do must be what TCG does without them.
if not get_option('tcg_threaded_interpreter') or \
   'qemu-system-m68k' not in emulators
  subdir_done()
endif

minilib_dir = meson.current_source_dir() / '..' / '..' / 'minilib'
minilib_printf = files(minilib_dir / 'printf.c')[0]
link_script = files('kernel.ld')[0]
boot = files('boot.S')[0]
prog_rcg_diff = find_program('../../scripts/rcg-diff.sh')

rcg_cases = custom_target('rcg-insns-m68k.h', output: 'rcg-insns.h',
                          input: files('../../../../target/m68k/rcg-gen.py'),
                          depend_files: rcg_modules,
                          command: [python, '@INPUT@', '--check', '--tests',
                                    'insns', '@OUTPUT@'])
cflags = ['-nostdlib', '-ffreestanding', '-m68040', '-msoft-float', '-O1',
          '-I', minilib_dir, '-I', meson.current_build_dir(),
          minilib_printf, boot,
          '-Wl,-T', link_script, '-Wl,--build-id=none',
          '-Wl,--no-warn-rwx-segments', '-lgcc']

tests = []
foreach name : ['rcg-insns', 'rcg-random', 'rcg-programs']
  # Without chaining, the gadgets of branches that leave the jump to others run.
  foreach variant, args : {'': [], '-nochain': ['-d', 'nochain']}
    setup = {
      'qemu_args': ['-M', 'virt', '-cpu', 'm68040', '-m', '128', '-nodefaults',
                    '-display', 'none', '-serial', 'stdio', '-accel', 'tcg',
                    args, '-kernel'],
      'wrapper': [prog_rcg_diff],
      'timeout': 600,
    }
    if variant == ''
      setup += {'cflags': [cflags], 'depends': [rcg_cases]}
    else
      setup += {'test_name': name + variant}
    endif
    tests += {name + '.c': setup}
  endforeach
endforeach

tcg_tests += {
  'm68k-softmmu': {
    'cc': 'm68k-linux-gnu-gcc',
    'cc_alt': ['m68k-elf-gcc'],
    'cc_dockerfile': 'debian-all-test-cross',
    'folder': 'm68k/system',
    'gdb_arch': 'm68k',
    'qemu': emulators['qemu-system-m68k'],
    'tests': tests,
  }
}
