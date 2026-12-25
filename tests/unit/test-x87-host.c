/*
 * Compare target/i386/tcg/x87-host.h with SoftFloat
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "fpu/softfloat.h"
#include "target/i386/tcg/x87-host.h"

#define ROUNDS 1000000

static const FloatX80RoundPrec precisions[] = {
    floatx80_precision_s, floatx80_precision_d, floatx80_precision_x,
};

static const FloatRoundMode modes[] = {
    float_round_nearest_even, float_round_down,
    float_round_up, float_round_to_zero,
};

/* How many cases did not need SoftFloat: the test must not be an empty one */
static unsigned taken;

static uint64_t rnd64(void)
{
    return (uint64_t)g_test_rand_int() << 32 | (uint32_t)g_test_rand_int();
}

/* A significand that often is short, or close to a rounding boundary */
static uint64_t rnd_significand(void)
{
    static const uint8_t sizes[] = { 1, 2, 8, 23, 24, 25, 52, 53, 54, 63, 64 };
    int bits = sizes[g_test_rand_int_range(0, ARRAY_SIZE(sizes))];
    uint64_t mask = MAKE_64BIT_MASK(64 - bits, bits);
    uint64_t v = rnd64();

    switch (g_test_rand_int_range(0, 6)) {
    case 0:
        v = -1;
        break;
    case 1:
        v = 0;
        break;
    case 2:
        /* half of the last bit, give or take one */
        v = (v & mask) + (bits < 64 ? 1ULL << (63 - bits) : 0) +
            g_test_rand_int_range(-1, 2);
        mask = -1;
        break;
    }
    return v & mask;
}

static floatx80 rnd_floatx80(void)
{
    uint16_t sign = g_test_rand_bit() << 15;
    uint64_t low = rnd_significand() | X87_INT_BIT;
    static const int16_t special[] = {
        0, 1, 0x7ffe, 0x7fff,
        X87_EXP_BIAS - 1023, X87_EXP_BIAS - 1022, X87_EXP_BIAS - 1021,
        X87_EXP_BIAS + 1022, X87_EXP_BIAS + 1023, X87_EXP_BIAS + 1024,
        X87_EXP_BIAS - 127, X87_EXP_BIAS - 126, X87_EXP_BIAS - 125,
        X87_EXP_BIAS + 126, X87_EXP_BIAS + 127, X87_EXP_BIAS + 128,
        X87_EXP_BIAS - 401, X87_EXP_BIAS - 400,
        X87_EXP_BIAS + 400, X87_EXP_BIAS + 401,
        X87_EXP_BIAS - 61, X87_EXP_BIAS - 60,
        X87_EXP_BIAS + 60, X87_EXP_BIAS + 61,
    };
    int exp;

    switch (g_test_rand_int_range(0, 16)) {
    case 0:
        return make_floatx80(sign, 0);
    case 1:
        exp = special[g_test_rand_int_range(0, ARRAY_SIZE(special))];
        break;
    case 2:
        exp = g_test_rand_int_range(0, 0x8000);
        break;
    case 3:
        /* denormals, unnormals and the like */
        low &= ~X87_INT_BIT;
        exp = g_test_rand_bit() ? 0 : g_test_rand_int_range(0, 0x8000);
        break;
    default:
        exp = X87_EXP_BIAS + g_test_rand_int_range(-70, 71);
        break;
    }
    return make_floatx80(sign | exp, low);
}

static void init_status(float_status *st, FloatX80RoundPrec prec,
                        FloatRoundMode mode)
{
    memset(st, 0, sizeof(*st));
    set_float_2nan_prop_rule(float_2nan_prop_x87, st);
    set_float_default_nan_pattern(0b11000000, st);
    set_float_detect_tininess(float_tininess_after_rounding, st);
    set_floatx80_rounding_precision(prec, st);
    set_float_rounding_mode(mode, st);
}

/* No exception but inexact, and that one if and only if it was reported */
static void check_flags(float_status *st, bool inexact)
{
    g_assert_cmphex(get_float_exception_flags(st), ==,
                    inexact ? float_flag_inexact : 0);
    taken++;
}

static void test_arith(gconstpointer opaque)
{
    X87HostOp op = GPOINTER_TO_INT(opaque);

    taken = 0;
    for (int i = 0; i < ROUNDS; i++) {
        floatx80 a = rnd_floatx80(), b = rnd_floatx80(), host, soft;
        float_status st;
        bool inexact;

        if (g_test_rand_int_range(0, 4) == 0) {
            /* operands close to each other: cancellation */
            b.high = a.high + g_test_rand_int_range(-1, 2);
        }
        init_status(&st, precisions[i % 3], modes[i % 8 ? 0 : (i / 8) % 4]);
        if (!x87_host_arith(op, a, b, &host, &inexact, &st)) {
            continue;
        }
        g_assert_cmphex(get_float_exception_flags(&st), ==, 0);
        switch (op) {
        case X87_HOST_ADD:
            soft = floatx80_add(a, b, &st);
            break;
        case X87_HOST_SUB:
            soft = floatx80_sub(a, b, &st);
            break;
        case X87_HOST_MUL:
            soft = floatx80_mul(a, b, &st);
            break;
        case X87_HOST_DIV:
            soft = floatx80_div(a, b, &st);
            break;
        case X87_HOST_SQRT:
            soft = floatx80_sqrt(a, &st);
            break;
        default:
            g_assert_not_reached();
        }
        g_assert_cmphex(host.high, ==, soft.high);
        g_assert_cmphex(host.low, ==, soft.low);
        check_flags(&st, inexact);
    }
    g_assert_cmpuint(taken, >, ROUNDS / 50);
}

