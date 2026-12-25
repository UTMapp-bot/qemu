# SPDX-License-Identifier: GPL-2.0-or-later
#
# Two programs run in the virtual machine: the monitor at EL1, and helpers of
# translated code at EL0.  Each is linked on its own, for the address that it
# has there, and becomes data in QEMU.
hvdbt_guest_cflags = [
  '-O2', '-std=gnu11', '-arch', 'arm64', '-march=armv8.5-a',
  '-ffreestanding', '-fno-builtin',
  '-fno-stack-protector', '-fno-unwind-tables',
  '-fno-asynchronous-unwind-tables', '-ffixed-x18',
  # Code at EL0 can not be read.
  '-fno-jump-tables',
  '-Wall', '-Wextra', '-Wmissing-prototypes',
]

# The addresses are those in abi.h.
hvdbt_programs = {
  'monitor': {
    'sources': files('monitor/entry.S', 'monitor/main.c', 'monitor/mmu.c',
                     'monitor/code.c', 'monitor/event.c', 'monitor/system.c'),
    'link_args': ['-Wl,-e,_monitor_restart',
                  '-Wl,-segaddr,__TEXT,0xF00000000000',
                  '-Wl,-segaddr,__DATA,0xF00000400000'],
  },
  'runtime': {
    'sources': files('runtime/stubs.S', 'runtime/helpers.c', 'runtime/x87.c'),
    'link_args': ['-Wl,-e,_stubs',
                  '-Wl,-segaddr,__TEXT,0xF000BD000000',
                  '-Wl,-rename_section,__TEXT,__const,__RODATA,__const',
                  '-Wl,-segaddr,__RODATA,0xF00000800000'],
  },
}

hvdbt_images = []
foreach name, program : hvdbt_programs
  objects = []
  foreach source : program['sources']
    object = 'hvdbt-' + name + '-' + fs.stem(source) + '.o'
    # The vector registers are those of the guest.
    args = fs.name(source).endswith('.c') ? ['-mgeneral-regs-only'] : []
    objects += custom_target(object,
                             input: source,
                             output: object,
                             depfile: object + '.d',
                             command: cc.cmd_array() + hvdbt_guest_cflags + args +
                                      ['-MD', '-MF', '@DEPFILE@',
                                       '-c', '@INPUT@', '-o', '@OUTPUT@'])
  endforeach
  image = custom_target('hvdbt-' + name,
                        input: objects,
                        output: 'hvdbt-' + name + '.macho',
                        command: cc.cmd_array() + [
                          '-arch', 'arm64', '-nostdlib', '-static', '-Wl,-preload',
                          '-Wl,-no_uuid', '-Wl,-pagezero_size,0',
                        ] + program['link_args'] +
                        ['@INPUT@', '-o', '@OUTPUT@'])
  hvdbt_images += custom_target('hvdbt-' + name + '-image',
                                input: ['image.S', image],
                                output: 'hvdbt-' + name + '-image.o',
                                build_by_default: true,
                                command: cc.cmd_array() + [
                                  '-arch', 'arm64',
                                  '-DNAME=_hvdbt_' + name + '_image',
                                  '-DFILE="@INPUT1@"',
                                  '-c', '@INPUT0@', '-o', '@OUTPUT@'])
endforeach

hvdbt_translator = files(
  'decode.c',
  'emit-int.c',
  'emit-sse.c',
  'emit-system.c',
  'emit-x87.c',
  'translate.c',
)

hvdbt = declare_dependency(
  sources: [files('host.c'), hvdbt_translator, hvdbt_images],
  dependencies: hvdbt_framework)
