/*
 * Emulation of loads and stores that Hypervisor.framework cannot describe.
 *
 * An exit for a data abort says which register was accessed and where, but only
 * for a single, aligned general purpose register. Pairs and SIMD registers have
 * no such syndrome, and an unaligned access to device memory does not even come
 * with a guest physical address. memcpy() consists of such accesses. So do what
 * the CPU does: fetch the instruction, translate the address, access memory.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "exec/target_page.h"
#include "system/address-spaces.h"
#include "system/hw_accel.h"
#include "cpu.h"
#include "internals.h"
#include "emulate.h"

/* The most that one instruction transfers: four vector registers. */
#define MAX_TRANSFER    64
/* DC ZVA on Apple Silicon. DCZID_EL0 is not virtualised. */
#define DC_ZVA_SIZE     64

typedef struct LoadStore {
    vaddr addr;             /* of the first byte */
    unsigned len;           /* in total */
    bool is_store;
    bool unprivileged;

    bool simd;
    unsigned nregs;
    uint8_t reg[4];
    unsigned size;          /* of one register in memory */
    unsigned element;       /* of one access to memory */
    unsigned interleave;    /* the same, of LD2 to LD4 and ST2 to ST4 */
    bool sign_extend;
    bool sign_extend_32;    /* to 32 bits only */

    bool writeback;
    unsigned base;
    uint64_t new_base;
} LoadStore;

static uint64_t get_x(CPUARMState *env, unsigned r)
{
    return r == 31 ? 0 : env->xregs[r];
}

static bool decode_pair(CPUARMState *env, uint32_t insn, LoadStore *ls)
{
    unsigned opc = extract32(insn, 30, 2);
    unsigned type = extract32(insn, 23, 2);
    int64_t offset = sextract32(insn, 15, 7);
    unsigned scale;

    ls->simd = extract32(insn, 26, 1);
    ls->is_store = !extract32(insn, 22, 1);
    if (opc == 3) {
        return false;
    }
    if (ls->simd) {
        scale = 2 + opc;
    } else if (opc == 1) {
        /* LDPSW, or the tagging instruction STGP */
        if (ls->is_store || type == 0) {
            return false;
        }
        scale = 2;
        ls->sign_extend = true;
    } else {
        scale = 2 + (opc >> 1);
    }

    ls->nregs = 2;
    ls->reg[0] = extract32(insn, 0, 5);
    ls->reg[1] = extract32(insn, 10, 5);
    ls->size = 1 << scale;
    ls->base = extract32(insn, 5, 5);
    ls->addr = env->xregs[ls->base];
    offset *= ls->size;
    ls->writeback = type & 1;
    ls->new_base = ls->addr + offset;
    if (type != 1) {
        ls->addr += offset;
    }
    return true;
}

static bool decode_single(CPUARMState *env, uint32_t insn, LoadStore *ls)
{
    unsigned scale = extract32(insn, 30, 2);
    unsigned opc = extract32(insn, 22, 2);
    uint64_t offset = 0;

    ls->simd = extract32(insn, 26, 1);
    ls->is_store = !(opc & 1);
    if (ls->simd) {
        if (opc & 2) {
            if (scale) {
                return false;
            }
            scale = 4;
        }
    } else if (opc & 2) {
        /* 10: sign extend to 64 bits, 11: to 32 bits */
        if (scale == 3 || (scale == 2 && opc == 3)) {
            return false;       /* PRFM, or not allocated */
        }
        ls->is_store = false;
        ls->sign_extend = true;
        ls->sign_extend_32 = opc & 1;
    }

    ls->nregs = 1;
    ls->reg[0] = extract32(insn, 0, 5);
    ls->size = 1 << scale;
    ls->base = extract32(insn, 5, 5);
    ls->addr = env->xregs[ls->base];

    if (extract32(insn, 24, 1)) {
        ls->addr += (uint64_t)extract32(insn, 10, 12) << scale;
        return true;
    }
    if (extract32(insn, 21, 1)) {
        unsigned option = extract32(insn, 13, 3);

        if (extract32(insn, 10, 2) != 2 || !(option & 2)) {
            return false;       /* atomic, or a load with authentication */
        }
        offset = get_x(env, extract32(insn, 16, 5));
        if (option == 2) {
            offset = (uint32_t)offset;
        } else if (option == 6) {
            offset = (int32_t)offset;
        }
        ls->addr += offset << (extract32(insn, 12, 1) ? scale : 0);
        return true;
    }

    offset = sextract32(insn, 12, 9);
    switch (extract32(insn, 10, 2)) {
    case 1:                     /* post-index */
        ls->writeback = true;
        ls->new_base = ls->addr + offset;
        return true;
    case 2:
        if (ls->simd) {
            return false;
        }
        ls->unprivileged = true;
        break;
    case 3:                     /* pre-index */
        ls->writeback = true;
        ls->new_base = ls->addr + offset;
        break;
    }
    ls->addr += offset;
    return true;
}

