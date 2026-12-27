#!/usr/bin/env python3
"""
engine.py [BUILD]: tests of the engine for x86-64 guests that need no operating
system, for a Mac with an M3 or later. BUILD is the build directory of QEMU
(default: build). Takes a few minutes and ends with a summary.

SPDX-License-Identifier: GPL-2.0-or-later
"""
import os, subprocess, sys, time

build = sys.argv[1] if len(sys.argv) > 1 else 'build'
here = os.path.dirname(os.path.abspath(__file__))
results = []


def run(name, cmd, good):
    print(f'### {name}', flush=True)
    start = time.time()
    try:
        p = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=600)
        out, code = p.stdout.decode('latin1'), p.returncode
    except subprocess.TimeoutExpired as e:
        out, code = (e.stdout or b'').decode('latin1'), 'no end after 600 s'
    lines = [l for l in out.split('\n') if l and "TCG doesn't support" not in l]
    print('\n'.join(lines[-25:]))
    off = 'hybrid=on has no effect' in out
    result = 'NO ENGINE' if off else 'passed' if code == good else 'FAILED'
    print(f'exit {code}, {time.time() - start:.0f} s\n', flush=True)
    results.append((name, result, code))


for name in 'test-hvdbt-translate', 'test-hvdbt-write-span':
    run(name, [f'{build}/tests/unit/{name}'], 0)
for name, all_cpus in (('paging', (1, 2)), ('paging-random', (1,)), ('paging-history', (1,)),
                       ('paging-smp', (2, 4, 8)), ('segments', (1,)), ('vga-memory', (4,))):
    for cpus in all_cpus:
        for model in 'qemu64', 'max':
            run(f'{name}, {cpus} CPUs, {model}',
                [f'{build}/qemu-system-x86_64', '-accel', 'tcg,hybrid=on', '-cpu', model,
                 '-smp', str(cpus), '-m', '256', '-display', 'none', '-monitor', 'none',
                 '-serial', 'none', '-no-reboot', '-device', 'isa-debugcon,chardev=o',
                 '-chardev', 'stdio,id=o', '-device', 'isa-debug-exit,iobase=0xf4,iosize=0x4',
                 '-kernel', f'{here}/{name}.elf'], 0)

print('### SUMMARY', flush=True)
subprocess.call(['sw_vers', '-productVersion'])
subprocess.call(['sysctl', '-n', 'machdep.cpu.brand_string'])
for name, result, code in results:
    print(f'{name:36} {result:10} exit {code}')
sys.exit(any(r[1] != 'passed' for r in results))
