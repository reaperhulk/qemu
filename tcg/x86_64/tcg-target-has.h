/* SPDX-License-Identifier: MIT */
/*
 * Define target-specific opcode support
 * Copyright (c) 2008 Fabrice Bellard
 */

#ifndef TCG_TARGET_HAS_H
#define TCG_TARGET_HAS_H

#include "host/cpuinfo.h"

#define have_bmi1         (cpuinfo & CPUINFO_BMI1)
#define have_popcnt       (cpuinfo & CPUINFO_POPCNT)
#define have_avx1         (cpuinfo & CPUINFO_AVX1)
#define have_avx2         (cpuinfo & CPUINFO_AVX2)
#define have_movbe        (cpuinfo & CPUINFO_MOVBE)

/*
 * There are interesting instructions in AVX512, so long as we have AVX512VL,
 * which indicates support for EVEX on sizes smaller than 512 bits.
 */
#define have_avx512vl     ((cpuinfo & CPUINFO_AVX512VL) && \
                           (cpuinfo & CPUINFO_AVX512F))
#define have_avx512bw     ((cpuinfo & CPUINFO_AVX512BW) && have_avx512vl)
#define have_avx512dq     ((cpuinfo & CPUINFO_AVX512DQ) && have_avx512vl)
#define have_avx512vbmi2  ((cpuinfo & CPUINFO_AVX512VBMI2) && have_avx512vl)
/* For xmm16-31, each VEX insn that we use must have an EVEX form. */
#define have_xmm32        (have_avx512bw && have_avx512dq)

/* optional instructions */
/*
 * Keep 32-bit values zero-extended in a register: every insn with a 32-bit
 * destination clears the high half.
 */
#define TCG_TARGET_I32_ZERO_EXTENDED
#define TCG_TARGET_HAS_extr_i64_i32     1

#define TCG_TARGET_HAS_fold_inputs
#define TCG_TARGET_HAS_mul_rows
#define TCG_TARGET_MUL_ROWS_IN_ENV

#define TCG_TARGET_HAS_qemu_ldst_i128   (cpuinfo & CPUINFO_ATOMIC_VMOVDQA)

#define TCG_TARGET_HAS_tst              1

/* "addci x, 0, 0" leaves CF alone, and so do the ops that we list. */
#define TCG_TARGET_HAS_carry_reuse      1

/* An inline 64-bit guest load can go straight to a vector register. */
#define TCG_TARGET_HAS_qemu_ld_to_vec   1

/* We do not support older SSE systems, only beginning with AVX1.  */
#define TCG_TARGET_HAS_v64              have_avx1
#define TCG_TARGET_HAS_v128             have_avx1
#define TCG_TARGET_HAS_v256             have_avx2

#define TCG_TARGET_HAS_andc_vec         1
#define TCG_TARGET_HAS_orc_vec          have_avx512vl
#define TCG_TARGET_HAS_nand_vec         have_avx512vl
#define TCG_TARGET_HAS_nor_vec          have_avx512vl
#define TCG_TARGET_HAS_eqv_vec          have_avx512vl
#define TCG_TARGET_HAS_not_vec          have_avx512vl
#define TCG_TARGET_HAS_neg_vec          0
#define TCG_TARGET_HAS_abs_vec          1
#define TCG_TARGET_HAS_roti_vec         have_avx512vl
#define TCG_TARGET_HAS_rots_vec         0
#define TCG_TARGET_HAS_rotv_vec         have_avx512vl
#define TCG_TARGET_HAS_shi_vec          1
#define TCG_TARGET_HAS_shs_vec          1
#define TCG_TARGET_HAS_shv_vec          have_avx2
#define TCG_TARGET_HAS_mul_vec          1
#define TCG_TARGET_HAS_sat_vec          1
#define TCG_TARGET_HAS_minmax_vec       1
#define TCG_TARGET_HAS_bitsel_vec       have_avx512vl
#define TCG_TARGET_HAS_cmpsel_vec       1
#define TCG_TARGET_HAS_tst_vec          have_avx512bw
#define TCG_TARGET_HAS_pair_vec         1
#define TCG_TARGET_HAS_shufb_vec        1
#define TCG_TARGET_HAS_mulu32_vec       1
#define TCG_TARGET_HAS_merge64_vec      1

#define TCG_TARGET_HAS_rotl_imm         (cpuinfo & CPUINFO_BMI2)

#define TCG_TARGET_HAS_qemu_cmpxchg_op
#define TCG_TARGET_HAS_qemu_cmpxchg     (!tcg_use_softmmu)
#define TCG_TARGET_HAS_qemu_xadd_op
#define TCG_TARGET_HAS_qemu_xadd        (!tcg_use_softmmu)

#define TCG_TARGET_deposit_valid(type, ofs, len) \
    ((ofs) == 0 && ((len) == 8 || (len) == 16))

/*
 * Check for the possibility of low byte/word extraction, high-byte extraction
 * and zero-extending 32-bit right-shift.
 *
 * We cannot sign-extend from high byte to 64-bits without using the
 * REX prefix that explicitly excludes access to the high-byte registers.
 */
static inline bool
tcg_target_sextract_valid(TCGType type, unsigned ofs, unsigned len)
{
    switch (ofs) {
    case 0:
        switch (len) {
        case 8:
        case 16:
            return true;
        case 32:
            return type == TCG_TYPE_I64;
        }
        return false;
    case 8:
        return len == 8 && type == TCG_TYPE_I32;
    }
    return false;
}
#define TCG_TARGET_sextract_valid  tcg_target_sextract_valid

static inline bool
tcg_target_extract_valid(TCGType type, unsigned ofs, unsigned len)
{
    if (type == TCG_TYPE_I64 && ofs + len == 32) {
        return true;
    }
    switch (ofs) {
    case 0:
        return len == 8 || len == 16;
    case 8:
        return len == 8;
    }
    return false;
}
#define TCG_TARGET_extract_valid  tcg_target_extract_valid

#define TCG_TARGET_lea_sh_valid(type, sh)          ((sh) <= 3)
#define TCG_TARGET_lea_imm_valid(type, imm)        ((imm) == (int32_t)(imm))

#endif
