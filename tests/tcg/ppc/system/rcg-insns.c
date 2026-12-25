/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Every instruction that RCG has a gadget for, over awkward values.
 *
 * RCG runs an instruction under TCTI as one gadget, where TCG runs a TCG op
 * at a time; it must give exactly what TCG gives. The cases come from
 * target/ppc/rcg-gen.py. Each instruction runs alone, between an rfi and a
 * trap, with what its kind says in its registers, and after it all registers
 * and the memory that it can reach are hashed. So is an exception that it
 * raises itself, with DAR, DSISR and the state at that point. The loads and
 * stores run at each byte around the end of a page, with the next one mapped,
 * read-only and absent.
 *
 * On a 64-bit CPU each runs in 64-bit and in 32-bit mode, and on those that
 * have a full little-endian mode in that, too.
 *
 * rcg-diff.sh runs the test with RCG and without, and compares the hashes.
 */

#include "rcg-test.h"

/* What the operands of a case are; rcg-gen.py uses the names. */
enum rcg_kind {
    RCG_REG,        /* r4 to r6, and r3 as a destination that is read */
    RCG_CRS,        /* the same, over many values of the CR */
    RCG_JUMP,       /* CR, and CTR and LR with the address of the target */
    RCG_COUNT,      /* the same, with small numbers in CTR */
    RCG_PAIR,       /* the same as RCG_JUMP for the second instruction */
    RCG_MEM_D,      /* r4 + arg is the address, r3 the data */
    RCG_MEM_X,      /* r4 + r5 is */
    RCG_MEM_0X,     /* r5 is */
    RCG_FMEM_D,     /* the same for f3 */
    RCG_FMEM_X,
    RCG_FMEM_0X,
    RCG_VMEM_X,     /* the same for v3 */
    RCG_VMEM_0X,
    RCG_FP,         /* f4 to f6, and f4 alone varies if arg is 0 */
    RCG_VEC,        /* v4 to v6, and v5 alone varies if arg is 0 */
    RCG_VFP,        /* the same, for floating point */
};

struct rcg_case {
    const char *text;
    const uint32_t *code;
    enum rcg_kind kind;
    long arg;
};

/* rcg-gen.py writes the cases for each target. */
#if defined(RCG_VECTORS) && defined(__powerpc64__)
#include "rcg-vec-ppc64.h"
#elif defined(RCG_VECTORS)
#include "rcg-vec-ppc.h"
#elif defined(__powerpc64__)
#include "rcg-insns-ppc64.h"
#else
#include "rcg-insns-ppc.h"
#endif

#define NB_CASES (sizeof(rcg_cases) / sizeof(rcg_cases[0]))

uint8_t rcg_mem[2 * PAGE] __attribute__((aligned(PAGE)));

void __sys_outc(char c)
{
    rcg_putc(c);
}

static const uint32_t rcg_xers[] = { 0, 0x80000000, 0x20000000, 0xe00c0000 };
static const uint32_t rcg_crs[] = {
    0, 0x84218421, 0x48124812, 0x21842184, 0x12481248, 0xffffffff, 0x0f0f0f0f,
    0x7bdef7bd,
};

/*
 * FPSCR with nothing set, with XX and FX set, as nearly always, and with that
 * and another rounding mode, enabled exceptions, or NI; and then whether to
 * let enabled exceptions trap.
 */
static const struct {
    uint32_t fpscr;
    ulong msr;
} rcg_fpscrs[] = {
    { 0, 0 }, { 0x82000000, 0 }, { 0x8201f000, 0 }, { 0x82000001, 0 },
    { 0x82000003, 0 }, { 0x82000008, 0 }, { 0x82000004, 0 },
    { 0x820000f8, MSR_FE0 | MSR_FE1 }, { 0x02000000, 0 }, { 0xfff80000, 0 },
};

/*
 * More values: where the gadgets draw their lines. 1 + 2^-24 and its like are
 * half way between two singles, and a sum of the next can be that nearly.
 */
