#!/usr/bin/env python3
#
# Check floating point and AltiVec instructions of a G4 without an OS
#
# This test generates its guest code and so needs neither a compiler nor
# downloads.
#
# SPDX-License-Identifier: GPL-2.0-or-later

import math
import random
import struct
import time

from fractions import Fraction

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

    # The same for floating point: elements are Fractions, infinities, or NAN.

    INF = float('inf')
    NAN = 'nan'

    def unpack_single(self, bits, nj):
        exp, frac = bits >> 23 & 0xff, bits & 0x7fffff
        if exp == 255:
            return self.NAN if frac else -self.INF if bits >> 31 else self.INF
        if exp == 0:
            if nj or not frac:
                return Fraction(0)
            exp, frac = 1, frac - 0x800000
        val = Fraction(frac + 0x800000) * Fraction(2) ** (exp - 150)
        return -val if bits >> 31 else val

    @staticmethod
    def round_even(val):
        """Fraction to int, ties to even"""
        return round(val)

    def pack_single(self, val, nj):
        """Round to a single; the sign of a zero is not told."""
        if val == self.NAN:
            return self.NAN
        sign, val = (1 << 31 if val < 0 else 0), abs(val)
        if val == self.INF:
            return sign | 0x7f800000
        if val == 0:
            return 0
        exp = val.numerator.bit_length() - val.denominator.bit_length()
        if Fraction(2) ** exp > val:
            exp -= 1
        if nj and exp < -126 and round(val / Fraction(2) ** (exp - 23)) >> 24:
            exp += 1                            # not tiny after rounding
        if nj and exp < -126:
            return 0
        exp = max(exp, -126)
        frac = self.round_even(val / Fraction(2) ** (exp - 23))
        bits = min((exp + 126 << 23) + frac, 0x7f800000)
        return sign | bits if bits else 0

    def fp_binary(self, op):
        def model(a, b, c, nj):
            if self.NAN in (a, b):
                return self.NAN
            res = op(a, b)
            return self.NAN if res != res else self.pack_single(res, nj)
        return model

    def fp_madd(self, negate):
        def model(a, b, c, nj):
            if self.NAN in (a, b, c):
                return self.NAN
            if abs(a) == self.INF or abs(c) == self.INF:
                if a == 0 or c == 0:
                    return self.NAN
                prod = self.INF if (a < 0) == (c < 0) else -self.INF
            else:
                prod = a * c
            res = prod - b if negate else prod + b
            if res != res:
                return self.NAN
            return self.pack_single(-res if negate else res, nj)
        return model

    def fp_round(self, op):
        def model(a, b, c, nj):
            if b == self.NAN or abs(b) == self.INF:
                return self.pack_single(b, nj)
            return self.pack_single(Fraction(op(b)), nj)
        return model

    def fp_compare(self, op):
        def model(a, b, c, nj):
            return 0xffffffff if self.NAN not in (a, b) and op(a, b) else 0
        return model

    def fp_bounds(self, a, b, c, nj):
        if self.NAN in (a, b):
            return 0xc0000000
        return (not a <= b) << 31 | (not a >= -b) << 30

    def fp_reciprocal(self, a, b, c, nj):
        if b == self.NAN or b == 0:
            return None                         # the sign of zero matters
        return self.pack_single(Fraction(0) if abs(b) == self.INF else 1 / b,
                                nj)

    def fp_to_int(self, scale, lo, hi):
        def model(a, b, c, nj):
            if b == self.NAN:
                return 0
            if abs(b) == self.INF:
                res = hi if b > 0 else lo
                return res & 0xffffffff, 1
            val = math.trunc(b * 2 ** scale)
            res = min(max(val, lo), hi)
            return res & 0xffffffff, int(res != val)
        return model

    def fp_from_int(self, scale, signed):
        def model(bits):
            if signed and bits >> 31:
                bits -= 1 << 32
            return self.pack_single(Fraction(bits) / 2 ** scale, 0)
        return model

    @staticmethod
    def random_single(rnd):
        special = [0, 0, 1, 0x7fffff, 0x800000, 0x800001, 0x1000000,
                   0x7f7fffff, 0x7f800000, 0x7f800001, 0x7fc00123, 0x3f800000,
                   0x4effffff, 0x4f000000, 0x4f000001, 0x4f7fffff, 0x4f800000,
                   0x0d7fffff, 0x0d800000, 0x7e800000, 0x7e800001, 0x3effffff,
                   0x3f000000, 0x3fc00000, 0x4b000001]
        sign = rnd.getrandbits(1) << 31
        kind = rnd.randrange(16)
        if kind == 0:
            return sign | rnd.choice(special)
        if kind == 1:
            return rnd.getrandbits(32)
        if kind == 2:                           # sums and products are tiny
            return sign | rnd.randrange(80) << 23 | rnd.getrandbits(23)
        if kind <= 6:                           # few bits: exact, or a tie
            return (sign | rnd.randrange(120, 150) << 23 |
                    rnd.getrandbits(4) << 19)
        return sign | rnd.randrange(110, 150) << 23 | rnd.getrandbits(23)

    def test_altivec_fp(self):
        """
        AltiVec FP instructions, which may run on the host's FPU, with
        subnormal numbers (VSCR[NJ] clear) and without.
        """

        def vx(xo, uim=1):
            return 4 << 26 | 4 << 21 | uim << 16 | 2 << 11 | xo

        def va(xo):
            return 4 << 26 | 4 << 21 | 1 << 16 | 2 << 11 | 3 << 6 | xo

        insns = {
            'vaddfp': (vx(10), self.fp_binary(lambda a, b: a + b)),
            'vsubfp': (vx(74), self.fp_binary(lambda a, b: a - b)),
            'vmaxfp': (vx(1034), self.fp_binary(max)),
            'vminfp': (vx(1098), self.fp_binary(min)),
            'vmaddfp': (va(46), self.fp_madd(False)),
            'vnmsubfp': (va(47), self.fp_madd(True)),
            'vrefp': (vx(266, 0), self.fp_reciprocal),
            'vrfin': (vx(522, 0), self.fp_round(self.round_even)),
            'vrfiz': (vx(586, 0), self.fp_round(math.trunc)),
            'vrfip': (vx(650, 0), self.fp_round(math.ceil)),
            'vrfim': (vx(714, 0), self.fp_round(math.floor)),
            'vcmpeqfp': (vx(198), self.fp_compare(lambda a, b: a == b)),
            'vcmpgefp': (vx(454), self.fp_compare(lambda a, b: a >= b)),
            'vcmpgtfp': (vx(710), self.fp_compare(lambda a, b: a > b)),
            'vcmpbfp': (vx(966), self.fp_bounds),
        }
        for uim in (0, 1, 31):
            insns[f'vctsxs {uim}'] = (
                vx(970, uim), self.fp_to_int(uim, -1 << 31, (1 << 31) - 1))
            insns[f'vctuxs {uim}'] = (
                vx(906, uim), self.fp_to_int(uim, 0, (1 << 32) - 1))
            insns[f'vcfsx {uim}'] = (vx(842, uim), self.fp_from_int(uim, True))
            insns[f'vcfux {uim}'] = (vx(778, uim), self.fp_from_int(uim, False))

        signed_zero = {'vaddfp', 'vsubfp', 'vmaxfp', 'vminfp', 'vmaddfp',
                       'vnmsubfp', 'vrefp', 'vrfin', 'vrfiz', 'vrfip', 'vrfim'}

        # r3: operands in v1 to v3, VSCR in v6, results
        step = 64 + 32 * len(insns)
        body = [dform(14, 7, 0, 48), xform(31, 6, 3, 7, 103)]
        for i in range(3):
            body += [dform(14, 7, 0, i * 16), xform(31, i + 1, 3, 7, 103)]
        for n, (insn, _) in enumerate(insns.values()):
            ofs = 64 + n * 32
            body += [4 << 26 | 6 << 11 | 1604, insn, 4 << 26 | 5 << 21 | 1540,
                     dform(14, 7, 0, ofs), xform(31, 4, 3, 7, 231),
                     dform(14, 7, 0, ofs + 16), xform(31, 5, 3, 7, 231)]
        body += [dform(14, 3, 3, step)]

        rnd = random.Random(3)
        count = 600
        data = b''
        # sums that are tiny, but become the smallest normal number if rounded
        edge = [0x00800000, 0x80800000, 0x00800000, 0x80800000,
                0x80800000, 0x00800000, 0x00800000, 0x80800000] + \
            [0x33616d02] * 4
        for i in range(count):
            data += struct.pack('>16I', *(edge if i < 2 else
                                          (self.random_single(rnd)
                                           for _ in range(12))),
                                0, 0, 0, 0x10000 if i & 1 else 0)
            data += bytes(step - 64)
        data = self.run_guest(body, count, data)

        for i in range(count):
            nj = i & 1
            abc = struct.unpack_from('>12I', data, i * step)
            for n, (name, (_, model)) in enumerate(insns.items()):
                ofs = i * step + 64 + n * 32
                res = struct.unpack_from('>8I', data, ofs)
                sat = 0
                for k in range(4):
                    ops = [abc[k + j * 4] for j in range(3)]
                    if name.startswith('vcf'):
                        want = model(ops[1])
                    else:
                        want = model(*(self.unpack_single(o, nj) for o in ops),
                                     nj)
                    if isinstance(want, tuple):
                        want, lane_sat = want
                        sat |= lane_sat
                    got = res[k]
                    if want is None:
                        continue
                    if want == self.NAN:
                        self.assertTrue(got & 0x7fffffff > 0x7f800000,
                                        f'{name} {ops} gives {got:08x}')
                        continue
                    if got == 1 << 31 and want == 0 and name in signed_zero:
                        got = 0                 # the model has no -0
                    self.assertEqual(f'{got:08x}', f'{want:08x}',
                                     f'{name} NJ {nj} ' +
                                     ' '.join(f'{o:08x}' for o in ops))
                self.assertEqual(res[7] & 1, sat, f'{name}: VSCR[SAT]')

    def test_altivec_fp_lanes(self):
        """
        A signaling NaN in one element must not change the others, though it
        keeps an instruction from running on the host's FPU: compares signs of
        zeros, estimates and instructions that use results of others.
        """

        def vx(xo, vrt=4, vra=1, vrb=2):
            return 4 << 26 | vrt << 21 | vra << 16 | vrb << 11 | xo

        def va(xo, vrt=4, vra=1, vrb=2, vrc=3):
            return vx(xo, vrt, vra, vrb) | vrc << 6

        vadd = vx(10, 7)                                        # v7 = v1 + v2
        rows = {
            'vaddfp': [vx(10)], 'vsubfp': [vx(74)], 'vmaxfp': [vx(1034)],
            'vminfp': [vx(1098)], 'vmaddfp': [va(46)], 'vnmsubfp': [va(47)],
            'vrefp': [vx(266, vra=0)], 'vrsqrtefp': [vx(330, vra=0)],
            'vrfin': [vx(522, vra=0)], 'vrfiz': [vx(586, vra=0)],
            'vrfip': [vx(650, vra=0)], 'vrfim': [vx(714, vra=0)],
            'vcmpeqfp': [vx(198)], 'vcmpgefp': [vx(454)],
            'vcmpgtfp': [vx(710)], 'vcmpbfp': [vx(966)],
            'vspltw': [vadd, vx(652, 7, 1, 7), va(46, vra=7)],
            'vspltw of any': [vx(652, 7, 1, 1), va(46, vra=7)],
            'vmrghw': [vadd, vx(140, 7, 7, 7), va(47, vra=7)],
            'vmrghw with any': [vadd, vx(140, 7, 7, 1), va(46, vra=7)],
            'vsldoi': [vadd, va(44, 7, 7, 7, 12), va(46, vra=7)],
            'vsldoi by 1': [vadd, va(44, 7, 7, 7, 1), va(46, vra=7)],
            'vor': [vadd, vx(1156, 7, 7, 7), va(46, vrc=7)],
            'vor with any': [vadd, vx(1156, 7, 7, 1), va(46, vrc=7)],
            'vxor': [vx(1220, 7, 1, 1), va(46, vrb=7)],
            'vxor with any': [vadd, vx(1220, 7, 7, 1), va(46, vrb=7)],
            'vspltisw': [vx(908, 7, 5, 0), va(46, vrc=7)],
            'overwritten': [vadd, vx(1156, 7, 1, 1), va(46, vra=7)],
            'loaded': [vadd, xform(31, 7, 3, 9, 103), va(46, vra=7)],
        }
        lanes = {'vsldoi': (1, 2), 'vsldoi by 1': (0, 1)}

        # r3: v1 to v3, the same with a NaN, VSCR in v6, results of both
        step = 112 + 32 * len(rows)
        body = [dform(14, 7, 0, 96), xform(31, 6, 3, 7, 103),
                4 << 26 | 6 << 11 | 1604]
        for k in range(2):
            for i in range(3):
                body += [dform(14, 7, 0, i * 16 + k * 48),
                         xform(31, i + 1, 3, 7, 103)]
            body += [dform(14, 9, 0, k * 48)]              # for 'loaded'
            for n, insns in enumerate(rows.values()):
                body += insns + [dform(14, 7, 0, 112 + n * 32 + k * 16),
                                 xform(31, 4, 3, 7, 231)]
        body += [dform(14, 3, 3, step)]

        rnd = random.Random(4)
        count = 3000
        data = b''
        for i in range(count):
            ops = [self.random_single(rnd) if rnd.randrange(8) else
                   rnd.getrandbits(1) << 31 for _ in range(12)]
            for k in range(2):
                for j in range(3):
                    data += struct.pack('>4I', *ops[j * 4:j * 4 + 3],
                                        0x7f800001 if k else ops[j * 4 + 3])
            data += struct.pack('>4I', 0, 0, 0, 0x10000 if i & 1 else 0)
            data += bytes(step - 112)
        data = self.run_guest(body, count, data)

        for i in range(count):
            for n, name in enumerate(rows):
                res = struct.unpack_from('>8I', data, i * step + 112 + n * 32)
                for k in lanes.get(name, (0, 1, 2)):
                    self.assertEqual(f'{res[k]:08x}', f'{res[k + 4]:08x}',
                                     f'{name}, element {k}, NJ {i & 1}: ' +
                                     data[i * step:i * step + 48].hex(' ', 4))

    def test_altivec_fp_record(self):
        """vcmp*fp. and what they leave in CR6"""

        def vc(xo):
            return 4 << 26 | 4 << 21 | 1 << 16 | 2 << 11 | 1 << 10 | xo

        rows = {'vcmpeqfp.': 198, 'vcmpgefp.': 454, 'vcmpgtfp.': 710,
                'vcmpbfp.': 966}
        step = 32 + 32 * len(rows)
        body = [xform(31, 1, 0, 3, 103), dform(14, 7, 0, 16),
                xform(31, 2, 3, 7, 103)]
        for n, xo in enumerate(rows.values()):
            body += [vc(xo), xform(31, 8, 0, 0, 19),
                     dform(14, 7, 0, 32 + n * 32), xform(31, 4, 3, 7, 231),
                     dform(36, 8, 3, 48 + n * 32)]
        body += [dform(14, 3, 3, step)]

        rnd = random.Random(5)
        count = 2000
        data = b''
        for i in range(count):
            # often all the same relation
            a = [self.random_single(rnd) for _ in range(4)]
            b = [(x, x ^ 1 << 31, x + 0x400000 & 0xffffffff,
                  self.random_single(rnd))[i & 3] for x in a]
            data += struct.pack('>8I', *a, *b) + bytes(step - 32)
        data = self.run_guest(body, count, data)

        for i in range(count):
            for n, name in enumerate(rows):
                res = struct.unpack_from('>5I', data, i * step + 32 + n * 32)
                want = (all(x == 0xffffffff for x in res[:4]) << 3 |
                        (not any(res[:4])) << 1)
                self.assertEqual(res[4] >> 4 & 15, want,
                                 f'{name} {data[i * step:i * step + 32].hex()}')

    def test_stfs(self):
        """
        stfs may convert on the host's FPU, but not what has no single of the
        same value: SINGLE() in the Power ISA cuts bits off.
        """

        def single(bits):
            exp = bits >> 52 & 0x7ff
            if exp > 896:
                return bits >> 32 & 0xc0000000 | bits >> 29 & 0x3fffffff
            frac = 1 << 52 | bits & 0xfffffffffffff
            return bits >> 32 & 1 << 31 | frac >> min(896 + 30 - exp, 63)

        # f1 at 0(r3); stfs, stfsx, stfsu, stfsux, each with what is in rA then
        step = 48
        body = [dform(LFD, 1, 3, 0),
                dform(52, 1, 3, 8), dform(36, 3, 3, 12),
                dform(14, 7, 0, 16), xform(31, 1, 3, 7, 663),
                dform(36, 3, 3, 20),
                dform(14, 8, 3, 30), dform(53, 1, 8, -6), dform(36, 8, 3, 28),
                dform(14, 8, 3, 48), dform(14, 7, 0, -16),
                xform(31, 1, 8, 7, 695), dform(36, 8, 3, 36),
                dform(14, 3, 3, step)]
        rnd = random.Random(6)
        count = 20000
        ops = [self.random_double(rnd) for _ in range(count)]
        data = self.run_guest(body, count,
                              b''.join(struct.pack('>Q', op) + bytes(step - 8)
                                       for op in ops))
        for i, op in enumerate(ops):
            res = struct.unpack_from('>8I', data, i * step + 8)
            ra = DATA + i * step
            s = single(op)
            self.assertEqual([f'{r:08x}' for r in res],
                             [f'{r:08x}' for r in (s, ra, s, ra, s, ra + 24,
                                                   s, ra + 32)],
                             f'{op:016x}')


if __name__ == '__main__':
    QemuSystemTest.main()
