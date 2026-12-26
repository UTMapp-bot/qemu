#!/usr/bin/env python3
#
# Builds the video driver for Mac OS from the source of QemuMacDrivers
#
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Mac OS on PowerPC and AIX have the same calling convention. So clang makes
# an object file for AIX (XCOFF), and this script links it into a code fragment
# for Mac OS (PEF).

import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
EXPORTS = ['TheDriverDescription', 'DoDriverIO']
MAIN = 'DoDriverIO'
FLAGS = ('--target=powerpc-ibm-aix -mcpu=ppc -Os -std=gnu99 -ffreestanding '
         '-fno-strict-aliasing -fpascal-strings -fno-ident -Wall -Werror '
         '-Wno-unknown-pragmas -Wno-missing-braces -Wno-multichar -Wno-four-char-constants -Wno-pointer-sign '
         '-Wno-unused-variable -Wno-unused-function -Wno-incompatible-library-redeclaration').split()

XTY_ER = 0                      # external reference
XMC_TC = 3                      # entry of the table of contents
XMC_TC0 = 15                    # start of it
R_POS, R_TOC, R_RBR = 0, 3, 0x1a
NOP = 0x60000000
CODE, DATA = 0, 1               # sections of the fragment
TVECT = 2                       # class of a function's symbol
WEAK = 0x80


def library(name):
    for prefix, lib in (('Registry', 'NameRegistryLib'),
                        ('ExpMgr', 'PCILib'),
                        ('VSL', 'VideoServicesLib')):
        if name.startswith(prefix):
            return lib
    return 'DriverServicesLib'


def align(data, n):
    return data + bytes(-len(data) % n)


def prepare(source, patches, tree):
    """A copy with the line ends of Unix and with the changes for the card"""
    for d in ('QemuVGADriver/src', 'shared'):
        os.makedirs(os.path.join(tree, d))
        for f in os.listdir(os.path.join(source, d)):
            with open(os.path.join(source, d, f), 'rb') as h:
                text = h.read().replace(b'\r\n', b'\n').replace(b'\r', b'\n')
            with open(os.path.join(tree, d, f), 'wb') as h:
                h.write(text)
    for f in sorted(os.listdir(patches)):
        if f.endswith('.patch'):
            with open(os.path.join(patches, f), 'rb') as h:
                subprocess.run(['patch', '-s', '-p1', '-d', tree], stdin=h,
                               check=True)


def compile_all(clang, tree):
    """All of the driver as one object file"""
    dirs = [os.path.join(tree, d) for d in ('QemuVGADriver/src', 'shared')]
    files = [os.path.join(dirs[0], f)
             for f in sorted(os.listdir(dirs[0])) if f.endswith('.c')]
    files.append(os.path.join(dirs[1], 'MacDriverUtils.c'))
    system = os.path.join(tree, 'include')
    os.makedirs(system)
    text = ''
    for d in dirs:
        for f in os.listdir(d):
            with open(os.path.join(d, f), encoding='latin-1') as h:
                text += h.read()
    # <Video.h> and the others are all in one file here
    for name in set(re.findall(r'#include <(\w+\.h)>', text)):
        with open(os.path.join(system, name), 'w') as h:
            h.write('#include "macos.h"\n')
    unit = os.path.join(tree, 'driver.c')
    with open(unit, 'w') as h:
        for f in files:
            h.write('#include "%s"\n' % os.path.relpath(f, tree))
    obj = os.path.join(tree, 'driver.o')
    subprocess.run([clang] + FLAGS + ['-I' + d for d in dirs + [HERE]] +
                   ['-isystem', system, '-c', 'driver.c', '-o', obj],
                   cwd=tree, check=True)
    with open(obj, 'rb') as h:
        return h.read()