RCG_VALUES uint64_t rcg_f64x[] = {
    0x3ff0000010000000ull,  /* 1 + 2^-24 */
    0x3c90000000000001ull,  /* 2^-54 and more */
    0x3ff0000000000001ull,  /* 1 + 2^-52 */
    0xbff0000010000001ull,
    0x3810000000000000ull,  /* the smallest normal single */
    0x380fffffffffffffull,  /* just less */
    0x36a0000000000000ull,  /* the smallest single */
    0x47efffffe0000000ull,  /* the largest single */
    0x47efffffefffffffull,  /* what still rounds to it */
    0x41dfffffffdfffffull,  /* 2^31 - 0.5 and less */
    0xc1e0000000000000ull,  /* -2^31 */
    0x41e0000000000000ull,  /* 2^31 */
    0x43e0000000000000ull,  /* 2^63 */
    0x43dfffffffffffffull,  /* just less */
    0x7ff0000000000001ull,  /* a signaling NaN */
    0x3fe0000000000000ull,  /* 0.5 */
};

/* The modes to run in: MSR bits, and what to print after the case. */
struct rcg_mode {
    ulong msr;
    const char *name;
};

static uint32_t rcg_stub[8] __attribute__((aligned(32)));

/* The code of the case, for a CPU in little-endian mode. */
static const uint32_t *little_endian(const uint32_t *code)
{
    for (int i = 0; i < 8; i++) {
        rcg_stub[i] = __builtin_bswap32(code[i]);
        if (code[i] == INSN_TRAP) {
            break;
        }
    }
    asm volatile("dcbst 0, %0; sync; icbi 0, %0; sync; isync"
                 : : "r"(rcg_stub));
    return rcg_stub;
}

static void run(struct rcg_sum *sum)
{
    rcg_out.vector = 0;
    rcg_run();
    /* SRR1 has bits of the trap, and more that are the CPU's own business. */
    rcg_out.msr &= 0xffff;
    rcg_out.pc -= rcg_in.pc;
    if (rcg_out.vector == VECTOR_TRAP) {
        /* Nothing sets these then. */
        rcg_out.dar = rcg_out.dsisr = 0;
    }
    rcg_add(sum, &rcg_out, rcg_flags ? RCG_STATE_SIZE : RCG_FPSCR);
}

static const uint64_t *rcg_tables[] = { rcg_f64, rcg_f64n, rcg_f64x };

static void run_fp(const struct rcg_case *c, struct rcg_sum *sum)
{
    int ny = c->arg ? RCG_NB_VALUES : 1;
    ulong msr = rcg_in.msr;

    /* The third table makes pairs with each of the others, and itself. */
    for (int t = 0; t < 5; t++) {
        const uint64_t *a = rcg_tables[t < 3 ? t : 2];
        const uint64_t *b = rcg_tables[t < 3 ? t : t - 3];

        for (int x = 0; x < RCG_NB_VALUES; x++) {
            for (int y = 0; y < ny; y++) {
                for (int s = 0; s < 10; s++) {
                    /* The first two are what matters most. */
                    if (s > 1 && (x + y + s) % 3 && c->arg) {
                        continue;
                    }
                    rcg_in.fpscr = rcg_fpscrs[s].fpscr;
                    rcg_in.msr = msr | rcg_fpscrs[s].msr;
                    rcg_in.fpr[0] = 0x3ff0000000000000ull;
                    rcg_in.fpr[3] = 0x123456789abcdefull;
                    rcg_in.fpr[4] = a[x];
                    rcg_in.fpr[5] = b[y];
                    rcg_in.fpr[6] = b[(x * 5 + y + 3) & 15];
                    rcg_in.xer = rcg_xers[s & 3];
                    run(sum);
                }
            }
        }
    }
    rcg_in.msr = msr;
}

/* Singles where the gadgets draw their lines, as rcg_f64x. */
RCG_VALUES uint32_t rcg_f32x[] = {
    0x00800001, 0x80800000, 0x00000001, 0x807ffffe,
    0x7f800001, 0xffc12345, 0x4effffff, 0x4f000000,
    0xcf000000, 0xcf000001, 0x4f800000, 0xbf7fffff,
    0x33800000, 0x3f800001, 0x0d000000, 0x5f000000,
};