static void test_load(void)
{
    taken = 0;
    for (int i = 0; i < ROUNDS; i++) {
        uint64_t v = rnd64();
        floatx80 host, soft;
        float_status st;

        /* the high half often has a special exponent */
        if (g_test_rand_int_range(0, 8) == 0) {
            v &= g_test_rand_bit() ? 0x800fffffffffffffULL :
                                     0x807fffffffffffffULL;
        } else if (g_test_rand_int_range(0, 8) == 0) {
            v |= g_test_rand_bit() ? 0x7ff0000000000000ULL :
                                     0x7f80000000000000ULL;
        } else if (g_test_rand_int_range(0, 8) == 0) {
            v &= 1ULL << 63;
        }
        init_status(&st, floatx80_precision_x, modes[i % 4]);
        if (x87_host_from_f64(v, &host)) {
            soft = float64_to_floatx80(make_float64(v), &st);
            g_assert_cmphex(host.high, ==, soft.high);
            g_assert_cmphex(host.low, ==, soft.low);
            check_flags(&st, false);
        }
        if (x87_host_from_f32(v >> 32, &host)) {
            soft = float32_to_floatx80(make_float32(v >> 32), &st);
            g_assert_cmphex(host.high, ==, soft.high);
            g_assert_cmphex(host.low, ==, soft.low);
            check_flags(&st, false);
        }
    }
    g_assert_cmpuint(taken, >, ROUNDS);
}

static void test_store(void)
{
    taken = 0;
    for (int i = 0; i < ROUNDS; i++) {
        floatx80 a = rnd_floatx80();
        float_status st;
        uint64_t res64;
        uint32_t res32;
        bool inexact;

        init_status(&st, precisions[i % 3], modes[i % 8 ? 0 : (i / 8) % 4]);
        if (x87_host_to_f64(a, &res64, &inexact, &st)) {
            g_assert_cmphex(res64, ==,
                            float64_val(floatx80_to_float64(a, &st)));
            check_flags(&st, inexact);
        }
        set_float_exception_flags(0, &st);
        if (x87_host_to_f32(a, &res32, &inexact, &st)) {
            g_assert_cmphex(res32, ==,
                            float32_val(floatx80_to_float32(a, &st)));
            check_flags(&st, inexact);
        }
    }
    g_assert_cmpuint(taken, >, ROUNDS);
}

static void test_store_int(void)
{
    taken = 0;
    for (int i = 0; i < ROUNDS; i++) {
        floatx80 a = rnd_floatx80();
        FloatRoundMode mode = modes[i % 4];
        float_status st;
        int64_t res, soft;
        bool inexact;

        init_status(&st, precisions[i % 3], mode);
        if (x87_host_to_int(a, 64, mode, &res, &inexact)) {
            soft = floatx80_to_int64(a, &st);
            g_assert_cmpint(res, ==, soft);
            check_flags(&st, inexact);
        }
        set_float_exception_flags(0, &st);
        if (x87_host_to_int(a, 32, mode, &res, &inexact)) {
            soft = floatx80_to_int32(a, &st);
            g_assert_cmpint(res, ==, soft);
            check_flags(&st, inexact);
        }
        set_float_exception_flags(0, &st);
        soft = floatx80_to_int32(a, &st);
        if (x87_host_to_int(a, 16, mode, &res, &inexact)) {
            g_assert_cmpint(res, ==, soft);
            check_flags(&st, inexact);
        } else if (x87_is_normal(a) &&
                   !(get_float_exception_flags(&st) & float_flag_invalid)) {
            /* only what does not fit is left to SoftFloat */
            g_assert_cmpint(soft, !=, (int16_t)soft);
        }
    }
    g_assert_cmpuint(taken, >, ROUNDS);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_data_func("/x87-host/add", GINT_TO_POINTER(X87_HOST_ADD),
                         test_arith);
    g_test_add_data_func("/x87-host/sub", GINT_TO_POINTER(X87_HOST_SUB),
                         test_arith);
    g_test_add_data_func("/x87-host/mul", GINT_TO_POINTER(X87_HOST_MUL),
                         test_arith);
    g_test_add_data_func("/x87-host/div", GINT_TO_POINTER(X87_HOST_DIV),
                         test_arith);
    g_test_add_data_func("/x87-host/sqrt", GINT_TO_POINTER(X87_HOST_SQRT),
                         test_arith);
    g_test_add_func("/x87-host/load", test_load);
    g_test_add_func("/x87-host/store", test_store);
    g_test_add_func("/x87-host/store-int", test_store_int);
    return g_test_run();
}
