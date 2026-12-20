/* SPDX-License-Identifier: MIT */
/*
 * Define target-specific opcode support
 * Copyright (c) 2024 Linaro, Ltd.
 */

#ifndef TCG_HAS_H
#define TCG_HAS_H

#include "tcg-target-has.h"

#if !defined(TCG_TARGET_HAS_v64) \
    && !defined(TCG_TARGET_HAS_v128) \
    && !defined(TCG_TARGET_HAS_v256)
#define TCG_TARGET_MAYBE_vec            0
#define TCG_TARGET_HAS_abs_vec          0
#define TCG_TARGET_HAS_neg_vec          0
#define TCG_TARGET_HAS_not_vec          0
#define TCG_TARGET_HAS_andc_vec         0
#define TCG_TARGET_HAS_orc_vec          0
#define TCG_TARGET_HAS_nand_vec         0
#define TCG_TARGET_HAS_nor_vec          0
#define TCG_TARGET_HAS_eqv_vec          0
#define TCG_TARGET_HAS_roti_vec         0
#define TCG_TARGET_HAS_rots_vec         0
#define TCG_TARGET_HAS_rotv_vec         0
#define TCG_TARGET_HAS_shi_vec          0
#define TCG_TARGET_HAS_shs_vec          0
#define TCG_TARGET_HAS_shv_vec          0
#define TCG_TARGET_HAS_mul_vec          0
#define TCG_TARGET_HAS_sat_vec          0
#define TCG_TARGET_HAS_minmax_vec       0
#define TCG_TARGET_HAS_bitsel_vec       0
#define TCG_TARGET_HAS_cmpsel_vec       0
#define TCG_TARGET_HAS_tst_vec          0
#define TCG_TARGET_HAS_pair_vec         0
#define TCG_TARGET_HAS_shufb_vec        0
#define TCG_TARGET_HAS_mulu32_vec       0
#define TCG_TARGET_HAS_merge64_vec      0
#else
#define TCG_TARGET_MAYBE_vec            1
#endif
#ifndef TCG_TARGET_HAS_pair_vec
#define TCG_TARGET_HAS_pair_vec         0
#endif
#ifndef TCG_TARGET_HAS_shufb_vec
#define TCG_TARGET_HAS_shufb_vec        0
#endif
#ifndef TCG_TARGET_HAS_mulu32_vec
#define TCG_TARGET_HAS_mulu32_vec       0
#endif
#ifndef TCG_TARGET_HAS_merge64_vec
#define TCG_TARGET_HAS_merge64_vec      0
#endif
/* Whether these leave the host carry alone, see TCG_TARGET_HAS_carry_reuse. */
#ifndef TCG_TARGET_MUL_KEEPS_CARRY
#define TCG_TARGET_MUL_KEEPS_CARRY      0
#endif
#ifndef TCG_TARGET_ADDCI_KEEPS_CARRY
#define TCG_TARGET_ADDCI_KEEPS_CARRY    0
#endif
/* Whether the code of a TB may be far away from the TranslationBlock. */
#ifndef TCG_TARGET_HAS_far_tb
#define TCG_TARGET_HAS_far_tb           0
#endif
#ifndef TCG_TARGET_HAS_qemu_cmpxchg
#define TCG_TARGET_HAS_qemu_cmpxchg     0
#endif
#ifndef TCG_TARGET_HAS_qemu_xadd
#define TCG_TARGET_HAS_qemu_xadd        0
#endif
#ifndef TCG_TARGET_HAS_v64
#define TCG_TARGET_HAS_v64              0
#endif
#ifndef TCG_TARGET_HAS_v128
#define TCG_TARGET_HAS_v128             0
#endif
#ifndef TCG_TARGET_HAS_v256
#define TCG_TARGET_HAS_v256             0
#endif

#endif