class Xcoff:
    def __init__(self, d):
        magic, nscns, _, symptr, nsyms, opthdr, _ = \
            struct.unpack_from('>HHIIIHH', d)
        assert magic == 0x1df
        self.sections = {}
        self.names = {}
        for i in range(nscns):
            name, _, vaddr, size, ptr, relptr, _, nreloc, _, _ = \
                struct.unpack_from('>8sIIIIIIHHI', d, 20 + opthdr + 40 * i)
            name = name.rstrip(b'\0').decode()
            relocs = [struct.unpack_from('>IIBB', d, relptr + 10 * j)
                      for j in range(nreloc)]
            data = bytes(size) if name == '.bss' else d[ptr:ptr + size]
            self.sections[name] = dict(vaddr=vaddr, data=data, relocs=relocs)
            self.names[i + 1] = name
        strings = symptr + 18 * nsyms
        self.symbols = {}
        i = 0
        while i < nsyms:
            o = symptr + 18 * i
            raw, value, scnum, _, sclass, naux = \
                struct.unpack_from('>8sIhHBB', d, o)
            if raw[:4] == bytes(4):
                start = strings + struct.unpack('>I', raw[4:])[0]
                raw = d[start:d.index(b'\0', start)]
            smtyp = smclas = None
            if naux and scnum >= 0:
                smtyp, smclas = struct.unpack_from('>BB', d,
                                                   o + 18 * naux + 10)
            self.symbols[i] = dict(name=raw.rstrip(b'\0').decode(),
                                   value=value,
                                   section=self.names.get(scnum),
                                   type=smtyp, smclass=smclas)
            i += 1 + naux


def link(obj):
    x = Xcoff(obj)
    text, data, bss = (x.sections.get(n, dict(vaddr=0, data=b'', relocs=[]))
                       for n in ('.text', '.data', '.bss'))
    code = bytearray(align(text['data'], 4))
    out = bytearray(align(data['data'], 16))
    bss_start = len(out)
    out += align(bss['data'], 4)
    toc = [s['value'] for s in x.symbols.values()
           if s['smclass'] == XMC_TC0 and s['section']]
    assert len(toc) == 1
    toc = toc[0] - data['vaddr']

    # Pointers to imported functions, grouped by library, and code to call them
    imports = sorted({s['name'][1:] for s in x.symbols.values()
                      if s['type'] is not None and s['type'] & 7 == XTY_ER},
                     key=lambda n: (library(n), n))
    with open(os.path.join(HERE, 'macos.h')) as h:
        known = re.findall(r'\b(\w+)\(', h.read())
    # Not a function that the compiler expects in a library of its own
    assert set(imports) <= set(known), imports
    pointers = len(out)
    out += bytes(4 * len(imports))
    glue = {}
    for i, name in enumerate(imports):
        glue['.' + name] = len(code)
        offset = pointers + 4 * i - toc
        assert offset < 0x8000
        code += struct.pack('>6I',
                            0x81820000 | offset,    # lwz   r12,offset(r2)
                            0x90410014,             # stw   r2,20(r1)
                            0x800c0000,             # lwz   r0,0(r12)
                            0x804c0004,             # lwz   r2,4(r12)
                            0x7c0903a6,             # mtctr r0
                            0x4e800420)             # bctr

    def target(sym, value):
        if sym['section'] == '.text':
            return CODE, value - text['vaddr']
        if sym['section'] == '.data':
            return DATA, value - data['vaddr']
        assert sym['section'] == '.bss', sym['name']
        return DATA, value - bss['vaddr'] + bss_start

    for vaddr, index, _, kind in text['relocs']:
        sym = x.symbols[index]
        if kind == R_TOC:
            continue                    # the compiler has put in the offset
        assert kind == R_RBR, kind
        if sym['section']:
            continue                    # a function in this file
        at = (vaddr - text['vaddr']) & ~3
        distance = glue[sym['name']] - at
        code[at:at + 4] = struct.pack('>I', 0x48000001 | distance)
        assert struct.unpack_from('>I', code, at + 4)[0] == NOP
        code[at + 4:at + 8] = struct.pack('>I', 0x80410014)  # lwz r2,20(r1)

    relocs = {}
    for vaddr, index, _, kind in data['relocs']:
        assert kind == R_POS, kind
        at = vaddr - data['vaddr']
        section, value = target(x.symbols[index],
                                struct.unpack_from('>I', out, at)[0])
        out[at:at + 4] = struct.pack('>I', value)
        relocs[at] = section

    # A driver must leave the registers of the floating point unit alone. A
    # function ends with a zero, the start of the table for debuggers.
    for s in x.symbols.values():
        if s['section'] == '.text' and s['name'].startswith('.'):
            for word, in struct.iter_unpack('>I', code[s['value'] -
                                                       text['vaddr']:]):
                if not word:
                    break
                assert not (48 <= word >> 26 <= 55 or word >> 26 in (59, 63)), \
                    s['name']

    # Not the pointers to them in the table of contents, which have their names
    symbols = {s['name']: target(s, s['value']) for s in x.symbols.values()
               if s['name'] in EXPORTS and s['section'] == '.data' and
               s['smclass'] != XMC_TC}
    return bytes(code), bytes(out), relocs, pointers, imports, symbols