static uint32_t vector_word(const struct rcg_case *c, int n, int i, int round)
{
    static const uint32_t *f[] = { rcg_f32n, rcg_f32, rcg_f32x };

    /* Every other round all lanes are such that no helper is called. */
    if (c->kind == RCG_VFP) {
        return f[round & 1 ? (n >> 4) % 3 : 0][(n + i * (n / 7 + 1)) & 15];
    }
    /* Words of the integers, or bytes, or halfwords with one odd bit */
    switch (round & 3) {
    case 0:
        return rcg_values[(n + i) & 15] >> (n & 16);
    case 1:
        return rcg_values[(n + i * 3) & 15] * 0x01010101u;
    case 2:
        return (rcg_values[(n + i * 5) & 15] & 0xffff) * 0x10001u;
    default:
        return n * 0x9e3779b9u + i * 0x7f4a7c15u;
    }
}

static void run_vec(const struct rcg_case *c, struct rcg_sum *sum)
{
    for (int round = 0; round < 16; round++) {
        for (int n = 0; n < (c->arg ? 192 : 48); n++) {
            for (int i = 0; i < 4; i++) {
                uint32_t *v[3];

                for (int k = 0; k < 3; k++) {
                    v[k] = (uint32_t *)rcg_in.vr[4 + k];
                }
                v[0][i] = vector_word(c, c->arg ? n * 11 + 5 : 0, i, round);
                v[1][i] = vector_word(c, n, i, round);
                v[2][i] = vector_word(c, n * 7 + round, i + 1, round);
                if (n % 5 == 4) {
                    /* What cancels or compares equal */
                    v[1][i] = v[0][i] ^ (n & 8 && i < 3 ? 0x80000000 : 0);
                }
            }
            rcg_in.vscr[0] = 0;
            /* NJ three times in four, and SAT now and then */
            rcg_in.vscr[1] = (round & 6 ? 0x10000 : 0) | (n % 9 == 8);
            rcg_in.vr[3][0] = rcg_values[n & 15];
            rcg_in.cr = rcg_crs[n & 7];
            run(sum);
        }
    }
}

/*
 * What stfs makes singles of: all exponents from those that leave nothing of a
 * number to normal singles, with fractions that do not fit in one.
 */
static uint64_t float_data(int i)
{
    uint64_t f = rcg_tables[i / 16 % 3][i & 15];

    return i < 48 ? f : ((uint64_t)(0x360 + i - 48) << 52) | f >> 12;
}

static void run_mem(const struct rcg_case *c, int map, struct rcg_sum *sum)
{
    static const long index[] = { 0, 8, -0x24 };
    bool x = c->kind == RCG_MEM_X || c->kind == RCG_FMEM_X ||
             c->kind == RCG_VMEM_X;
    int nb_index = x ? 3 : 1;
    bool d = c->kind == RCG_MEM_D || c->kind == RCG_FMEM_D;
    static int nb;

    for (int i = 0; i < nb_index; i++) {
        for (int ofs = -17; ofs <= 1; ofs++) {
            ulong ea = RCG_EA + PAGE + ofs;
            uint8_t *near = &rcg_mem[PAGE - 48];

            for (int k = 0; k < 96; k += 8) {
                *(uint64_t *)&near[k] = rcg_values[k / 8 + 4] ^
                                        0x8142241881422418ull * (ofs & 1);
            }
            rcg_in.gpr[3] = rcg_values[14] + ofs;
            rcg_in.gpr[4] = d ? ea - c->arg : x ? ea - index[i] : 0x1234567;
            rcg_in.gpr[5] = d || x ? index[i] : ea;
            rcg_in.fpr[3] = float_data(nb & 127);
            rcg_in.vr[3][0] = rcg_values[nb & 15];
            rcg_in.vr[3][1] = rcg_values[nb * 3 & 15] + nb;
            if (rcg_flags & RCG_FLAG_FP) {
                for (int k = 0; k < 32; k++) {
                    uint32_t f = rcg_f32[(nb + k / 4) & 15];

                    /* Now and then at the address itself. */
                    near[48 + ofs + (k & 7)] = nb & 1 ? f >> (24 - k % 4 * 8) :
                                               near[k];
                }
            }
            nb++;
#ifdef __powerpc64__
            if (!(rcg_in.msr & MSR_SF)) {
                /* The upper halves count for nothing. */
                rcg_in.gpr[4] ^= 0x1234567800000000;
                rcg_in.gpr[5] ^= 0x8765432100000000;
            }
#endif
            rcg_in.gpr[6] = rcg_values[ofs & 15];
            rcg_in.xer = rcg_xers[ofs & 3];
            run(sum);
            rcg_add(sum, near, 96);
        }
    }
}

