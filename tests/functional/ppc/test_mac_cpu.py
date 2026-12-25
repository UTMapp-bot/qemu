#!/usr/bin/env python3
#
# Check floating point and AltiVec instructions of a G4 without an OS
#
# This test generates its guest code and so needs neither a compiler nor
# downloads.
#
# SPDX-License-Identifier: GPL-2.0-or-later

import random
import struct
import time

from qemu_test import QemuSystemTest

CODE = 0x00100000
DATA = 0x01000000
DONE = 0x00010000

FPSCR_FX = 1 << 31
FPSCR_XX = 1 << 25


def dform(op, rt, ra, d):
    return op << 26 | rt << 21 | ra << 16 | (d & 0xffff)


def xform(op, rt, ra, rb, xo):
    return op << 26 | rt << 21 | ra << 16 | rb << 11 | xo << 1


def aform(op, frt, fra, frb, frc, xo):
    return op << 26 | frt << 21 | fra << 16 | frb << 11 | frc << 6 | xo << 1


def li32(reg, val):
    return [dform(15, reg, 0, val >> 16), dform(24, reg, reg, val)]


def mtspr(spr, reg):
    return xform(31, reg, spr & 31, spr >> 5, 467)


LFD, STFD = 50, 54
MTFSF_F0 = 0xfdfe058e
BLR = 0x4e800020