/* LD1 to LD4 and ST1 to ST4 of whole registers */
static bool decode_structures(CPUARMState *env, uint32_t insn, LoadStore *ls)
{
    unsigned rm = extract32(insn, 16, 5);
    unsigned i;

    switch (extract32(insn, 12, 4)) {
    case 0x0:
        ls->nregs = 4;
        ls->interleave = 1;
        break;
    case 0x2:
        ls->nregs = 4;
        break;
    case 0x4:
        ls->nregs = 3;
        ls->interleave = 1;
        break;
    case 0x6:
        ls->nregs = 3;
        break;
    case 0x7:
        ls->nregs = 1;
        break;
    case 0x8:
        ls->nregs = 2;
        ls->interleave = 1;
        break;
    case 0xa:
        ls->nregs = 2;
        break;
    default:
        return false;
    }
    ls->simd = true;
    ls->is_store = !extract32(insn, 22, 1);
    ls->size = extract32(insn, 30, 1) ? 16 : 8;
    ls->element = 1 << extract32(insn, 10, 2);
    if (ls->interleave) {
        ls->interleave = ls->element;
        if (ls->interleave == ls->size) {
            return false;       /* not allocated */
        }
    }
    for (i = 0; i < ls->nregs; i++) {
        ls->reg[i] = (extract32(insn, 0, 5) + i) % 32;
    }
    ls->base = extract32(insn, 5, 5);
    ls->addr = env->xregs[ls->base];
    if (extract32(insn, 23, 1)) {
        ls->writeback = true;
        ls->new_base = ls->addr + (rm == 31 ? ls->nregs * ls->size
                                            : env->xregs[rm]);
    } else if (rm) {
        return false;
    }
    return true;
}

static bool decode(CPUARMState *env, uint32_t insn, LoadStore *ls)
{
    bool ok;

    memset(ls, 0, sizeof(*ls));
    if ((insn & 0xffffffe0) == 0xd50b7420) {
        /* DC ZVA: a store of zeros */
        ls->is_store = true;
        ls->addr = get_x(env, extract32(insn, 0, 5)) & -(vaddr)DC_ZVA_SIZE;
        ls->len = DC_ZVA_SIZE;
        ls->element = 8;
        return true;
    }

    if ((insn & 0x3a000000) == 0x28000000) {
        ok = decode_pair(env, insn, ls);
    } else if ((insn & 0x3a000000) == 0x38000000) {
        ok = decode_single(env, insn, ls);
    } else if ((insn & 0xbf200000) == 0x0c000000) {
        ok = decode_structures(env, insn, ls);
    } else {
        ok = false;
    }
    ls->len = ls->nregs * ls->size;
    ls->element = ls->element ?: ls->size;
    return ok;
}

/* Where byte n of register r is in memory */
static unsigned byte_offset(const LoadStore *ls, unsigned r, unsigned n)
{
    if (ls->interleave) {
        unsigned element = n / ls->interleave;

        return (element * ls->nregs + r) * ls->interleave +
               n % ls->interleave;
    }
    return r * ls->size + n;
}

static void gather(CPUARMState *env, const LoadStore *ls, uint8_t *buf)
{
    unsigned r, n;

    for (r = 0; r < ls->nregs; r++) {
        uint8_t val[16];

        if (ls->simd) {
            uint64_t *q = aa64_vfp_qreg(env, ls->reg[r]);

            stq_le_p(val, q[0]);
            stq_le_p(val + 8, q[1]);
        } else {
            stq_le_p(val, get_x(env, ls->reg[r]));
        }
        for (n = 0; n < ls->size; n++) {
            buf[byte_offset(ls, r, n)] = val[n];
        }
    }
}