def relocation_code(relocs, pointers, count):
    code = []
    pos = 0
    words = sorted(relocs)
    while words:
        run = 1
        while run < min(len(words), 512) and \
                words[run] == words[0] + 4 * run and \
                relocs[words[run]] == relocs[words[0]]:
            run += 1
        while pos < words[0]:
            step = min(words[0] - pos, 4096)
            code.append(0x8000 | (step - 1))
            pos += step
        code.append((0x4200 if relocs[words[0]] == DATA else 0x4000) |
                    (run - 1))
        pos += 4 * run
        words = words[run:]
    while pos < pointers:
        step = min(pointers - pos, 4096)
        code.append(0x8000 | (step - 1))
        pos += step
    code.append(0x4a00 | (count - 1))
    return struct.pack('>%dH' % len(code), *code)


def hash_word(name):
    h = 0
    for c in name.encode():
        h = ((((h << 1) - ((h & 0xffffffff) >> 16)) & 0xffffffff) ^ c)
    return len(name) << 16 | ((h ^ (h >> 16)) & 0xffff)


def make_pef(code, data, relocs, pointers, imports, exports):
    strings = b''

    def string(name):
        nonlocal strings
        at = strings.find(name.encode() + b'\0')
        if at < 0:
            at = len(strings)
            strings += name.encode() + b'\0'
        return at

    libs = b''
    names = [library(n) for n in imports]
    for lib in sorted(set(names)):
        libs += struct.pack('>IIIIIBBH', string(lib), 0, 0, names.count(lib),
                            names.index(lib), 0, 0, 0)
    syms = b''.join(struct.pack('>I', (WEAK | TVECT) << 24 | string(n))
                    for n in imports)
    rel = relocation_code(relocs, pointers, len(imports))

    # The hash table has two chains
    slots = [[], []]
    for name in EXPORTS:
        h = hash_word(name)
        slots[(h ^ (h >> 1)) & 1].append(name)
    table = b''
    order = []
    for s in slots:
        table += struct.pack('>I', len(s) << 18 | len(order))
        order += s
    keys = b''.join(struct.pack('>I', hash_word(n)) for n in order)
    values = b''.join(struct.pack('>IIh',
                                  (TVECT if n == MAIN else 1) << 24 |
                                  string(n), exports[n][1], exports[n][0])
                      for n in order)

    reloc_at = 56 + len(libs) + len(syms) + 12
    strings_at = reloc_at + len(align(rel, 4))
    hash_at = strings_at + len(align(strings, 4))
    loader = struct.pack('>iIiIiIIIIIIIII', DATA, exports[MAIN][1], -1, 0,
                         -1, 0, len(set(names)), len(imports), 1, reloc_at,
                         strings_at, hash_at, 1, len(order))
    loader += libs + syms + struct.pack('>HHII', DATA, 0, len(rel) // 2, 0)
    loader += align(rel, 4) + align(strings, 4) + table + keys + values

    out = struct.pack('>4s4s4sIIIIIHHI', b'Joy!', b'peff', b'pwpc', 1, 0, 0,
                      0, 0, 3, 2, 0)
    body = b''
    start = len(align(bytes(len(out) + 3 * 28), 16))
    # kind and sharing: code for everybody, data for each process, loader
    for part, kind, share in ((code, 0, 4), (data, 1, 1), (loader, 4, 4)):
        size = 0 if kind == 4 else len(part)
        out += struct.pack('>iIIIIIBBBB', -1, 0, size, size, len(part),
                           start + len(body), kind, share, 4, 0)
        body += align(part, 16)
    return align(out, 16) + body


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--clang', default='clang',
                   help='clang with support for PowerPC')
    p.add_argument('driver', choices=['accel', 'r300'],
                   help='directory with the patches for it')
    p.add_argument('source', help='directory of QemuMacDrivers')
    p.add_argument('output')
    args = p.parse_args()
    clang = shutil.which(args.clang)
    if not clang:
        p.error('%s not found' % args.clang)
    with tempfile.TemporaryDirectory() as tmp:
        tree = os.path.join(tmp, 'src')
        prepare(args.source, os.path.join(HERE, args.driver), tree)
        obj = compile_all(os.path.abspath(clang), tree)
    with open(args.output, 'wb') as h:
        h.write(make_pef(*link(obj)))


if __name__ == '__main__':
    sys.exit(main())