static void run_reg(const struct rcg_case *c, struct rcg_sum *sum)
{
    static const ulong counts[] = {
        0, 1, 2, 0xffffffff, (ulong)0x100000000ull, (ulong)0x100000001ull,
        (ulong)-1,
    };
    bool one = !c->arg;
    int ny = c->kind == RCG_PAIR || (c->kind == RCG_REG && !one)
             ? RCG_NB_VALUES : c->kind != RCG_REG ? 7 : 1;
    ulong target = rcg_in.pc + (c->kind == RCG_PAIR ? 12 : 8);

    for (int x = 0; x < RCG_NB_VALUES; x++) {
        for (int y = 0; y < ny; y++) {
            for (int s = 0; s < 4; s++) {
                rcg_in.gpr[3] = rcg_values[(x + y * 5 + s * 3) & 15];
                rcg_in.gpr[4] = rcg_values[x];
                rcg_in.gpr[5] = rcg_values[y];
                rcg_in.gpr[6] = rcg_values[(x * 3 + y + s) & 15];
                rcg_in.xer = rcg_xers[s];
                rcg_in.cr = rcg_crs[(x + y + s) & 7];
                rcg_in.lr = target + s;
                rcg_in.ctr = c->kind == RCG_COUNT ? counts[y] :
                             target + (s ^ 1);
                run(sum);
            }
        }
    }
}

int test_main(void)
{
    static const struct rcg_mode modes[] = {
#ifdef __powerpc64__
        { MSR_SF, "" }, { 0, " 32" }, { MSR_SF | MSR_LE, " le" },
        { MSR_LE, " 32 le" },
#else
        { 0, "" },
#endif
    };
    /* 970 and POWER7 have no little-endian mode that exceptions leave. */
    int nb_modes = sizeof(modes) / sizeof(modes[0]);
    ulong msr = mfmsr();

#ifdef __powerpc64__
    if (mfpvr() >> 16 < 0x4b) {
        nb_modes -= 2;
    }
#endif
#ifdef RCG_RANDOM
    rcg_randomize();
    /* Singles, and sums and products that are nearly half way between two. */
    for (int i = 0; i < RCG_NB_VALUES; i++) {
        uint64_t r = rcg_random();

        rcg_f64x[i] = rcg_f64n[i] & ~0x1fffffffull;
        rcg_f64x[i] |= r & 1 ? 0 : r & 2 ? 0x10000000 : r >> 40 & 3;
    }
#endif
    rcg_mmu_init();
    rcg_map(0, MAP_WRITE);
    for (int i = 0; i < 32; i++) {
        rcg_in.gpr[i] = (ulong)0x0101010101010101ull * i;
    }

    for (int m = 0; m < nb_modes; m++) {
        for (int i = 0; i < NB_CASES; i++) {
            const struct rcg_case *c = &rcg_cases[i];
            struct rcg_sum sum = { 0x811c9dc5, 0 };
            const uint32_t *code = c->code;

            if (modes[m].msr & MSR_LE) {
                code = little_endian(code);
            }
            rcg_in.pc = (ulong)code;
            rcg_in.msr = (msr & ~(ulong)MSR_SF) | modes[m].msr;
#ifdef RCG_VECTORS
            rcg_flags = RCG_FLAG_VEC;
#else
            rcg_flags = c->kind >= RCG_FMEM_D ? RCG_FLAG_FP : 0;
#endif
            if (c->kind == RCG_FP) {
                run_fp(c, &sum);
            } else if (c->kind >= RCG_VEC) {
                run_vec(c, &sum);
            } else if (c->kind >= RCG_MEM_D) {
                rcg_in.msr |= MSR_DR;
                for (int map = MAP_WRITE; map >= MAP_NONE; map--) {
                    rcg_map(1, map);
                    run_mem(c, map, &sum);
                }
            } else {
                run_reg(c, &sum);
            }
            ml_printf("%s%s %lx %lx\n", c->text, modes[m].name,
                      (ulong)sum.a, (ulong)sum.b);
        }
    }
    rcg_exit(true);
}