static void scatter(CPUARMState *env, const LoadStore *ls, const uint8_t *buf)
{
    unsigned r, n;

    for (r = 0; r < ls->nregs; r++) {
        uint8_t bytes[16] = { };
        uint64_t val;

        for (n = 0; n < ls->size; n++) {
            bytes[n] = buf[byte_offset(ls, r, n)];
        }
        val = ldq_le_p(bytes);
        if (ls->simd) {
            uint64_t *q = aa64_vfp_qreg(env, ls->reg[r]);

            q[0] = val;
            q[1] = ldq_le_p(bytes + 8);
            continue;
        }
        if (ls->sign_extend) {
            val = sextract64(val, 0, ls->size * 8);
            if (ls->sign_extend_32) {
                val = (uint32_t)val;
            }
        }
        if (ls->reg[r] != 31) {
            env->xregs[ls->reg[r]] = val;
        }
    }
}

static ARMMMUIdx data_mmu_idx(CPUARMState *env, bool unprivileged)
{
    ARMMMUIdx idx = arm_mmu_idx(env);

    if (unprivileged && !(env->pstate & PSTATE_UAO)) {
        switch (idx) {
        case ARMMMUIdx_E10_1:
        case ARMMMUIdx_E10_1_PAN:
            return ARMMMUIdx_E10_0;
        case ARMMMUIdx_E20_2:
        case ARMMMUIdx_E20_2_PAN:
            return ARMMMUIdx_E20_0;
        default:
            break;
        }
    }
    return idx;
}

HVFEmulation hvf_emulate_load_store(CPUState *cpu, HVFEmulationFault *fault)
{
    CPUARMState *env = cpu_env(cpu);
    AddressSpace *as = cpu_get_address_space(cpu, ARMASIdx_NS);
    MemTxAttrs attrs = MEMTXATTRS_UNSPECIFIED;
    GetPhysAddrResult res = { };
    ARMMMUFaultInfo fi = { };
    uint8_t buf[MAX_TRANSFER] = { };
    hwaddr pa[2];
    unsigned first;
    MMUAccessType access;
    ARMMMUIdx idx;
    uint32_t insn;
    LoadStore ls;

    cpu_synchronize_state(cpu);

    /* The CPU has just fetched it, unless the guest has changed it since. */
    if (!is_a64(env) || arm_cpu_data_is_big_endian(env) ||
        !arm_cpu_translate_for_emulation(env, env->pc, MMU_INST_FETCH,
                                         arm_mmu_idx(env), &res, &fi) ||
        address_space_read(as, res.f.phys_addr, attrs, &insn, sizeof(insn)) ||
        !decode(env, le32_to_cpu(insn), &ls)) {
        return HVF_EMULATION_UNSUPPORTED;
    }

    /* Check every page before anything is changed. */
    access = ls.is_store ? MMU_DATA_STORE : MMU_DATA_LOAD;
    idx = data_mmu_idx(env, ls.unprivileged);
    first = MIN(ls.len, TARGET_PAGE_SIZE - (ls.addr & ~TARGET_PAGE_MASK));
    for (int i = 0; i < (first < ls.len ? 2 : 1); i++) {
        vaddr va = ls.addr + (i ? first : 0);

        memset(&res, 0, sizeof(res));
        memset(&fi, 0, sizeof(fi));
        if (!arm_cpu_translate_for_emulation(env, va, access, idx, &res, &fi)) {
            fault->vaddr = va;
            fault->is_store = ls.is_store;
            fault->s1ptw = fi.s1ptw;
            fault->fsc = arm_fi_to_lfsc(&fi);
            return HVF_EMULATION_FAULT;
        }
        pa[i] = res.f.phys_addr;
    }

    if (ls.is_store) {
        gather(env, &ls, buf);
    }
    for (unsigned at = 0, n; at < ls.len; at += n) {
        bool second = at >= first;

        /* One access for each element, as devices can tell the difference */
        n = second ? ls.element : MIN(ls.element, first - at);
        n = MIN(n, ls.len - at);
        if (address_space_rw(as, second ? pa[1] + at - first : pa[0] + at,
                             attrs, buf + at, n, ls.is_store)) {
            return HVF_EMULATION_UNSUPPORTED;
        }
    }
    if (!ls.is_store) {
        scatter(env, &ls, buf);
    }
    if (ls.writeback) {
        env->xregs[ls.base] = ls.new_base;
    }
    return HVF_EMULATION_DONE;
}