class MacCpuTest(QemuSystemTest):

    timeout = 90

    def run_guest(self, body, count, data):
        """Run body count times, with r3 = DATA, and return the new data."""

        code = li32(3, DATA) + li32(4, count) + [mtspr(9, 4)]
        start = len(code)
        code += body
        code += [0x42000000 | (((start - len(code)) * 4) & 0xfffc)]    # bdnz
        code += li32(5, DONE) + [dform(14, 6, 0, 1), dform(36, 6, 5, 0),
                                 0x48000000]                           # b .

        # Out of reset at 0xfff00100: MSR[FP, VEC], then on to CODE
        boot = li32(3, 0x02002000) + [xform(31, 3, 0, 0, 146), 0x4c00012c]
        boot += li32(3, CODE) + [mtspr(8, 3), BLR]
        rom = bytearray(0x100000)
        struct.pack_into(f'>{len(boot)}I', rom, 0x100, *boot)

        files = {'rom': rom, 'code': struct.pack(f'>{len(code)}I', *code),
                 'data': data}
        for name, content in files.items():
            with open(self.scratch_file(name), 'wb') as f:
                f.write(content)

        self.require_accelerator('tcg')
        self.set_machine('mac99')
        self.vm.add_args('-cpu', '7400', '-m', '64', '-nic', 'none',
                         '-bios', self.scratch_file('rom'))
        for name, addr in (('code', CODE), ('data', DATA)):
            self.vm.add_args('-device', f'loader,file={self.scratch_file(name)}'
                             f',addr={addr:#x},force-raw=on')
        self.vm.launch()

        out = self.scratch_file('out')
        while True:
            self.vm.cmd('pmemsave', val=DONE, size=4, filename=out)
            with open(out, 'rb') as f:
                if f.read() == b'\0\0\0\1':
                    break
            time.sleep(0.1)
        self.vm.cmd('pmemsave', val=DATA, size=len(data), filename=out)
        with open(out, 'rb') as f:
            return f.read()

    @staticmethod
    def random_double(rnd):
        special = [0, 0, 0, 0, 0, 1, 0x000fffffffffffff, 0x0010000000000000,
                   0x0010000000000001, 0x7fefffffffffffff, 0x7ff0000000000000,
                   0x7ff0000000000001, 0x7ff8000000000123, 0x3ff0000000000000,
                   0x380fffffe0000000, 0x3810000000000000, 0x36a0000000000000,
                   0x47efffffe0000000, 0x47effffff0000000, 0x41dfffffffc00000,
                   0x41e0000000000000]
        sign = rnd.getrandbits(1) << 63
        kind = rnd.randrange(8)
        if kind == 0:
            return rnd.choice(special) | sign
        if kind == 1:                           # half way between two singles
            return (rnd.randrange(1000, 1046) << 52 |
                    rnd.getrandbits(23) << 29 | 1 << 28) | sign
        if kind == 2:                           # small integers
            return struct.unpack('>Q', struct.pack('>d', rnd.randrange(64)))[0]
        if kind <= 5:                           # singles
            return (rnd.randrange(1000, 1046) << 52 |
                    rnd.getrandbits(23) << 29) | sign
        exp = rnd.choice([rnd.randrange(1000, 1046), rnd.randrange(870, 900),
                          rnd.randrange(1146, 1156), rnd.randrange(2047),
                          rnd.randrange(480, 540)])
        return exp << 52 | rnd.getrandbits(52) | sign

    def test_fp_host(self):
        """
        With XX and FX set in FPSCR, FP instructions may run on the host's
        FPU.  This must not make a difference to the results and to FPSCR.
        """
        insns = {}
        for name, xo in (('fadd', 21), ('fsub', 20), ('fdiv', 18)):
            insns[name] = aform(63, 4, 1, 2, 0, xo)
            insns[name + 's'] = aform(59, 4, 1, 2, 0, xo)
        for name, xo, frb in (('fmul', 25, 0), ('fmsub', 28, 3),
                              ('fmadd', 29, 3), ('fnmsub', 30, 3),
                              ('fnmadd', 31, 3)):
            insns[name] = aform(63, 4, 1, frb, 2, xo)
            insns[name + 's'] = aform(59, 4, 1, frb, 2, xo)
        insns['fsel'] = aform(63, 4, 1, 3, 2, 23)
        insns['frsqrte'] = aform(63, 4, 0, 1, 0, 26)
        insns['fres'] = aform(59, 4, 0, 1, 0, 24)
        insns['frsp'] = xform(63, 4, 0, 1, 12)
        insns['fctiwz'] = xform(63, 4, 0, 1, 15)
        insns['fcmpu'] = xform(63, 0, 1, 2, 0)
        insns['fcmpo'] = xform(63, 0, 1, 2, 32)

        # r3: operands in f1 to f3, FPSCR without and with XX and FX, results
        step = 40 + 32 * len(insns)
        body = [dform(LFD, i + 1, 3, i * 8) for i in range(3)]
        for n, insn in enumerate(insns.values()):
            for i in range(2):
                ofs = 40 + n * 32 + i * 16
                body += [dform(LFD, 0, 3, 24 + i * 8), MTFSF_F0,
                         dform(LFD, 4, 3, 0), insn, xform(63, 5, 0, 0, 583),
                         dform(STFD, 4, 3, ofs), dform(STFD, 5, 3, ofs + 8)]
        body += [dform(14, 3, 3, step)]

        rnd = random.Random(1)
        count = 5000
        data = b''
        for _ in range(count):
            data += struct.pack('>5Q', *(self.random_double(rnd)
                                         for _ in range(3)),
                                0, FPSCR_FX | FPSCR_XX)
            data += bytes(step - 40)
        data = self.run_guest(body, count, data)

        for i in range(count):
            a, b, c = struct.unpack_from('>3Q', data, i * step)
            for n, name in enumerate(insns):
                r0, f0, r1, f1 = struct.unpack_from('>4Q', data,
                                                    i * step + 40 + n * 32)
                f0 = (f0 & 0xffffffff) | FPSCR_FX | FPSCR_XX
                f1 &= 0xffffffff
                self.assertEqual((f'{r0:016x}', f'{f0:08x}'),
                                 (f'{r1:016x}', f'{f1:08x}'),
                                 f'{name} {a:016x} {b:016x} {c:016x}')

    # Models of AltiVec instructions, on lists of 16 bytes: a, b and c are
    # the operands, and the result is the new register and VSCR[SAT].

    @staticmethod
    def elements(v, size, signed=False):
        return [int.from_bytes(v[i:i + size], 'big', signed=signed)
                for i in range(0, 16, size)]

    @staticmethod
    def pack(elements, size):
        mask = (1 << (size * 8)) - 1
        return b''.join((e & mask).to_bytes(size, 'big') for e in elements)

    def vpk(self, size, signed, lo, hi):
        def model(a, b, c):
            src = (self.elements(a, size, signed) +
                   self.elements(b, size, signed))
            if hi is None:
                return self.pack(src, size // 2), 0
            res = [min(max(e, lo), hi) for e in src]
            return self.pack(res, size // 2), int(res != src)
        return model

    def vmrg(self, size, low):
        def model(a, b, c):
            half = 8 if low else 0
            res = b''
            for i in range(half, half + 8, size):
                res += a[i:i + size] + b[i:i + size]
            return res, 0
        return model

    def vupk(self, size, low):
        def model(a, b, c):
            src = self.elements(b, size, True)
            n = len(src) // 2
            return self.pack(src[n:] if low else src[:n], size * 2), 0
        return model

    def vmul(self, size, signed, odd):
        def model(a, b, c):
            x = self.elements(a, size, signed)[odd::2]
            y = self.elements(b, size, signed)[odd::2]
            return self.pack([i * j for i, j in zip(x, y)], size * 2), 0
        return model

    def vmsum(self, size, signed_a, signed_b):
        def model(a, b, c):
            x = self.elements(a, size, signed_a)
            y = self.elements(b, size, signed_b)
            n = 4 // size
            res = [s + sum(x[i * n + k] * y[i * n + k] for k in range(n))
                   for i, s in enumerate(self.elements(c, 4))]
            return self.pack(res, 4), 0
        return model

    def test_altivec(self):
        """Integer AltiVec instructions which may run on host vectors"""

        def vx(xo, vra=1):
            return 4 << 26 | 4 << 21 | vra << 16 | 2 << 11 | xo

        def va(xo, vrc=3):
            return 4 << 26 | 4 << 21 | 1 << 16 | 2 << 11 | vrc << 6 | xo

        insns = {
            'vperm': (va(43), lambda a, b, c:
                      (bytes((a + b)[i & 31] for i in c), 0)),
            'vpkuhum': (vx(14), self.vpk(2, False, None, None)),
            'vpkuwum': (vx(78), self.vpk(4, False, None, None)),
            'vpkuhus': (vx(142), self.vpk(2, False, 0, 0xff)),
            'vpkuwus': (vx(206), self.vpk(4, False, 0, 0xffff)),
            'vpkshus': (vx(270), self.vpk(2, True, 0, 0xff)),
            'vpkswus': (vx(334), self.vpk(4, True, 0, 0xffff)),
            'vpkshss': (vx(398), self.vpk(2, True, -0x80, 0x7f)),
            'vpkswss': (vx(462), self.vpk(4, True, -0x8000, 0x7fff)),
            'vupkhsb': (vx(526, 0), self.vupk(1, False)),
            'vupkhsh': (vx(590, 0), self.vupk(2, False)),
            'vupklsb': (vx(654, 0), self.vupk(1, True)),
            'vupklsh': (vx(718, 0), self.vupk(2, True)),
            'vmsumubm': (va(36), self.vmsum(1, False, False)),
            'vmsummbm': (va(37), self.vmsum(1, True, False)),
            'vmsumuhm': (va(38), self.vmsum(2, False, False)),
            'vmsumshm': (va(40), self.vmsum(2, True, True)),
        }
        for i, size in enumerate((1, 2, 4)):
            insns[f'vmrgh{size}'] = (vx(12 + i * 64), self.vmrg(size, False))
            insns[f'vmrgl{size}'] = (vx(268 + i * 64), self.vmrg(size, True))
        for name, xo, args in (('vmuloub', 8, (1, False, 1)),
                               ('vmulouh', 72, (2, False, 1)),
                               ('vmulosb', 264, (1, True, 1)),
                               ('vmulosh', 328, (2, True, 1)),
                               ('vmuleub', 520, (1, False, 0)),
                               ('vmuleuh', 584, (2, False, 0)),
                               ('vmulesb', 776, (1, True, 0)),
                               ('vmulesh', 840, (2, True, 0))):
            insns[name] = (vx(xo), self.vmul(*args))
        for sh in range(16):
            insns[f'vsldoi {sh}'] = (va(44, sh), lambda a, b, c, sh=sh:
                                     ((a + b)[sh:sh + 16], 0))

        # r3: operands in v1 to v3, results.  v0 is zero, for VSCR.
        step = 48 + 32 * len(insns)
        body = [4 << 26 | 1220]                                 # vxor 0,0,0
        for i in range(3):
            body += [dform(14, 7, 0, i * 16), xform(31, i + 1, 3, 7, 103)]
        for n, (insn, _) in enumerate(insns.values()):
            ofs = 48 + n * 32
            body += [4 << 26 | 1604, insn, 4 << 26 | 5 << 21 | 1540,
                     dform(14, 7, 0, ofs), xform(31, 4, 3, 7, 231),
                     dform(14, 7, 0, ofs + 16), xform(31, 5, 3, 7, 231)]
        body += [dform(14, 3, 3, step)]

        rnd = random.Random(2)
        count = 500
        data = b''
        for _ in range(count):
            for _ in range(3):
                data += bytes(rnd.choice((0, 0, 0xff, 0x7f, 0x80,
                                          rnd.getrandbits(8),
                                          rnd.getrandbits(8)))
                              for _ in range(16))
            data += bytes(step - 48)
        data = self.run_guest(body, count, data)

        for i in range(count):
            a, b, c = (data[i * step + k:i * step + k + 16]
                       for k in (0, 16, 32))
            for n, (name, (_, model)) in enumerate(insns.items()):
                ofs = i * step + 48 + n * 32
                res, sat = model(a, b, c)
                self.assertEqual((data[ofs:ofs + 16].hex(), data[ofs + 31]),
                                 (res.hex(), sat),
                                 f'{name} {a.hex()} {b.hex()} {c.hex()}')


if __name__ == '__main__':
    QemuSystemTest.main()
